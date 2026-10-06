#ifndef EDITOR_H
#define EDITOR_H

#include <gtk/gtk.h>
#include "sci_c.h"

typedef struct {
    GtkWidget    *sci;
    char         *filepath;           /* NULL = unsaved */
    char         *custom_name;        /* GAP-33 — user-renamed untitled tab
                                       * (macOS customTabName, #177); NULL
                                       * unless renamed. Cleared on save-as. */
    char         *encoding;           /* e.g. "UTF-8", "ISO-8859-1" — does NOT
                                       * include BOM marker; see has_bom field */
    gboolean      has_bom;            /* file carries a UTF byte-order mark on
                                       * disk (matches macOS hasBOM in
                                       * session.plist tab dict). */
    gboolean      user_readonly;      /* user-toggled Read-Only flag (Edit menu).
                                       * Separate from file-system read-only —
                                       * macOS calls this userReadOnly. */
    char         *language;           /* current language name (e.g. "cpp"),
                                       * separate from filepath-derived
                                       * heuristic so Language menu override
                                       * survives session round-trip. */
    char         *backup_filepath;    /* path of the snapshot under
                                       * ~/.nextpad++/backup/ for crash
                                       * recovery — matches macOS
                                       * backupFilePath in session.plist. */
    char         *recovered_from_name;/* GH #19 (macOS dfabea0) — for a tab
                                       * recovered from an orphaned backup:
                                       * the name it had before the crash.
                                       * Save As suggests it instead of the
                                       * "(recovered)" tab title. NULL
                                       * otherwise; cleared on save. */
    gboolean      dirty_from_backup;  /* GH #19 — buffer was loaded from a
                                       * backup snapshot: the Scintilla save
                                       * point is the backup text, NOT any
                                       * file, so reaching it (undo back to
                                       * the load point) must neither clear
                                       * `modified` nor delete the backup —
                                       * that file is the only copy. Cleared
                                       * by a real save or a disk reload. */
    gboolean      modified;
    int           new_index;          /* "new N" label when filepath==NULL */
    gboolean      word_wrap;          /* per-tab word wrap state */
    GFileMonitor *file_monitor;       /* watches filepath for external changes */
    gboolean      ignore_next_change; /* suppress the event caused by our own save */
    gboolean      monitoring;         /* tail-f auto-reload on every external change */
    gboolean      external_change_pending; /* GAP-120 — external change seen
                                       * while the app was inactive or the
                                       * tab hidden; prompt deferred until
                                       * both hold (macOS 4f8f134 #281). */
    gboolean      external_change_muted;   /* GAP-129 — user answered "Keep
                                       * current" with unsaved edits; stop
                                       * re-asking until they are saved or
                                       * discarded (macOS ee43ced #296). */
    int           color_tag;          /* 0 = none, 1..5 = Red/Orange/Yellow/Green/Blue.
                                       * Matches macOS DocumentListPanel color column
                                       * used to visually flag related docs. */
    gboolean      pinned;             /* user-pinned tab — sticks at the top of the
                                       * doc list and survives Close All but This. */
    gint64        last_edit;          /* GAP-194 (macOS lastEditDate, #354) —
                                       * unix seconds of the last content
                                       * change (creation time until the
                                       * first edit); shown in the tab
                                       * tooltip for untitled tabs. */
} NppDoc;

/* Initialise — call once, returns the GtkNotebook to embed in the window */
GtkWidget *editor_init(GtkWidget *window);

/* Document access */
NppDoc    *editor_current_doc(void);
NppDoc    *editor_doc_at(int page);

/* Every open document across the primary AND both split notebooks,
 * primary first. Tabs moved to a split view are NOT reachable through
 * editor_doc_at() — any whole-app walk (Save All, quit, session) must
 * use this. Caller frees the array only: g_ptr_array_free(a, TRUE). */
GPtrArray *editor_all_docs(void);
/* GAP-107 — bring a doc to the front in whichever view owns it (primary
 * or a split pane); FALSE if it is in none. */
gboolean   editor_activate_doc(NppDoc *doc);
int        editor_page_count(void);
int        editor_current_page(void);
GtkWidget *editor_get_notebook(void);
/* GAP-102 — the + / tab-list / close controls, hosted by the toolbar
 * (both appearance styles), mirroring the macOS kTBTabControls item. */
GtkWidget *editor_make_tab_controls(void);

/* File operations (dialogs shown when path is NULL / as appropriate) */
void       editor_new_doc(void);
gboolean   editor_open_dialog(void);               /* shows GTK open dialog */
gboolean   editor_open_path(const char *path);     /* open a specific file   */
void       editor_update_window_title(void);       /* GAP-152 — title live-apply */
/* GAP-153 — RTL text direction (portable macOS halves: key mirrors +
 * forced wrap; flag tracked per widget — the GTK backend ignores
 * SETBIDIRECTIONAL and GETBIDIRECTIONAL always reads 0). */
void       editor_set_text_direction(GtkWidget *sci, gboolean rtl);
gboolean   editor_text_direction_rtl(GtkWidget *sci);
/* GAP-154 — Post-It/Distraction-Free chrome: hide the tab bar or
 * restore it to its pref/tabstrip-driven state. */
void       editor_set_tab_bar_hidden_override(gboolean hide);
/* GAP-155 — Hide Lines with boundary markers + per-block margin-click
 * unhide (macOS hideLinesInSelection/_unhideMarkerAtLine). */
void       editor_hide_lines_selection(GtkWidget *sci);
gboolean   editor_unhide_at_line(GtkWidget *sci, int line);

/* GAP-37 — clickable links: re-mark the visible range of one editor /
 * full-clear + re-mark every editor after a pref change. */
void       editor_update_clickable_links(GtkWidget *sci);
void       editor_refresh_clickable_links(void);

/* GAP-34 — move the current tab: -2 start, -1 back, +1 fwd, +2 end. */
void       editor_move_current_tab(int dir);

/* GAP-40 — persistent, all-document view-symbol toggles. */
void       editor_set_show_all_chars(gboolean on);
void       editor_set_show_whitespace(gboolean on);
void       editor_set_show_eol(gboolean on);
/* GAP-165 — session-wide, persisted View toggles (macOS toggleWordWrap: /
 * toggleIndentGuides: / toggleLineNumbers: write the default and propagate
 * to every editor). */
void       editor_set_word_wrap(gboolean on);
/* GAP-175 — EOL mode (SC_EOL_*) detected from loaded text; pref fallback. */
int        editor_detect_eol(const char *utf8, gsize utf8_len);
void       editor_set_show_indent_guides(gboolean on);
void       editor_set_show_line_numbers(gboolean on);
void       editor_mark_dirty(NppDoc *doc);        /* GAP-88i force-dirty    */
gboolean   editor_save(void);                      /* save current doc       */
gboolean   editor_save_at(int page);               /* save specific page     */
gboolean   editor_save_all(void);                  /* save all modified docs  */
gboolean   editor_save_as_dialog(void);            /* shows GTK save dialog  */
gboolean   editor_save_copy_as(void);             /* save copy to new path, keep current */
gboolean   editor_rename(void);                   /* rename file / untitled tab */
/* GAP-33 — display name for tabs/titles: basename, custom name, or "new N". */
const char *editor_doc_display_name(const NppDoc *doc, char *buf, size_t n);
void       editor_refresh_all_tab_labels(void);
/* GAP-32 — apply the "wrap tabs" pref (build/dissolve the flow strip). */
void       editor_tabstrip_sync(void);
void       editor_reload_current(void);            /* reload current doc from disk */
gboolean   editor_plugin_reload_file(const char *path,
                                     gboolean with_alert); /* GAP-190 */
void       editor_reload_as(const char *encoding); /* re-read with forced encoding */
gboolean   editor_close_page(int page);            /* -1 = current           */
gboolean   editor_close_sci(GtkWidget *sci);        /* close one exact tab     */

/* Close-page variant for close-MULTIPLE loops. Callers hold a local
 * gboolean dsa = FALSE and pass &dsa to every call in the batch: the
 * unsaved-changes prompt then offers "Don't Save All", which discards
 * the current doc and suppresses the prompt for the rest of the batch
 * (macOS issue #214 parity). */
gboolean   editor_close_page_multi(int page, gboolean *dont_save_all);
gboolean   editor_close_all_but_current(void);
gboolean   editor_close_all_but_pinned(void);   /* GAP-95 */

/* GAP-107 — GtkOverlay over the editor area; host for the update card. */
GtkWidget *editor_card_host(void);
void       editor_close_all_quit(GApplication *app);

/* Split views (#3) — move/clone the focused editor to the secondary
 * vertical (right) or horizontal (bottom) view; Reset View collapses
 * both secondaries back into the primary. */
void       editor_move_to_view(gboolean vertical);
void       editor_clone_to_view(gboolean vertical);
void       editor_reset_view(void);
gboolean   editor_split_active(void);

/* Synchronised scrolling between the primary and secondary split view. */
void       editor_set_sync_scroll(gboolean vertical, gboolean enable);

/* Reload every tab's save-state / pin / close icons after a light/dark
 * appearance switch. */
void       editor_refresh_tab_chrome(void);

/* Tab pinning — NppDoc.pinned is the single source of truth, shared with
 * the Document List. A pinned tab hides its × and blocks close. */
gboolean   editor_tab_pinned(GtkWidget *sci);
void       editor_set_tab_pinned(GtkWidget *sci, gboolean pinned);

/* Tab colour — NppDoc.color_tag (0 = none, 1..5), shared with the
 * Document List. Draws a 3px top stripe on the tab (macOS NppTabBar). */
gint       editor_tab_color(GtkWidget *sci);
void       editor_set_tab_color(GtkWidget *sci, int slot);
void       editor_apply_tab_color(GtkWidget *sci);

/* Set img's contents to the same toolbar floppy icon the tab strip uses
 * (resources/icons/{light|dark}/toolbar/regular/save_off{,_red}.png).
 * `modified` toggles between the saved and red-modified variants.
 * `pixel_size` lets the caller pick the rendered size (tabs use 11 px;
 * the doc-list panel uses 14 px to match macOS NSTableView rows). */
void       editor_apply_save_status_icon(GtkWidget *img, gboolean modified,
                                         int pixel_size);

/* Hex string ("#RRGGBB") for tab colour slot 1..5; NULL for 0/out-of-range.
 * Single source of truth for the palette — main.c's tab-stripe CSS and
 * the colour-swatch menu labels both read from here. */
const char *editor_tab_color_hex(int slot);

/* Pango markup label for a "Apply Color N"-style menu item:
 *   <span color='#FCE386'>■</span>  Apply Color 1
 * Caller frees the returned string with g_free. Slots outside 1..5
 * return a plain g_strdup(label) with no swatch glyph. The label
 * argument is XML-escaped, so user-translated strings are safe. */
char       *editor_tab_color_markup_label(int slot, const char *label);

/* Edit operations on current document */
void editor_undo(void);
void editor_redo(void);
void editor_cut(void);
void editor_copy(void);
void editor_paste(void);
void editor_select_all(void);
void editor_goto_line_dialog(void);

/* Re-apply current theme styles to all open editors. */
void editor_reapply_styles(void);

/* Re-apply g_prefs to all open editors (call after changing preferences). */
void editor_apply_prefs(void);

/* Implemented in main.c, called from editor.c / toolbar.c */
void main_toggle_bookmark_at_line(GtkWidget *sci, int line);
void main_recent_file_add(const char *path);
void main_sync_encoding_menu(const char *enc);
void main_apply_view_symbols(GtkWidget *sci); /* apply margin widths to one sci */
void main_doclist_refresh(void);              /* rebuild Document List panel */
void main_do_print(void);                     /* straight to default printer (Print Now) */
void main_do_print_dialog(void);              /* show the system print dialog */
void main_chrome_update(void);                /* GAP-170 — recompute toolbar/status/tab/menu chrome */

/* Open a file (or switch to it if already open) then jump to a 1-based line. */
void   editor_open_and_goto(const char *path, int line);

/* GAP-131 — reveal a found match: unfold its lines, jump-scroll to the
 * vertical middle when off-screen (no-op when visible), scroll the whole
 * match into view horizontally, select it with the caret at the
 * direction-appropriate end (Windows displaySectionCentered port). */
void   editor_display_section_centered(GtkWidget *sci, sptr_t pos_start,
                                       sptr_t pos_end, gboolean downwards);

/* Incremental search bar (Ctrl+I) */
void editor_incr_search_show(void);
void editor_incr_search_close(void);

/* Auto-Insert matched pairs engine (GAP-12) — invoked by the editor's
 * SCN_CHARADDED handler after `ch` was typed at the caret. */
void editor_auto_insert_on_char(GtkWidget *sci, int ch);

/* Convenience send to current doc */
sptr_t editor_send(unsigned int msg, uptr_t wp, sptr_t lp);

#endif /* EDITOR_H */
