/* findinfiles.c — Find in Files dialog for the GTK3 Linux port. */
#include "findinfiles.h"
#include "findreplace.h"   /* findreplace_expand_extended (GAP-122) */
#include <glib/gstdio.h>  /* g_stat — preserve file mode on replace */
#include "gtk_compat.h"
#include "searchresults.h"
#include "editor.h"
#include "i18n.h"
#include <string.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* Tree column indices                                                 */
/* ------------------------------------------------------------------ */
enum { COL_TEXT, COL_WEIGHT, COL_FILEPATH, COL_LINE, N_COLS };

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */
static GtkWidget    *s_dialog       = NULL;
static GtkWidget    *s_find_entry   = NULL;
static GtkWidget    *s_dir_entry    = NULL;
static GtkWidget    *s_filter_entry = NULL;
static GtkWidget    *s_chk_case     = NULL;
static GtkWidget    *s_chk_word     = NULL;
static GtkWidget    *s_chk_subdirs  = NULL;
static GtkWidget    *s_btn_find     = NULL;
static GtkWidget    *s_status_lbl   = NULL;
static GtkTreeStore *s_store        = NULL;
static GtkWidget    *s_tree_view    = NULL;
static GtkWidget    *s_parent_win   = NULL;

/* ------------------------------------------------------------------ */
/* Hit and result types                                                */
/* ------------------------------------------------------------------ */
typedef struct { char *filepath; int line; char *text;
                 int match_start; int match_len; /* GAP-143: byte offsets in text, -1 none */
} FifHit;

typedef struct {
    GPtrArray *hits;
    int        file_count;
    int        files_scanned;     /* GAP-143: every candidate read */
    int        mode;              /* GAP-143: header [Mode: …] suffix */
    gboolean   match_case, whole_word;
    char      *needle;
    FifSearchDone done;       /* GAP-136: optional completion status cb */
    gpointer      done_user;
} FifResult;

static void fif_hit_free(gpointer p)
{
    FifHit *h = p;
    g_free(h->filepath);
    g_free(h->text);
    g_free(h);
}

/* ------------------------------------------------------------------ */
/* File filter matching                                               */
/* ------------------------------------------------------------------ */
static gboolean name_matches_filter(const char *name, const char *filter)
{
    if (!filter || !*filter || strcmp(filter, "*") == 0 || strcmp(filter, "*.*") == 0)
        return TRUE;
    /* GAP-163f — accept every separator the two ports emit: Windows
     * ';', macOS ", " (comma+space), and bare spaces. */
    gchar **parts = g_strsplit_set(filter, "; ,", -1);
    gboolean ok = FALSE;
    for (int i = 0; parts[i] && !ok; i++) {
        gchar *p = g_strstrip(parts[i]);
        if (*p) {
            GPatternSpec *spec = g_pattern_spec_new(p);
            ok = g_pattern_spec_match_string(spec, name);
            g_pattern_spec_free(spec);
        }
    }
    g_strfreev(parts);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Search job (passed to thread)                                      */
/* ------------------------------------------------------------------ */
typedef struct {
    char     *needle;
    char     *directory;
    char     *filter;
    gboolean  match_case;
    gboolean  whole_word;
    gboolean  subdirs;
    gboolean  hidden;      /* GAP-141: search dot-files / dot-dirs */
    gboolean  dot_nl;      /* GAP-141: regex `.` matches newline */
    int       mode;        /* 0=Normal 1=Extended 2=Regex (GAP-122) */
    FifProgress progress;          /* GAP-141: optional, main thread */
    gpointer    progress_user;
    gint64      last_progress_us;  /* worker-side throttle stamp */
    GPtrArray *paths;      /* GAP-136: explicit file list (owned; char*).
                              Non-NULL → iterate it instead of walking
                              `directory` (which is then unused). */
    FifSearchDone on_search_done;   /* GAP-136: optional, main thread */
    gpointer      on_search_done_user;
    GPtrArray *hits;       /* output: array of FifHit* */
    int        file_count; /* output */
    int        files_scanned; /* output (GAP-143) — every file read */
    /* ── Replace in Files (GAP-122) ── */
    char      *replacement;        /* NULL = search job */
    int        total_replacements; /* only replacements that reached disk */
    int        changed_files;      /* files actually written */
    GPtrArray *write_failures;     /* char*: "path: error" */
    FifReplaceDone on_done;        /* main-thread completion */
    gpointer   on_done_user;
} FifJob;

/* Build the search regex honouring the Normal/Extended/Regex mode.
 * (Previously the mode was accepted by findinfiles_run and then DROPPED —
 * the needle was always regex-escaped, so the Regex and Extended radios
 * silently did nothing for Find in Files. Fixed as part of GAP-122; both
 * search and replace now share this.)
 * Whole-word wraps \b only for non-regex modes, as in Windows N++.
 * MULTILINE keeps ^/$ line-anchored for regex replace on whole files. */
static GRegex *fif_build_regex(FifJob *job, GError **err)
{
    GRegexCompileFlags cflags =
        (job->match_case ? 0 : G_REGEX_CASELESS) | G_REGEX_MULTILINE;
    /* GAP-141 — ". matches newline" (regex mode only). Inert for the
     * line-based search scan, meaningful for whole-file replace. */
    if (job->mode == 2 && job->dot_nl) cflags |= G_REGEX_DOTALL;
    gchar *pattern = NULL;
    if (job->mode == 2) {                       /* Regex — raw pattern */
        pattern = g_strdup(job->needle);
    } else {
        char *expanded = (job->mode == 1)
            ? findreplace_expand_extended(job->needle)
            : (char *)job->needle;
        gchar *escaped = g_regex_escape_string(expanded, -1);
        pattern = job->whole_word
                  ? g_strdup_printf("\\b%s\\b", escaped)
                  : g_strdup(escaped);
        g_free(escaped);
        if (expanded != job->needle) free(expanded);
    }
    if (job->mode == 2 && job->whole_word) {
        gchar *wrapped = g_strdup_printf("\\b(?:%s)\\b", pattern);
        g_free(pattern); pattern = wrapped;
    }
    GRegex *rx = g_regex_new(pattern, cflags, 0, err);
    g_free(pattern);
    return rx;
}

/* GAP-141 — marshal a per-file progress tick to the main thread
 * (macOS _findInFiles progressBlock: "Searching… N hit(s) — file").
 * Throttled worker-side to ~12 posts/s; macOS posts per file, but an
 * unthrottled g_idle_add per file floods the GTK main loop on big
 * trees. The completion status is always exact. */
typedef struct {
    char       *basename;
    int         hits;
    FifProgress cb;
    gpointer    user;
} FifProgressMsg;

static gboolean progress_idle(gpointer data)
{
    FifProgressMsg *m = data;
    m->cb(m->basename, m->hits, m->user);
    g_free(m->basename);
    g_free(m);
    return G_SOURCE_REMOVE;
}

static void maybe_post_progress(FifJob *job, const char *filepath)
{
    if (!job->progress) return;
    gint64 now = g_get_monotonic_time();
    if (job->last_progress_us && now - job->last_progress_us < 80000)
        return;
    job->last_progress_us = now;
    FifProgressMsg *m = g_new0(FifProgressMsg, 1);
    m->basename = g_path_get_basename(filepath);
    m->hits     = (int)job->hits->len;
    m->cb       = job->progress;
    m->user     = job->progress_user;
    g_idle_add(progress_idle, m);
}

static void search_file(const char *filepath, FifJob *job, GRegex *regex)
{
    gchar *contents = NULL;
    gsize  length   = 0;
    if (!g_file_get_contents(filepath, &contents, &length, NULL))
        return;

    gchar **lines = g_strsplit(contents, "\n", -1);
    g_free(contents);

    job->files_scanned++;   /* GAP-143: "of N searched" header */
    gboolean any = FALSE;
    for (int i = 0; lines[i]; i++) {
        /* strip trailing \r for CRLF files */
        gsize ll = strlen(lines[i]);
        if (ll > 0 && lines[i][ll - 1] == '\r')
            lines[i][ll - 1] = '\0';

        GMatchInfo *mi = NULL;
        if (g_regex_match(regex, lines[i], 0, &mi)) {
            /* GAP-143: first match's byte span, shifted for the strip. */
            gint ms = -1, me = -1;
            g_match_info_fetch_pos(mi, 0, &ms, &me);
            FifHit *h   = g_new(FifHit, 1);
            h->filepath = g_strdup(filepath);
            h->line     = i + 1;
            char *stripped = g_strstrip(lines[i]);
            long lead = stripped - lines[i];
            h->text = g_strdup(stripped);
            if (ms >= 0 && me > ms) {
                long len = (long)strlen(h->text);
                long a = ms - lead, b = me - lead;
                if (a < 0) a = 0;
                if (b > len) b = len;
                h->match_start = (a < len && b > a) ? (int)a : -1;
                h->match_len   = (a < len && b > a) ? (int)(b - a) : 0;
            } else {
                h->match_start = -1;
                h->match_len   = 0;
            }
            g_ptr_array_add(job->hits, h);
            any = TRUE;
        }
        g_match_info_free(mi);
    }
    g_strfreev(lines);
    if (any) job->file_count++;
    maybe_post_progress(job, filepath);   /* GAP-141 */
}

/* GAP-141 — hidden-entry policy matches macOS SearchEngine.mm:822-830:
 * unless "In hidden folders" is on, BOTH dot-directories and dot-files
 * are skipped (previously dot-files were searched unconditionally). */
static void search_dir(const char *dirpath, FifJob *job, GRegex *regex)
{
    GDir *dir = g_dir_open(dirpath, 0, NULL);
    if (!dir) return;

    const gchar *name;
    while ((name = g_dir_read_name(dir))) {
        if (!job->hidden && name[0] == '.') continue;
        gchar *full = g_build_filename(dirpath, name, NULL);
        if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
            if (job->subdirs)
                search_dir(full, job, regex);
        } else if (name_matches_filter(name, job->filter)) {
            search_file(full, job, regex);
        }
        g_free(full);
    }
    g_dir_close(dir);
}

static gboolean post_results(gpointer data);

/* ────────────────────────────────────────────────────────────────────
 * GAP-122 — Replace in Files engine
 * ──────────────────────────────────────────────────────────────────── */
typedef struct {
    const char *replacement;
    gboolean    literal;   /* Normal/Extended: append verbatim */
    int         count;
} FifReplEval;

/* g_regex_replace_eval callback: count every match and append either the
 * literal replacement or the backreference-expanded one (regex mode —
 * GLib expands \1 / \g<1> via g_match_info_expand_references, the same
 * syntax N++ uses). */
static gboolean fif_repl_eval(const GMatchInfo *mi, GString *out, gpointer d)
{
    FifReplEval *ev = d;
    ev->count++;
    if (ev->literal) {
        g_string_append(out, ev->replacement);
    } else {
        GError *err = NULL;
        char *x = g_match_info_expand_references(mi, ev->replacement, &err);
        if (x) { g_string_append(out, x); g_free(x); }
        else if (err) g_error_free(err);
    }
    return FALSE;
}

static void replace_file(const char *filepath, FifJob *job, GRegex *regex)
{
    gchar *contents = NULL;
    gsize  length   = 0;
    /* Unreadable → skip, mirroring the search side (macOS: `continue`). */
    if (!g_file_get_contents(filepath, &contents, &length, NULL))
        return;

    /* Binary / non-UTF-8 → skip SILENTLY, not as a failure. GRegex refuses
     * invalid UTF-8 ("isolated byte with 0x80 bit set"), and reporting that
     * as a write failure floods the summary with every PNG/binary in the
     * tree (observed live). macOS gets this for free: stringWithContents-
     * OfFile:NSUTF8StringEncoding returns nil and the loop does `continue`.
     * A default "*.*" filter makes this the common case, not a corner. */
    if (!g_utf8_validate(contents, (gssize)length, NULL)) {
        g_free(contents);
        return;
    }

    FifReplEval ev = { job->replacement, job->mode != 2, 0 };
    GError *err = NULL;
    char *replaced = g_regex_replace_eval(regex, contents, (gssize)length, 0,
                                          0, fif_repl_eval, &ev, &err);
    if (!replaced) {
        if (err) {
            g_ptr_array_add(job->write_failures,
                g_strdup_printf("%s: %s", filepath, err->message));
            g_error_free(err);
        }
        g_free(contents);
        return;
    }

    /* e033363 — skip writes when the replacement is a textual no-op
     * ("foo"->"foo", regex (foo)->\1): no mtime bump (timestamp build
     * systems, spurious file-changed prompts), and the file reports 0
     * replacements, matching what actually reached disk. */
    size_t new_len = strlen(replaced);
    if (ev.count > 0 &&
        !(new_len == length && memcmp(replaced, contents, length) == 0)) {
        GError *werr = NULL;
        /* Atomic write-temp + rename (as macOS writeToFile:atomically:YES),
         * but the mode MUST be carried over explicitly: the rename installs
         * a brand-new inode, so a plain g_file_set_contents() would reset
         * permissions to 0666&~umask — verified to turn a 755 shell script
         * into 664, silently making it non-executable. That matters far
         * more on Linux than on macOS, so we preserve the original mode
         * (g_file_set_contents_full, glib >= 2.66; Jammy has 2.72).
         * Counts are credited only on a successful write. */
        GStatBuf st;
        int fmode = (g_stat(filepath, &st) == 0) ? (int)(st.st_mode & 07777)
                                                 : 0644;
        if (g_file_set_contents_full(filepath, replaced, (gssize)new_len,
                                     G_FILE_SET_CONTENTS_CONSISTENT,
                                     fmode, &werr)) {
            job->total_replacements += ev.count;
            job->changed_files++;
        } else {
            g_ptr_array_add(job->write_failures,
                g_strdup_printf("%s: %s", filepath,
                                werr ? werr->message : "unknown write error"));
            if (werr) g_error_free(werr);
        }
    }
    g_free(replaced);
    g_free(contents);
}

/* GAP-136 — explicit-list traversal shared by search and replace (the
 * macOS findInFilePaths shape). The filter applies per basename exactly
 * like the directory walk; beyond that, files the user listed in a
 * project are taken as-is — no hidden-file skip, an explicitly added
 * dotfile is intentional. Vanished files are skipped silently (macOS:
 * unreadable → continue). */
static void walk_paths(FifJob *job, GRegex *regex,
                       void (*per_file)(const char *, FifJob *, GRegex *))
{
    for (guint i = 0; i < job->paths->len; i++) {
        const char *p = g_ptr_array_index(job->paths, i);
        if (!p || !g_file_test(p, G_FILE_TEST_IS_REGULAR)) continue;
        gchar *base = g_path_get_basename(p);
        gboolean pass = name_matches_filter(base, job->filter);
        g_free(base);
        if (pass) per_file(p, job, regex);
    }
}

static void replace_dir(const char *dirpath, FifJob *job, GRegex *regex)
{
    GDir *dir = g_dir_open(dirpath, 0, NULL);
    if (!dir) return;
    const gchar *name;
    while ((name = g_dir_read_name(dir))) {
        if (!job->hidden && name[0] == '.') continue;   /* GAP-141 */
        gchar *full = g_build_filename(dirpath, name, NULL);
        if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
            if (job->subdirs)
                replace_dir(full, job, regex);
        } else if (name_matches_filter(name, job->filter)) {
            replace_file(full, job, regex);
        }
        g_free(full);
    }
    g_dir_close(dir);
}

static gboolean replace_done_idle(gpointer data)
{
    FifJob *job = data;
    if (job->on_done)
        job->on_done(job->total_replacements, job->changed_files,
                     job->write_failures, job->on_done_user);
    g_ptr_array_free(job->write_failures, TRUE);
    if (job->paths) g_ptr_array_free(job->paths, TRUE);
    g_free(job->needle); g_free(job->replacement);
    g_free(job->directory); g_free(job->filter);
    g_free(job);
    return G_SOURCE_REMOVE;
}

static gpointer replace_thread(gpointer data)
{
    FifJob *job = data;
    GError *err = NULL;
    GRegex *regex = fif_build_regex(job, &err);
    if (regex) {
        if (job->paths) walk_paths(job, regex, replace_file);   /* GAP-136 */
        else            replace_dir(job->directory, job, regex);
        g_regex_unref(regex);
    } else if (err) {
        g_ptr_array_add(job->write_failures,
            g_strdup_printf("pattern: %s", err->message));
        g_error_free(err);
    }
    g_idle_add(replace_done_idle, job);
    return NULL;
}

static gpointer search_thread(gpointer data)
{
    FifJob *job = data;

    GError *err   = NULL;
    GRegex *regex = fif_build_regex(job, &err);

    if (regex) {
        if (job->paths) walk_paths(job, regex, search_file);    /* GAP-136 */
        else            search_dir(job->directory, job, regex);
        g_regex_unref(regex);
    } else if (err) {
        g_error_free(err);
    }

    FifResult *res  = g_new(FifResult, 1);
    res->hits       = job->hits;
    res->file_count = job->file_count;
    res->files_scanned = job->files_scanned;      /* GAP-143 */
    res->mode          = job->mode;
    res->match_case    = job->match_case;
    res->whole_word    = job->whole_word;
    res->needle     = g_strdup(job->needle); /* copy before freeing job */
    res->done       = job->on_search_done;
    res->done_user  = job->on_search_done_user;

    if (job->paths) g_ptr_array_free(job->paths, TRUE);
    g_free(job->needle);
    g_free(job->directory);
    g_free(job->filter);
    g_free(job);

    g_idle_add(post_results, res);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Idle: populate tree with results (runs on main thread)            */
/* ------------------------------------------------------------------ */
static gboolean post_results(gpointer data)
{
    FifResult *res = data;

    /* If the legacy Find-in-Files dialog isn't open (we were invoked
     * from the new 5-tab Find window via findinfiles_run), still feed
     * the dockable Search Results panel — that's the only sink the
     * user sees. The OLD-dialog tree-population block below is guarded
     * by a separate s_dialog check. */
    gboolean have_old_dialog = (s_dialog != NULL);

    if (have_old_dialog)
        gtk_widget_set_sensitive(s_btn_find, TRUE);

    if (res->hits->len == 0) {
        if (have_old_dialog)
            gtk_label_set_text(GTK_LABEL(s_status_lbl), i18n_translate("No matches found."));
        /* Still emit an empty header so the Search Results panel shows
         * what was searched. */
        searchresults_begin(res->needle, res->mode,
                            res->match_case, res->whole_word);
        searchresults_end(0, res->file_count, res->files_scanned);
        if (res->done) res->done(0, 0, res->done_user);   /* GAP-136 */
        g_ptr_array_unref(res->hits);
        g_free(res->needle);
        g_free(res);
        return G_SOURCE_REMOVE;
    }

    /* Group hits by file (preserve encounter order) */
    GPtrArray  *files   = g_ptr_array_new();
    GHashTable *by_file = g_hash_table_new(g_str_hash, g_str_equal);

    for (guint i = 0; i < res->hits->len; i++) {
        FifHit    *h     = res->hits->pdata[i];
        GPtrArray *fhits = g_hash_table_lookup(by_file, h->filepath);
        if (!fhits) {
            fhits = g_ptr_array_new();
            g_hash_table_insert(by_file, h->filepath, fhits);
            g_ptr_array_add(files, h->filepath);
        }
        g_ptr_array_add(fhits, h);
    }

    /* Populate the legacy Find-in-Files dialog's tree store only when
     * that dialog actually exists. */
    if (have_old_dialog)
    for (guint fi = 0; fi < files->len; fi++) {
        const char *fp    = files->pdata[fi];
        GPtrArray  *fhits = g_hash_table_lookup(by_file, fp);

        char label[512];
        snprintf(label, sizeof(label), "%s  (%u %s)",
                 fp, fhits->len, fhits->len == 1 ? "hit" : "hits");

        GtkTreeIter parent;
        gtk_tree_store_append(s_store, &parent, NULL);
        gtk_tree_store_set(s_store, &parent,
                           COL_TEXT,     label,
                           COL_WEIGHT,   PANGO_WEIGHT_BOLD,
                           COL_FILEPATH, fp,
                           COL_LINE,     -1,
                           -1);

        for (guint hi = 0; hi < fhits->len; hi++) {
            FifHit *h = fhits->pdata[hi];
            char disp[2048];
            snprintf(disp, sizeof(disp), "  Line %d:   %s", h->line, h->text);

            GtkTreeIter child;
            gtk_tree_store_append(s_store, &child, &parent);
            gtk_tree_store_set(s_store, &child,
                               COL_TEXT,     disp,
                               COL_WEIGHT,   PANGO_WEIGHT_NORMAL,
                               COL_FILEPATH, fp,
                               COL_LINE,     h->line,
                               -1);
        }
    }

    if (have_old_dialog)
        gtk_tree_view_expand_all(GTK_TREE_VIEW(s_tree_view));

    /* Feed the same results into the dockable Search Results panel */
    searchresults_begin(res->needle, res->mode,
                        res->match_case, res->whole_word);
    for (guint fi = 0; fi < files->len; fi++) {
        const char *fp    = files->pdata[fi];
        GPtrArray  *fhits = g_hash_table_lookup(by_file, fp);
        searchresults_add_file(fp, (int)fhits->len);
        for (guint hi = 0; hi < fhits->len; hi++) {
            FifHit *h = fhits->pdata[hi];
            searchresults_add_hit(fp, h->line, h->text,
                                  h->match_start, h->match_len);
        }
    }
    searchresults_end((int)res->hits->len, res->file_count,
                      res->files_scanned);

    /* Free grouping structures */
    for (guint fi = 0; fi < files->len; fi++)
        g_ptr_array_unref(g_hash_table_lookup(by_file, files->pdata[fi]));
    g_hash_table_destroy(by_file);
    g_ptr_array_unref(files);

    if (have_old_dialog) {
        char status[128];
        snprintf(status, sizeof(status), "Found %u match%s in %d file%s.",
                 res->hits->len, res->hits->len == 1 ? "" : "es",
                 res->file_count, res->file_count == 1 ? "" : "s");
        gtk_label_set_text(GTK_LABEL(s_status_lbl), status);
    }

    if (res->done)                                        /* GAP-136 */
        res->done((int)res->hits->len, res->file_count, res->done_user);

    g_ptr_array_unref(res->hits);
    g_free(res->needle);
    g_free(res);
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Dialog callbacks                                                    */
/* ------------------------------------------------------------------ */
static void on_row_activated(GtkTreeView *tv, GtkTreePath *path,
                              GtkTreeViewColumn *col, gpointer d)
{
    (void)col; (void)d;
    GtkTreeModel *model = gtk_tree_view_get_model(tv);
    GtkTreeIter   iter;
    if (!gtk_tree_model_get_iter(model, &iter, path)) return;

    gchar *filepath = NULL;
    gint   line     = -1;
    gtk_tree_model_get(model, &iter, COL_FILEPATH, &filepath, COL_LINE, &line, -1);

    if (filepath && line > 0)
        editor_open_and_goto(filepath, line);
    g_free(filepath);
}

static void on_browse(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    GtkWidget *chooser = gtk_file_chooser_dialog_new(
        "Select Directory", GTK_WINDOW(s_dialog),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Select", GTK_RESPONSE_ACCEPT,
        NULL);
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT) {
        gchar *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        gtk_entry_set_text(GTK_ENTRY(s_dir_entry), folder ? folder : "");
        g_free(folder);
    }
    gtk_widget_destroy(chooser);
}

static void on_find_all(GtkButton *b, gpointer d)
{
    (void)b; (void)d;

    const char *needle = gtk_entry_get_text(GTK_ENTRY(s_find_entry));
    if (!needle || !*needle) return;
    const char *dir    = gtk_entry_get_text(GTK_ENTRY(s_dir_entry));
    if (!dir || !*dir) {
        gtk_label_set_text(GTK_LABEL(s_status_lbl), i18n_translate("Please select a directory."));
        return;
    }

    /* Clear previous results */
    gtk_tree_store_clear(s_store);
    gtk_label_set_text(GTK_LABEL(s_status_lbl), i18n_translate("Searching…"));
    gtk_widget_set_sensitive(s_btn_find, FALSE);

    const char *filter  = gtk_entry_get_text(GTK_ENTRY(s_filter_entry));
    gboolean match_case = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s_chk_case));
    gboolean whole_word = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s_chk_word));
    gboolean subdirs    = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s_chk_subdirs));

    FifJob *job      = g_new0(FifJob, 1);
    job->needle      = g_strdup(needle);
    job->directory   = g_strdup(dir);
    job->filter      = g_strdup(filter && *filter ? filter : "*.*");
    job->match_case  = match_case;
    job->whole_word  = whole_word;
    job->subdirs     = subdirs;
    job->hits        = g_ptr_array_new_with_free_func(fif_hit_free);
    job->file_count  = 0;

    g_thread_new("fif-search", search_thread, job);
}

static void on_clear(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    gtk_tree_store_clear(s_store);
    gtk_label_set_text(GTK_LABEL(s_status_lbl), "");
}

static void on_close(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    gtk_widget_hide(s_dialog);
}

/* ------------------------------------------------------------------ */
/* Dialog construction                                                 */
/* ------------------------------------------------------------------ */
static void build_dialog(GtkWidget *parent)
{
    s_dialog = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(s_dialog), i18n_translate("Find in Files"));
    gtk_window_set_default_size(GTK_WINDOW(s_dialog), 720, 540);
    if (parent)
        gtk_window_set_transient_for(GTK_WINDOW(s_dialog), GTK_WINDOW(parent));
    gtk_window_set_destroy_with_parent(GTK_WINDOW(s_dialog), TRUE);
    gtk_window_set_hide_on_close(GTK_WINDOW(s_dialog), TRUE);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start (vbox, 12);
    gtk_widget_set_margin_end   (vbox, 12);
    gtk_widget_set_margin_top   (vbox, 10);
    gtk_widget_set_margin_bottom(vbox, 10);
    gtk_container_add(GTK_CONTAINER(s_dialog), vbox);

    /* ---- Input grid ---- */
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing   (GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    npp_box_pack(GTK_BOX(vbox), grid, FALSE, 0);

    /* Row 0: Find what */
    GtkWidget *lbl_find = gtk_label_new(i18n_translate("Find what:"));
    gtk_widget_set_halign(lbl_find, GTK_ALIGN_END);
    s_find_entry = gtk_entry_new();
    gtk_widget_set_hexpand(s_find_entry, TRUE);
    g_signal_connect(s_find_entry, "activate", G_CALLBACK(on_find_all), NULL);
    gtk_grid_attach(GTK_GRID(grid), lbl_find,    0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), s_find_entry, 1, 0, 2, 1);

    /* Row 1: Directory */
    GtkWidget *lbl_dir = gtk_label_new(i18n_translate("Directory:"));
    gtk_widget_set_halign(lbl_dir, GTK_ALIGN_END);
    s_dir_entry = gtk_entry_new();
    gtk_widget_set_hexpand(s_dir_entry, TRUE);
    GtkWidget *btn_browse = gtk_button_new_with_label(i18n_translate("Browse…"));
    g_signal_connect(btn_browse, "clicked", G_CALLBACK(on_browse), NULL);
    gtk_grid_attach(GTK_GRID(grid), lbl_dir,    0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), s_dir_entry, 1, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), btn_browse,  2, 1, 1, 1);

    /* Row 2: Filters */
    GtkWidget *lbl_flt = gtk_label_new(i18n_translate("Filters:"));
    gtk_widget_set_halign(lbl_flt, GTK_ALIGN_END);
    s_filter_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(s_filter_entry), "*.*");
    gtk_widget_set_hexpand(s_filter_entry, TRUE);
    gtk_grid_attach(GTK_GRID(grid), lbl_flt,       0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), s_filter_entry, 1, 2, 2, 1);

    /* ---- Options ---- */
    GtkWidget *opts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 20);
    npp_box_pack(GTK_BOX(vbox), opts, FALSE, 0);
    s_chk_case   = gtk_check_button_new_with_label(i18n_translate("Match case"));
    s_chk_word   = gtk_check_button_new_with_label(i18n_translate("Whole word"));
    s_chk_subdirs = gtk_check_button_new_with_label(i18n_translate("Search in subdirectories"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s_chk_subdirs), TRUE);
    npp_box_pack(GTK_BOX(opts), s_chk_case, FALSE, 0);
    npp_box_pack(GTK_BOX(opts), s_chk_word, FALSE, 0);
    npp_box_pack(GTK_BOX(opts), s_chk_subdirs, FALSE, 0);

    /* ---- Buttons ---- */
    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    npp_box_pack(GTK_BOX(vbox), btns, FALSE, 0);
    s_btn_find         = gtk_button_new_with_label(i18n_translate("Find All"));
    GtkWidget *btn_clr = gtk_button_new_with_label(i18n_translate("Clear Results"));
    GtkWidget *btn_cls = gtk_button_new_with_label(i18n_translate("Close"));
    g_signal_connect(s_btn_find, "clicked", G_CALLBACK(on_find_all), NULL);
    g_signal_connect(btn_clr,    "clicked", G_CALLBACK(on_clear),    NULL);
    g_signal_connect(btn_cls,    "clicked", G_CALLBACK(on_close),    NULL);
    npp_box_pack(GTK_BOX(btns), s_btn_find, FALSE, 0);
    npp_box_pack(GTK_BOX(btns), btn_clr, FALSE, 0);
    npp_box_pack_end(GTK_BOX(btns), btn_cls, FALSE, 0);

    npp_box_pack(GTK_BOX(vbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, 2);

    /* ---- Results tree ---- */
    s_store = gtk_tree_store_new(N_COLS,
                                 G_TYPE_STRING,  /* COL_TEXT     */
                                 G_TYPE_INT,     /* COL_WEIGHT   */
                                 G_TYPE_STRING,  /* COL_FILEPATH */
                                 G_TYPE_INT);    /* COL_LINE     */

    s_tree_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(s_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(s_tree_view), FALSE);
    gtk_tree_view_set_activate_on_single_click(GTK_TREE_VIEW(s_tree_view), FALSE);
    g_signal_connect(s_tree_view, "row-activated", G_CALLBACK(on_row_activated), NULL);

    GtkCellRenderer   *renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *col      = gtk_tree_view_column_new_with_attributes(
        "Result", renderer, "text", COL_TEXT, "weight", COL_WEIGHT, NULL);
    gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(s_tree_view), col);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), s_tree_view);
    npp_box_pack(GTK_BOX(vbox), scroll, TRUE, 0);

    /* ---- Status label ---- */
    s_status_lbl = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(s_status_lbl), 0.0);
    npp_box_pack(GTK_BOX(vbox), s_status_lbl, FALSE, 0);

    gtk_widget_show_all(vbox);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
void findinfiles_show(GtkWidget *parent, const char *find_text)
{
    s_parent_win = parent;
    if (!s_dialog)
        build_dialog(parent);

    if (find_text && *find_text)
        gtk_entry_set_text(GTK_ENTRY(s_find_entry), find_text);

    gtk_window_present(GTK_WINDOW(s_dialog));
    gtk_widget_grab_focus(s_find_entry);
}

void findinfiles_run(const char *needle, const char *directory,
                     const char *filter, gboolean match_case,
                     gboolean whole_word, int mode, gboolean dot_nl,
                     gboolean subdirs, gboolean hidden,
                     FifProgress progress, gpointer progress_user,
                     FifSearchDone done, gpointer done_user)
{
    if (!needle || !*needle || !directory || !*directory) return;

    FifJob *job      = g_new0(FifJob, 1);
    job->needle      = g_strdup(needle);
    job->directory   = g_strdup(directory);
    job->filter      = g_strdup((filter && *filter) ? filter : "*.*");
    job->match_case  = match_case;
    job->whole_word  = whole_word;
    job->subdirs     = subdirs;
    job->hidden      = hidden;                    /* GAP-141 */
    job->dot_nl      = dot_nl;                    /* GAP-141 */
    job->mode        = mode;   /* was silently dropped pre-GAP-122 */
    job->progress        = progress;              /* GAP-141 */
    job->progress_user   = progress_user;
    job->on_search_done      = done;              /* GAP-141 */
    job->on_search_done_user = done_user;
    job->hits        = g_ptr_array_new_with_free_func(fif_hit_free);
    job->file_count  = 0;
    g_thread_new("fif-search", search_thread, job);
}

/* GAP-136 — Find in Projects: same worker over an explicit file list. */
void findinfiles_run_paths(const char *needle, GPtrArray *paths,
                           const char *filter, gboolean match_case,
                           gboolean whole_word, int mode, gboolean dot_nl,
                           FifSearchDone done, gpointer user)
{
    if (!needle || !*needle || !paths) {
        if (paths) g_ptr_array_free(paths, TRUE);
        return;
    }
    FifJob *job      = g_new0(FifJob, 1);
    job->needle      = g_strdup(needle);
    job->paths       = paths;                  /* ownership transferred */
    job->filter      = g_strdup((filter && *filter) ? filter : "*.*");
    job->match_case  = match_case;
    job->whole_word  = whole_word;
    job->mode        = mode;
    job->dot_nl      = dot_nl;                    /* GAP-141 */
    job->on_search_done      = done;
    job->on_search_done_user = user;
    job->hits        = g_ptr_array_new_with_free_func(fif_hit_free);
    job->file_count  = 0;
    g_thread_new("fip-search", search_thread, job);
}

void findinfiles_replace_run(const char *needle, const char *replacement,
                             const char *directory, const char *filter,
                             gboolean match_case, gboolean whole_word,
                             int mode, gboolean dot_nl,
                             gboolean subdirs, gboolean hidden,
                             FifReplaceDone done, gpointer user)
{
    if (!needle || !*needle || !directory || !*directory) return;

    FifJob *job      = g_new0(FifJob, 1);
    job->needle      = g_strdup(needle);
    job->replacement = g_strdup(replacement ? replacement : "");
    job->directory   = g_strdup(directory);
    job->filter      = g_strdup((filter && *filter) ? filter : "*.*");
    job->match_case  = match_case;
    job->whole_word  = whole_word;
    job->subdirs     = subdirs;
    job->hidden      = hidden;                    /* GAP-141 */
    job->dot_nl      = dot_nl;                    /* GAP-141 */
    job->mode        = mode;
    job->write_failures = g_ptr_array_new_with_free_func(g_free);
    job->on_done     = done;
    job->on_done_user = user;
    /* Extended mode expands escapes in the REPLACEMENT too (\n, \t…) —
     * same as this app's in-buffer Replace and macOS. */
    if (mode == 1) {
        char *r = findreplace_expand_extended(job->replacement);
        g_free(job->replacement);
        job->replacement = g_strdup(r);
        free(r);
    }
    g_thread_new("fif-replace", replace_thread, job);
}

/* GAP-136 — Replace in Projects: same one-shot engine (atomic writes,
 * no-op skip, mode preservation, capped failures) over the file list. */
void findinfiles_replace_run_paths(const char *needle,
                                   const char *replacement,
                                   GPtrArray *paths, const char *filter,
                                   gboolean match_case, gboolean whole_word,
                                   int mode, gboolean dot_nl,
                                   FifReplaceDone done, gpointer user)
{
    if (!needle || !*needle || !paths) {
        if (paths) g_ptr_array_free(paths, TRUE);
        return;
    }
    FifJob *job      = g_new0(FifJob, 1);
    job->needle      = g_strdup(needle);
    job->replacement = g_strdup(replacement ? replacement : "");
    job->paths       = paths;                  /* ownership transferred */
    job->filter      = g_strdup((filter && *filter) ? filter : "*.*");
    job->match_case  = match_case;
    job->whole_word  = whole_word;
    job->mode        = mode;
    job->dot_nl      = dot_nl;                    /* GAP-141 */
    job->write_failures = g_ptr_array_new_with_free_func(g_free);
    job->on_done     = done;
    job->on_done_user = user;
    if (mode == 1) {
        char *r = findreplace_expand_extended(job->replacement);
        g_free(job->replacement);
        job->replacement = g_strdup(r);
        free(r);
    }
    g_thread_new("fip-replace", replace_thread, job);
}
