/* session.c — Session save / restore for the Linux GTK3 port.
 *
 * Persists open file paths + per-document scroll, caret, selection,
 * bookmarks, fold state, encoding, hasBOM, language override, user
 * read-only flag and the path of any snapshot backup, all matching
 * the macOS session.plist schema (MainWindowController.mm ~line 1250 +
 * EditorView.mm:823-1500). Schema lives in ~/.nextpad++/session.xml so
 * Linux can still use XML; the field set is what matters for
 * cross-platform interop.
 *
 * Format:
 *   <NotepadPlus>
 *     <Session activeIndex="N">
 *       <mainView activeIndex="N">
 *         <File filename="…"
 *               firstVisibleLine="N" xOffset="N"
 *               startPos="N" endPos="N" selMode="N"
 *               scrollWidth="N"
 *               encoding="UTF-8" hasBOM="no"
 *               language="cpp"
 *               userReadOnly="no"
 *               backupFilePath="…"
 *               bookmarks="3,17,42"
 *               folds="5,8,33" />
 *       </mainView>
 *     </Session>
 *   </NotepadPlus>
 *
 * Untitled docs with content (no filepath) are persisted via the
 * backup snapshot — recovery on next launch is the responsibility
 * of the backup subsystem.
 */
#include "session.h"
#include "paths.h"
#include "gtk_compat.h"
#include "branding.h"
#include "editor.h"
#include "backup.h"
#include "changehistory.h"
#include "sci_c.h"
#include "prefs.h"
#include "sci_messages.h"
#include "i18n.h"
#include <string.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <utime.h>
#include <stdio.h>

#ifndef SC_MARKNUM_BOOKMARK
#define SC_MARKNUM_BOOKMARK 24    /* matches main.c NPP_BOOKMARK_MARKER */
#endif

/* Window-frame stash — set by main.c on_window_delete() before calling
 * session_save(), then serialized into <WindowFrame /> below. */
static int      s_stashed_w   = 0;
static int      s_stashed_h   = 0;
static int      s_stashed_x   = 0;
static int      s_stashed_y   = 0;
static gboolean s_stashed_max = FALSE;

void session_stash_geometry(int width, int height, int x, int y,
                            gboolean maximized)
{
    s_stashed_w   = width;
    s_stashed_h   = height;
    s_stashed_x   = x;
    s_stashed_y   = y;
    s_stashed_max = maximized;
}

/* ------------------------------------------------------------------ */
/* Path helper                                                         */
/* ------------------------------------------------------------------ */

static const char *session_path(void)
{
    static char s_path[1024];
    if (!s_path[0]) {
        gchar *p = npp_local_file(NULL, "session.xml");   /* pinned local (GAP-17) */
        g_strlcpy(s_path, p, sizeof(s_path));
        g_free(p);
    }
    return s_path;
}

/* ------------------------------------------------------------------ */
/* Helpers — collect bookmark + fold-collapsed line lists              */
/* ------------------------------------------------------------------ */

/* Build a comma-separated list of line numbers where the bookmark
 * marker is present. Caller g_free's. */
static gchar *bookmark_lines_csv(GtkWidget *sci)
{
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t total = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    sptr_t mask  = (sptr_t)(1 << SC_MARKNUM_BOOKMARK);
    GString *b = g_string_new(NULL);
    sptr_t line = scintilla_send_message(s, SCI_MARKERNEXT, 0, mask);
    while (line >= 0 && line < total) {
        if (b->len) g_string_append_c(b, ',');
        g_string_append_printf(b, "%ld", (long)line);
        line = scintilla_send_message(s, SCI_MARKERNEXT, line + 1, mask);
    }
    return g_string_free(b, FALSE);
}

/* Build a comma-separated list of header-lines whose fold flag is set
 * AND whose children are currently invisible (i.e. collapsed). */
static gchar *fold_lines_csv(GtkWidget *sci)
{
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t total = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    GString *b = g_string_new(NULL);
    for (sptr_t l = 0; l < total; l++) {
        int level = (int)scintilla_send_message(s, SCI_GETFOLDLEVEL, l, 0);
        if (!(level & SC_FOLDLEVELHEADERFLAG)) continue;
        int expanded = (int)scintilla_send_message(s, SCI_GETFOLDEXPANDED, l, 0);
        if (expanded) continue;
        if (b->len) g_string_append_c(b, ',');
        g_string_append_printf(b, "%ld", (long)l);
    }
    return g_string_free(b, FALSE);
}

/* Restore: parse a comma-separated int list. */
static void apply_csv_lines(GtkWidget *sci, const char *csv,
                            void (*per_line)(GtkWidget *, sptr_t))
{
    if (!csv || !*csv) return;
    const char *p = csv;
    while (*p) {
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        per_line(sci, (sptr_t)v);
        p = end;
        while (*p == ',' || *p == ' ') p++;
    }
}
static void apply_bookmark_line(GtkWidget *sci, sptr_t line) {
    scintilla_send_message(SCINTILLA(sci), SCI_MARKERADD, line, SC_MARKNUM_BOOKMARK);
}
static void apply_fold_line(GtkWidget *sci, sptr_t line) {
    /* SCI_FOLDLINE with action 0 = contract, mirrors macOS restore. */
    scintilla_send_message(SCINTILLA(sci), SCI_FOLDLINE, line, 0);
}

/* ------------------------------------------------------------------ */
/* Save                                                                */
/* ------------------------------------------------------------------ */

/* A doc belongs in the session if it has a real path (subject to the
 * keep-absent pref), or is an untitled tab whose content was snapshot
 * to backup (quit path runs backup_snapshot_now BEFORE session_save,
 * so backup_filepath is set and the file exists). Untitled docs with
 * no snapshot have nothing restorable — skip. */
static gboolean session_wants_doc(NppDoc *d)
{
    if (!d) return FALSE;
    if (d->filepath) {
        if (!g_prefs.keep_absent_session &&
            !g_file_test(d->filepath, G_FILE_TEST_EXISTS))
            return FALSE;
        return TRUE;
    }
    /* Renamed organizational tabs survive relaunch even when empty
     * (macOS #177). */
    if (d->custom_name && d->custom_name[0]) return TRUE;
    return d->backup_filepath != NULL &&
           g_file_test(d->backup_filepath, G_FILE_TEST_EXISTS);
}

/* GAP-62 — -nosession: every save/restore becomes a no-op, regardless
 * of which caller (quit paths, plugin NPPM messages) asks. */
static gboolean s_session_disabled;
void session_set_disabled(gboolean d) { s_session_disabled = d; }

/* GAP-132 — TRUE once the AUTOMATIC (default-file) restore of this run
 * actually reopened at least one document. Feeds the empty-session
 * preserve guard in session_save() below; an -openSession restore does
 * NOT count (it read a different file than the one the guard protects). */
static gboolean s_did_restore;

/* GH linux#19 (macOS dfabea0) — crash-recovery state. */
static gboolean s_wrote_tabs_this_run;  /* a tab-listing session.xml was
                                         * written by THIS run: the GAP-132
                                         * preserve guard must not bring the
                                         * prior session back (closed files
                                         * would resurrect). */
static gboolean s_quitting;             /* quit owns the final save */
static gchar   *s_last_fingerprint;     /* what the last periodic write saw */

/* GAP-132 — macOS sessionPersistenceEnabled (MainWindowController.mm:11543):
 * remember-session pref ON and -nosession absent. The single seam for the
 * automatic exit-path decisions; keeps main.c's two quit routes and
 * editor_close_all_quit from re-deriving (and diverging on) the rule. */
gboolean session_persistence_enabled(void)
{
    return g_prefs.remember_session && !s_session_disabled;
}

/* Core writer. Returns FALSE only when session.xml was attempted and
 * could not be written (the periodic sync retries on the next tick);
 * every deliberate early-out returns TRUE. */
static gboolean session_save_core(void)
{
    if (s_session_disabled) return TRUE;
    /* ALL docs — primary + both split notebooks. Tabs moved to a split
     * view were previously invisible to the session (macOS issue #162's
     * data loss; same bug existed here). Split docs restore flattened
     * into the primary view for now — content safety first, view
     * topology later. */
    GPtrArray *docs = editor_all_docs();
    NppDoc *active_doc = editor_current_doc();

    int active_saved = 0;   /* active doc not in the saved subset → 0
                             * (handled by restore's bounds check anyway) */
    int emitted_total = 0;
    for (guint i = 0; i < docs->len; i++) {
        NppDoc *d = g_ptr_array_index(docs, i);
        if (!session_wants_doc(d)) continue;
        if (d == active_doc) active_saved = emitted_total;
        emitted_total++;
    }

    /* GAP-132 — empty-session preserve guard (macOS issue #87, refined —
     * MainWindowController.mm:4610-4622). Original case: pref toggled OFF,
     * quit (save skipped), relaunch to one empty untitled tab, pref back
     * ON, quit — without the guard that empty quit wipes the prior
     * session. Refinement: if THIS run actually restored the session, an
     * empty save means the user deliberately closed everything — honor it.
     *   s_did_restore | emitted_total==0 → action
     *   ──────────────┼──────────────────────────────
     *   TRUE          | write the empty session (user's close persists)
     *   FALSE         | return — preserve the prior session.xml
     * Returning here also skips backup_quarantine_stale(): with zero
     * emitted docs the active set is empty, so the sweep would quarantine
     * EVERY snapshot the preserved session still references. */
    /* GH linux#19: once THIS run has written a tab-listing session, the
     * prior session.xml is gone — preserving would resurrect files the
     * user has since closed, so an empty set is then written as well. */
    if (emitted_total == 0 && !s_did_restore && !s_wrote_tabs_this_run) {
        g_ptr_array_free(docs, TRUE);
        return TRUE;
    }

    GString *xml = g_string_new(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n"
        "<NotepadPlus>\n");

    /* Window frame stashed by on_window_delete (main.c) before
     * session_save() ran. If unset, skip the element. */
    if (s_stashed_w > 0 && s_stashed_h > 0) {
        g_string_append_printf(xml,
            "\t<WindowFrame width=\"%d\" height=\"%d\""
            " x=\"%d\" y=\"%d\" maximized=\"%s\" />\n",
            s_stashed_w, s_stashed_h, s_stashed_x, s_stashed_y,
            s_stashed_max ? "yes" : "no");
    }

    g_string_append_printf(xml,
        "\t<Session activeIndex=\"%d\">\n"
        "\t\t<mainView activeIndex=\"0\">\n",
        active_saved);

    for (guint i = 0; i < docs->len; i++) {
        NppDoc *doc = g_ptr_array_index(docs, i);
        if (!session_wants_doc(doc)) continue;

        ScintillaObject *s = SCINTILLA(doc->sci);
        /* GAP-132c — Windows/macOS session format: startPos is the ANCHOR
         * and endPos the CARET (MainWindowController.mm:4553-4554), so a
         * backward selection records startPos > endPos and the direction
         * survives the round-trip. The old GETSELECTIONSTART/END pair
         * normalised the order and lost it. */
        sptr_t startPos     = scintilla_send_message(s, SCI_GETANCHOR,     0, 0);
        sptr_t endPos       = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
        sptr_t selMode      = scintilla_send_message(s, SCI_GETSELECTIONMODE,  0, 0);
        sptr_t first_line   = scintilla_send_message(s, SCI_GETFIRSTVISIBLELINE,0, 0);
        sptr_t xoffset      = scintilla_send_message(s, SCI_GETXOFFSET,        0, 0);
        sptr_t scroll_width = scintilla_send_message(s, SCI_GETSCROLLWIDTH,    0, 0);

        gchar *bookmarks = bookmark_lines_csv(doc->sci);
        gchar *folds     = fold_lines_csv(doc->sci);

        gchar *esc_path  = doc->filepath
            ? g_markup_escape_text(doc->filepath, -1) : g_strdup("");
        gchar *esc_enc   = g_markup_escape_text(doc->encoding ? doc->encoding : "UTF-8", -1);
        gchar *esc_lang  = g_markup_escape_text(doc->language ? doc->language : "", -1);
        gchar *esc_custom = g_markup_escape_text(
            doc->custom_name ? doc->custom_name : "", -1);
        gchar *esc_backup= doc->backup_filepath
            ? g_markup_escape_text(doc->backup_filepath, -1) : g_strdup("");
        gchar *esc_recov = g_markup_escape_text(
            doc->recovered_from_name ? doc->recovered_from_name : "", -1);
        /* Whatever the manifest references, this process has seen. */
        if (doc->backup_filepath && doc->backup_filepath[0])
            backup_note_known(doc->backup_filepath);

        g_string_append_printf(xml,
            "\t\t\t<File filename=\"%s\""
            " untitledIndex=\"%d\""
            " firstVisibleLine=\"%ld\" xOffset=\"%ld\""
            " startPos=\"%ld\" endPos=\"%ld\" selMode=\"%ld\""
            " scrollWidth=\"%ld\""
            " encoding=\"%s\" hasBOM=\"%s\""
            " language=\"%s\""
            " userReadOnly=\"%s\""
            " customTabName=\"%s\""
            " recoveredFromName=\"%s\""
            " tabColorId=\"%d\" pinned=\"%s\" RTL=\"%s\""
            " backupFilePath=\"%s\""
            " bookmarks=\"%s\""
            " folds=\"%s\" />\n",
            esc_path,
            doc->filepath ? 0 : doc->new_index,
            (long)first_line, (long)xoffset,
            (long)startPos, (long)endPos, (long)selMode,
            (long)scroll_width,
            esc_enc, doc->has_bom ? "yes" : "no",
            esc_lang,
            doc->user_readonly ? "yes" : "no",
            esc_custom,
            esc_recov,
            doc->color_tag, doc->pinned ? "yes" : "no",
            editor_text_direction_rtl(doc->sci) ? "yes" : "no",
            esc_backup,
            bookmarks, folds);

        g_free(bookmarks);
        g_free(folds);
        g_free(esc_path);
        g_free(esc_enc);
        g_free(esc_lang);
        g_free(esc_custom);
        g_free(esc_backup);
        g_free(esc_recov);
    }
    g_ptr_array_free(docs, TRUE);

    g_string_append(xml,
        "\t\t</mainView>\n"
        "\t</Session>\n"
        "</NotepadPlus>\n");

    gchar *dir = npp_user_dir();
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);

    GError *err = NULL;
    if (!g_file_set_contents(session_path(), xml->str, -1, &err)) {
        /* GAP-177 (macOS 865ba06) — the surviving OLD session.xml still
         * references the previous backups, and the quarantine below keys
         * off THIS session's references. Bail before it, or freshly
         * claimed snapshots would be swept while the old ones are what
         * the next launch will actually read. */
        g_warning("session_save: %s — keeping the previous session and "
                  "skipping the backup quarantine", err->message);
        g_error_free(err);
        g_string_free(xml, TRUE);
        return FALSE;
    }
    g_string_free(xml, TRUE);
    if (emitted_total > 0)
        s_wrote_tabs_this_run = TRUE;

    /* GAP-116a (macOS 5e1c814) — quarantine backup files no longer
     * referenced by any open editor, NON-destructively: moved to
     * backup/.trash/<stamp>/ and aged out after a week. Runs here, at
     * the end of the session save, exactly like macOS saveSession.
     * Retro-cleans Save-As orphans (the old-basename snapshot is
     * unreferenced the moment the doc's path changes) and, later, the
     * old-style names left behind by the GAP-116 backup renaming. */
    backup_quarantine_stale();
    return TRUE;
}

void session_save(void)
{
    (void)session_save_core();
}

void session_set_quitting(void)
{
    s_quitting = TRUE;
}

/* The parts of every session tab that crash recovery depends on: which
 * tabs exist and in what order, their file/backup paths, names, language
 * and flags. Caret, scroll, folds and bookmarks are deliberately left
 * out — they change constantly and are refreshed by the next write
 * anyway (macOS _sessionManifestFingerprint). */
static gchar *session_fingerprint(void)
{
    GString *fp = g_string_new(NULL);
    GPtrArray *docs = editor_all_docs();
    for (guint i = 0; i < docs->len; i++) {
        NppDoc *d = g_ptr_array_index(docs, i);
        g_string_append_printf(fp, "%p%s%s%s%s%s%d%d%d%d%d",
            (void *)d,
            d->filepath ? d->filepath : "",
            d->backup_filepath ? d->backup_filepath : "",
            d->custom_name ? d->custom_name : "",
            d->recovered_from_name ? d->recovered_from_name : "",
            d->language ? d->language : "",
            d->modified, d->user_readonly, d->pinned,
            d->color_tag, d->new_index);
    }
    g_ptr_array_free(docs, TRUE);
    return g_string_free(fp, FALSE);
}

void session_manifest_sync(void)
{
    if (s_quitting || s_session_disabled) return;
    if (!session_persistence_enabled()) return;
    gchar *fp = session_fingerprint();
    if (s_last_fingerprint && strcmp(fp, s_last_fingerprint) == 0) {
        g_free(fp);
        return;
    }
    g_free(fp);
    if (!session_save_core())
        return;                        /* not written — retry next tick */
    /* The save itself can assign backup claims (a tab's first backup),
     * so record the state it left behind, not the one that triggered. */
    g_free(s_last_fingerprint);
    s_last_fingerprint = session_fingerprint();
}

/* ------------------------------------------------------------------ */
/* Restore                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    char  filepath[1024];
    int   untitled_index; /* >0 → untitled tab restored from backup */
    char *custom_name;    /* GAP-33 — renamed untitled tab, or NULL */
    char *recovered_from; /* GH #19 — original name of a recovered tab */
    long  first_line;
    long  xoffset;
    long  start_pos;
    long  end_pos;
    long  sel_mode;
    long  scroll_width;
    char  encoding[32];
    int   has_bom;
    char  language[32];
    int   user_readonly;
    int   tab_color;      /* 0 = none, 1..5 */
    int   pinned;
    int   rtl;      /* GAP-153 — macOS session RTL field */
    char  backup_filepath[1024];
    gchar *bookmarks;     /* heap-allocated CSV */
    gchar *folds;         /* heap-allocated CSV */
} SessionEntry;

typedef struct {
    int           active_index;
    SessionEntry *entries;
    int           count;
    int           cap;

    gboolean has_frame;
    int      win_w, win_h, win_x, win_y;
    gboolean win_max;
} ParseState;

static void xml_start(GMarkupParseContext *ctx, const gchar *el,
                      const gchar **names, const gchar **vals,
                      gpointer ud, GError **err)
{
    (void)ctx; (void)err;
    ParseState *st = (ParseState *)ud;

    if (strcmp(el, "WindowFrame") == 0) {
        for (int i = 0; names[i]; i++) {
            const char *k = names[i], *v = vals[i];
            if      (!strcmp(k, "width"))     st->win_w = atoi(v);
            else if (!strcmp(k, "height"))    st->win_h = atoi(v);
            else if (!strcmp(k, "x"))         st->win_x = atoi(v);
            else if (!strcmp(k, "y"))         st->win_y = atoi(v);
            else if (!strcmp(k, "maximized")) st->win_max = !strcmp(v, "yes");
        }
        st->has_frame = TRUE;
        return;
    }

    if (strcmp(el, "Session") == 0) {
        for (int i = 0; names[i]; i++)
            if (strcmp(names[i], "activeIndex") == 0)
                st->active_index = atoi(vals[i]);
        return;
    }

    if (strcmp(el, "File") != 0) return;

    if (st->count >= st->cap) {
        st->cap = st->cap ? st->cap * 2 : 8;
        st->entries = g_realloc(st->entries,
                                (gsize)st->cap * sizeof(SessionEntry));
    }
    SessionEntry *e = &st->entries[st->count];
    memset(e, 0, sizeof(*e));
    snprintf(e->encoding, sizeof(e->encoding), "UTF-8");
    e->bookmarks = NULL;
    e->folds = NULL;
    e->start_pos = -1;
    e->end_pos   = -1;

    for (int i = 0; names[i]; i++) {
        const char *k = names[i], *v = vals[i];
        if      (!strcmp(k, "filename"))         g_strlcpy(e->filepath, v, sizeof(e->filepath));
        else if (!strcmp(k, "firstVisibleLine")) e->first_line = atol(v);
        else if (!strcmp(k, "xOffset"))          e->xoffset    = atol(v);
        else if (!strcmp(k, "startPos"))         e->start_pos  = atol(v);
        else if (!strcmp(k, "endPos"))           e->end_pos    = atol(v);
        else if (!strcmp(k, "caretPosition")) {
            /* Legacy attr (single position); fall back if startPos
             * not present. */
            if (e->start_pos < 0) e->start_pos = atol(v);
            if (e->end_pos   < 0) e->end_pos   = atol(v);
        }
        else if (!strcmp(k, "selMode"))          e->sel_mode     = atol(v);
        else if (!strcmp(k, "scrollWidth"))      e->scroll_width = atol(v);
        else if (!strcmp(k, "encoding"))         g_strlcpy(e->encoding, v, sizeof(e->encoding));
        else if (!strcmp(k, "hasBOM"))           e->has_bom = !strcmp(v, "yes");
        else if (!strcmp(k, "language"))         g_strlcpy(e->language, v, sizeof(e->language));
        else if (!strcmp(k, "userReadOnly"))     e->user_readonly = !strcmp(v, "yes");
        else if (!strcmp(k, "untitledIndex"))    e->untitled_index = atoi(v);
        else if (!strcmp(k, "tabColorId"))       e->tab_color = atoi(v);
        else if (!strcmp(k, "pinned"))           e->pinned = !strcmp(v, "yes");
        else if (!strcmp(k, "RTL"))              e->rtl = !strcmp(v, "yes");
        else if (!strcmp(k, "backupFilePath"))   g_strlcpy(e->backup_filepath, v, sizeof(e->backup_filepath));
        else if (!strcmp(k, "bookmarks"))        e->bookmarks = g_strdup(v);
        else if (!strcmp(k, "folds"))            e->folds = g_strdup(v);
        else if (!strcmp(k, "customTabName"))    e->custom_name = g_strdup(v);
        else if (!strcmp(k, "recoveredFromName")) { if (*v) e->recovered_from = g_strdup(v); }
    }
    /* Named entries need a path; untitled entries need a backup file to
     * restore content from. */
    if (e->filepath[0] || (e->untitled_index > 0 &&
        (e->backup_filepath[0] || (e->custom_name && e->custom_name[0]))))
        st->count++;
}

static GMarkupParser s_parser = { xml_start, NULL, NULL, NULL, NULL };

/* GAP-59 (macOS issue #215): a session written before the config-dir
 * migration references snapshots under ~/.nextpad++/backup/. When the
 * recorded path no longer exists, look for a file with the same
 * basename in the CURRENT backup dir — the migration moved it there.
 * Returns a path that exists, or NULL. Caller frees. */
static gchar *resolve_backup_path(const char *recorded)
{
    if (!recorded || !*recorded) return NULL;
    if (g_file_test(recorded, G_FILE_TEST_EXISTS))
        return g_strdup(recorded);
    gchar *base = g_path_get_basename(recorded);
    gchar *cand = npp_local_file("backup", base);   /* pinned local */
    g_free(base);
    if (g_file_test(cand, G_FILE_TEST_EXISTS))
        return cand;
    g_free(cand);
    return NULL;
}

void session_restore(void)
{
    session_restore_from(NULL);
}

/* GAP-62 — restore from an explicit session file (-openSession), or the
 * default session when path is NULL. */
void session_restore_from(const char *path)
{
    /* An explicit -openSession file must load even under -nosession
     * (N++ semantics: -nosession suppresses the AUTOMATIC session). */
    if (s_session_disabled && !path) return;
    gchar *xml = NULL;
    gboolean ok = path
        ? g_file_get_contents(path, &xml, NULL, NULL)
        : g_file_get_contents(session_path(), &xml, NULL, NULL);
    if (!ok)
        return;

    ParseState st = { 0, NULL, 0, 0 };
    GMarkupParseContext *ctx = g_markup_parse_context_new(&s_parser, 0, &st, NULL);
    g_markup_parse_context_parse(ctx, xml, -1, NULL);
    g_markup_parse_context_free(ctx);
    g_free(xml);

    if (st.count == 0) {
        g_free(st.entries);
        return;
    }

    int restored = 0;
    int last_page = -1;

    /* GH #7 — the startup placeholder "new 1". editor_open_path adopts a
     * pristine empty untitled tab in place (file entries consume it), but
     * the untitled-snapshot branch below creates a NEW doc, so a session
     * whose only tab was a dirty scratchpad restored NEXT TO the
     * placeholder: two "New 1" tabs, one empty. Remember the lone
     * pristine untitled now; if the restore brought anything in and it is
     * STILL pristine afterwards, close it (macOS restoreLastSession never
     * creates the placeholder in the first place). */
    NppDoc *placeholder = NULL;
    {
        GPtrArray *docs = editor_all_docs();
        if (docs->len == 1) {
            NppDoc *d0 = g_ptr_array_index(docs, 0);
            if (d0 && d0->sci && !d0->filepath &&
                !(d0->custom_name && d0->custom_name[0]) && !d0->modified &&
                scintilla_send_message(SCINTILLA(d0->sci),
                                       SCI_GETLENGTH, 0, 0) == 0)
                placeholder = d0;
        }
        g_ptr_array_free(docs, TRUE);
    }

    for (int i = 0; i < st.count; i++) {
        SessionEntry *e = &st.entries[i];
        gboolean untitled = (e->filepath[0] == '\0');

        if (untitled) {
            /* Untitled tab restored from its quit snapshot. The backup
             * is REQUIRED (parser enforced it) — without content there
             * is nothing to restore. resolve_backup_path remaps paths
             * recorded before the config-dir migration (GAP-59). */
            gchar *content = NULL;
            gsize  content_len = 0;
            gchar *bp = e->backup_filepath[0]
                ? resolve_backup_path(e->backup_filepath) : NULL;
            if (bp) g_file_get_contents(bp, &content, &content_len, NULL);
            /* A renamed-but-empty tab restores with no content (macOS
             * #177: organizational tabs survive relaunch); anything else
             * without a readable snapshot has nothing to restore. */
            if (!content &&
                !(e->custom_name && e->custom_name[0])) {
                g_free(bp);
                g_free(e->bookmarks); g_free(e->folds); g_free(e->custom_name);
                g_free(e->recovered_from);
                continue;
            }
            editor_new_doc();
            NppDoc *nd = editor_current_doc();
            if (nd) {
                nd->new_index = e->untitled_index;   /* label re-renders on
                                                        the modify event */
                if (e->custom_name && e->custom_name[0]) {
                    g_free(nd->custom_name);
                    nd->custom_name = g_strdup(e->custom_name);
                }
                if (e->recovered_from && e->recovered_from[0]) {
                    g_free(nd->recovered_from_name);
                    nd->recovered_from_name = g_strdup(e->recovered_from);
                }
                if (content) {
                    /* Length-aware insert (macOS parity): SETTEXT
                     * strlen()s and truncates at the first NUL — a
                     * snapshot of a binary/NUL-embedded buffer must
                     * restore byte-complete. GOTOPOS 0 keeps SETTEXT's
                     * caret-at-start when no selection was recorded. */
                    scintilla_send_message(SCINTILLA(nd->sci), SCI_CLEARALL, 0, 0);
                    scintilla_send_message(SCINTILLA(nd->sci), SCI_ADDTEXT,
                                           (uptr_t)content_len, (sptr_t)content);
                    /* GAP-175 — snapshots restore with their own EOLs. */
                    scintilla_send_message(SCINTILLA(nd->sci), SCI_SETEOLMODE,
                        (uptr_t)editor_detect_eol(content, content_len), 0);
                    scintilla_send_message(SCINTILLA(nd->sci), SCI_GOTOPOS, 0, 0);
                }
                /* Restoring is not editing — reset the change-history
                 * baseline (needs an empty undo stack; the restore
                 * itself is not undoable, which is fine on a fresh
                 * session). */
                scintilla_send_message(SCINTILLA(nd->sci),
                                       SCI_EMPTYUNDOBUFFER, 0, 0);
                changehistory_clear(nd->sci);
                /* No SETSAVEPOINT: the buffer is intentionally left in
                 * the modified state (it has no on-disk home yet).
                 * Re-snapshot right away so a crash before the next
                 * clean quit still has an on-disk copy to restore.
                 * GAP-116: adopt the recorded claim first so the
                 * re-snapshot reuses the SAME backup file (stable path
                 * across sessions — the macOS backupFilePath contract)
                 * instead of claiming a fresh one and orphaning it. */
                if (bp) {
                    backup_note_known(bp);        /* restored by this run */
                    g_free(nd->backup_filepath);
                    nd->backup_filepath = bp;
                    bp = NULL;
                }
                nd->dirty_from_backup = TRUE;     /* GH #19 — savepoint is
                                                   * the backup text */
                backup_snapshot_now(nd);
            }
            g_free(bp);
            g_free(content);
        } else {
            if (!g_file_test(e->filepath, G_FILE_TEST_EXISTS)) {
                g_free(e->bookmarks); g_free(e->folds); g_free(e->custom_name);
                g_free(e->recovered_from);
                continue;
            }
            /* Unsaved edits snapshot: the session recorded a backup for
             * this file — its content is NEWER than the disk copy. It
             * must be read into memory BEFORE editor_open_path: opening
             * sets a Scintilla savepoint, whose SAVEPOINTREACHED handler
             * calls backup_clean() and deletes the snapshot from disk.
             * (Verified live — reading after open finds the file gone.) */
            gchar *backup_content = NULL;
            gsize  backup_len = 0;
            gchar *bp = NULL;
            if (e->backup_filepath[0]) {
                bp = resolve_backup_path(e->backup_filepath);
                if (bp)
                    g_file_get_contents(bp, &backup_content, &backup_len, NULL);
            }
            if (!editor_open_path(e->filepath)) {
                g_free(bp);
                g_free(backup_content);
                g_free(e->bookmarks); g_free(e->folds); g_free(e->custom_name);
                g_free(e->recovered_from);
                continue;
            }
            /* Apply the newer backup content over the disk copy and
             * leave the doc modified — exactly what the quit path
             * promised ("reload from backup, marked as modified").
             * Previously the path was stored but never read back,
             * silently dropping the edits. */
            if (backup_content) {
                NppDoc *bd = editor_current_doc();
                if (bd) {
                    /* Length-aware insert (macOS parity) — see the
                     * untitled-snapshot site above for the rationale. */
                    scintilla_send_message(SCINTILLA(bd->sci),
                                           SCI_CLEARALL, 0, 0);
                    scintilla_send_message(SCINTILLA(bd->sci),
                                           SCI_ADDTEXT, (uptr_t)backup_len,
                                           (sptr_t)backup_content);
                    /* GAP-175 — the backup, not the disk copy, sets EOL. */
                    scintilla_send_message(SCINTILLA(bd->sci), SCI_SETEOLMODE,
                        (uptr_t)editor_detect_eol(backup_content, backup_len), 0);
                    scintilla_send_message(SCINTILLA(bd->sci),
                                           SCI_GOTOPOS, 0, 0);
                    scintilla_send_message(SCINTILLA(bd->sci),
                                           SCI_EMPTYUNDOBUFFER, 0, 0);
                    changehistory_clear(bd->sci);
                    /* GAP-116: since backup_clean() now removes only a
                     * doc's OWN claim, the open-time savepoint no longer
                     * deletes this snapshot. Adopt the recorded claim so
                     * the re-snapshot reuses the same backup file across
                     * sessions (macOS backupFilePath contract). */
                    if (bp) {
                        backup_note_known(bp);    /* restored by this run */
                        g_free(bd->backup_filepath);
                        bd->backup_filepath = bp;
                        bp = NULL;
                    }
                    bd->dirty_from_backup = TRUE; /* GH #19 */
                    backup_snapshot_now(bd);
                }
                g_free(backup_content);
            } else if (e->encoding[0]) {
                /* GAP-121 — re-decode with the SESSION's charset when it
                 * differs from what open-time detection guessed. The old
                 * relabel-only restore showed mojibake for any encoding
                 * uchardet can't sniff (CP861, short Windows-1253 files,
                 * …). Skipped when backup content was applied — that
                 * text is already UTF-8 and newer than the disk copy. */
                NppDoc *rd = editor_current_doc();
                if (rd && rd->encoding &&
                    strcmp(rd->encoding, e->encoding) != 0)
                    editor_reload_as(e->encoding);
            }
            g_free(bp);
        }

        NppDoc *doc = editor_current_doc();
        if (doc) {
            ScintillaObject *s = SCINTILLA(doc->sci);
            scintilla_send_message(s, SCI_SETFIRSTVISIBLELINE, (uptr_t)e->first_line, 0);
            scintilla_send_message(s, SCI_SETXOFFSET,         (uptr_t)e->xoffset, 0);
            if (e->scroll_width > 0)
                scintilla_send_message(s, SCI_SETSCROLLWIDTH, (uptr_t)e->scroll_width, 0);
            /* GAP-132c — startPos=anchor, endPos=caret (Windows format);
             * a backward selection has endPos < startPos and SCI_SETSEL
             * (anchor, caret) handles either order. The old
             * `end >= start` requirement silently DROPPED backward
             * selections, leaving the caret at 0. Old Linux sessions
             * (always start <= end) still restore identically. */
            if (e->start_pos >= 0 && e->end_pos >= 0) {
                scintilla_send_message(s, SCI_SETSELECTIONMODE, (uptr_t)e->sel_mode, 0);
                scintilla_send_message(s, SCI_SETSEL, (uptr_t)e->start_pos, (sptr_t)e->end_pos);
            }
            scintilla_send_message(s, SCI_SCROLLCARET, 0, 0);

            if (doc->encoding) g_free(doc->encoding);
            doc->encoding = g_strdup(e->encoding);
            doc->has_bom = (gboolean)e->has_bom;

            if (e->language[0]) {
                g_free(doc->language);
                doc->language = g_strdup(e->language);
                /* main.c also tracks the lexer assignment via the
                 * "npp-lang" g-object data, set by Language-menu actions.
                 * Setting it directly keeps the lexer untouched but lets
                 * NPPM_GETCURRENTLANGTYPE report the right value. */
                g_object_set_data_full(G_OBJECT(doc->sci), "npp-lang",
                                       g_strdup(e->language), g_free);
            }
            if (e->user_readonly) {
                doc->user_readonly = TRUE;
                scintilla_send_message(s, SCI_SETREADONLY, 1, 0);
            }
            if (e->backup_filepath[0]) {
                g_free(doc->backup_filepath);
                doc->backup_filepath = g_strdup(e->backup_filepath);
                backup_note_known(doc->backup_filepath);
            }
            /* Tab colour + pin state (macOS session.plist parity). */
            if (e->tab_color >= 1 && e->tab_color <= 5)
                editor_set_tab_color(doc->sci, e->tab_color);
            if (e->pinned)
                editor_set_tab_pinned(doc->sci, TRUE);
            if (e->rtl)   /* GAP-153 — full setup: bidi + keys + wrap */
                editor_set_text_direction(doc->sci, TRUE);
            if (e->bookmarks && *e->bookmarks)
                apply_csv_lines(doc->sci, e->bookmarks, apply_bookmark_line);
            if (e->folds && *e->folds)
                apply_csv_lines(doc->sci, e->folds, apply_fold_line);
        }

        if (restored == st.active_index)
            last_page = editor_current_page();
        restored++;
        g_free(e->bookmarks);
        g_free(e->folds);
        g_free(e->custom_name);
        g_free(e->recovered_from);
    }

    /* GH #7 — drop the untouched placeholder (see above). Guard that it
     * still exists and stayed pristine: a file entry may have adopted it
     * (filepath set) and the user cannot have typed into it mid-restore. */
    if (restored > 0 && placeholder) {
        GPtrArray *docs = editor_all_docs();
        gboolean alive = FALSE;
        for (guint i = 0; i < docs->len && !alive; i++)
            alive = (g_ptr_array_index(docs, i) == placeholder);
        g_ptr_array_free(docs, TRUE);
        gboolean pristine =
            alive && !placeholder->filepath && !placeholder->modified &&
            !(placeholder->custom_name && placeholder->custom_name[0]) &&
            scintilla_send_message(SCINTILLA(placeholder->sci),
                                   SCI_GETLENGTH, 0, 0) == 0;
        if (pristine)
            editor_close_sci(placeholder->sci);
        if (g_getenv("NPP_SESSION_DEBUG")) {
            GPtrArray *after = editor_all_docs();
            g_message("[session] restored=%d placeholder=%s tabs=%u",
                      restored, pristine ? "closed" : "kept", after->len);
            g_ptr_array_free(after, TRUE);
        }
    }

    if (last_page >= 0) {
        GtkWidget *nb = editor_get_notebook();
        gtk_notebook_set_current_page(GTK_NOTEBOOK(nb), last_page);
    }

    /* GAP-132 — arm the empty-session guard: the DEFAULT session was
     * genuinely restored this run, so a later save of zero docs means the
     * user closed everything on purpose. Explicit -openSession restores
     * (path != NULL) leave the guard armed in preserve mode. */
    if (!path && restored > 0)
        s_did_restore = TRUE;

    g_free(st.entries);
}

/* ------------------------------------------------------------------ */
/* GH linux#19 (macOS dfabea0, #382) — unclean-exit recovery            */
/* ------------------------------------------------------------------ */

/* The translated "(recovered)" tab-name format, as a printf format.
 * Catalog id 90472 ships the macOS-style "%@ (recovered)"; convert the
 * placeholder to %s and fall back hard if a catalog ever mangles it. */
static gint npp_strpp_cmp(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

static gchar *recovered_name_format(void)
{
    const char *raw = i18n_translate("%@ (recovered)");
    GString *out = g_string_new(NULL);
    for (const char *p = raw; *p; p++) {
        if (p[0] == '%' && p[1] == '@') { g_string_append(out, "%s"); p++; }
        else if (p[0] == '%')           { g_string_append(out, "%%"); }
        else                              g_string_append_c(out, *p);
    }
    if (!strstr(out->str, "%s")) {
        g_string_free(out, TRUE);
        return g_strdup("%s (recovered)");
    }
    return g_string_free(out, FALSE);
}

/* Open each backup in the backup dir written at/after `since` that this
 * process has not already seen, as a modified untitled tab named
 * "<original> (recovered)". Only files with our name signature are
 * candidates: the backup dir can be user-chosen and hold foreign files,
 * and adopting one would also DELETE it when the tab closes (macOS
 * _recoverOrphanedBackupsModifiedSince:, including its PR-#383 hole fix).
 * What session.xml merely NAMES does not count as seen — only what the
 * restore actually adopted; an entry the restore skipped (its named file
 * vanished, say) leaves a backup that is still someone's unsaved text. */
int session_recover_orphans(time_t since)
{
    gchar *dir = npp_backup_dir();
    GDir  *d   = g_dir_open(dir, 0, NULL);
    if (!d) {
        g_free(dir);
        return 0;
    }

    /* Sorted scan for a deterministic tab order. */
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    const char *n;
    while ((n = g_dir_read_name(d)))
        g_ptr_array_add(names, g_strdup(n));
    g_dir_close(d);
    /* g_ptr_array_sort passes gchar** (sort_values needs GLib >= 2.76,
     * above the Jammy build tier's 2.72). */
    g_ptr_array_sort(names, (GCompareFunc)npp_strpp_cmp);

    gchar *fmt = recovered_name_format();
    /* The marker text ("<something> (recovered)" minus the name): strip
     * it from the original so a tab recovered twice keeps ONE marker. */
    gchar **halves = g_strsplit(fmt, "%s", 2);
    const char *marker = (halves[0] && halves[1] && halves[1][0])
                             ? halves[1] : " (recovered)";

    int recovered = 0;
    for (guint i = 0; i < names->len; i++) {
        const char *name = g_ptr_array_index(names, i);
        if (name[0] == '.') continue;                  /* .trash, dotfiles */
        if (!backup_name_has_signature(name)) continue;
        gchar *full = g_build_filename(dir, name, NULL);
        GStatBuf st;
        if (g_file_test(full, G_FILE_TEST_IS_SYMLINK) ||
            g_lstat(full, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_mtime < since || backup_is_known(full)) {
            g_free(full);
            continue;
        }
        if (st.st_size == 0) {                         /* no text to lose */
            backup_note_known(full);
            g_free(full);
            continue;
        }
        gchar *content = NULL;
        gsize  len = 0;
        if (!g_file_get_contents(full, &content, &len, NULL)) {
            g_warning("recovery: could not read backup %s", full);
            g_free(full);
            continue;
        }

        /* "<original>@stamp[-N]" — the original name may contain '@',
         * so split on the LAST one; then drop any existing marker. */
        gchar *original;
        {
            const char *at = strrchr(name, '@');
            original = (at && at > name) ? g_strndup(name, (gsize)(at - name))
                                         : g_strdup(name);
            if (marker[0]) {
                gchar **parts = g_strsplit(original, marker, -1);
                gchar *joined = g_strjoinv("", parts);
                g_strfreev(parts);
                g_free(original);
                original = joined;
            }
            if (!original[0]) {
                g_free(original);
                original = g_strdup(name);
            }
        }

        editor_new_doc();
        NppDoc *nd = editor_current_doc();
        if (!nd) {
            g_free(original); g_free(content); g_free(full);
            break;
        }
        /* Name it BEFORE the text lands so the modify-event label
         * refresh already shows "<original> (recovered)". */
        g_free(nd->custom_name);
        nd->custom_name = g_strdup_printf(fmt, original);
        g_free(nd->recovered_from_name);
        nd->recovered_from_name = original;            /* ownership moved */

        scintilla_send_message(SCINTILLA(nd->sci), SCI_CLEARALL, 0, 0);
        scintilla_send_message(SCINTILLA(nd->sci), SCI_ADDTEXT,
                               (uptr_t)len, (sptr_t)content);
        scintilla_send_message(SCINTILLA(nd->sci), SCI_SETEOLMODE,
            (uptr_t)editor_detect_eol(content, len), 0);
        scintilla_send_message(SCINTILLA(nd->sci), SCI_GOTOPOS, 0, 0);
        /* Same recipe as the session restore above: empty the undo
         * history WITHOUT a new savepoint, so the buffer stays modified
         * and no amount of undoing can ever "reach" a savepoint and
         * trick the host into deleting the only copy. */
        scintilla_send_message(SCINTILLA(nd->sci), SCI_EMPTYUNDOBUFFER, 0, 0);
        changehistory_clear(nd->sci);

        g_free(nd->backup_filepath);
        nd->backup_filepath = g_strdup(full);          /* keep backing here */
        nd->dirty_from_backup = TRUE;                  /* GH #19 */
        backup_note_known(full);
        g_utime(full, NULL);           /* still qualifies if THIS run crashes
                                        * before its first tick */
        g_message("recovery: reopened unsaved backup %s", full);
        recovered++;
        g_free(content);
        g_free(full);
    }

    g_strfreev(halves);
    g_free(fmt);
    g_ptr_array_free(names, TRUE);
    g_free(dir);
    return recovered;
}

/* ------------------------------------------------------------------ */
/* Read just the WindowFrame (no tab loading)                          */
/* ------------------------------------------------------------------ */

gboolean session_get_saved_geometry(int *width, int *height,
                                    int *x, int *y,
                                    gboolean *maximized)
{
    gchar *xml = NULL;
    if (!g_file_get_contents(session_path(), &xml, NULL, NULL))
        return FALSE;

    ParseState st = { 0 };
    GMarkupParseContext *ctx = g_markup_parse_context_new(&s_parser, 0, &st, NULL);
    g_markup_parse_context_parse(ctx, xml, -1, NULL);
    g_markup_parse_context_free(ctx);
    g_free(xml);

    /* Free the parsed entries — caller only wants frame info. */
    for (int i = 0; i < st.count; i++) {
        g_free(st.entries[i].bookmarks);
        g_free(st.entries[i].folds);
    }
    g_free(st.entries);

    if (!st.has_frame) return FALSE;
    if (width)     *width     = st.win_w;
    if (height)    *height    = st.win_h;
    if (x)         *x         = st.win_x;
    if (y)         *y         = st.win_y;
    if (maximized) *maximized = st.win_max;
    return TRUE;
}
