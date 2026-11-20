/*
 * main.c — Nextpad++ Linux port entry point.
 *
 * G1: GtkApplication shell + single Scintilla. ✅
 * G2: stylestore + lexer wiring. ✅
 * G3.1: multi-tab via editor_init() returning a GtkNotebook; basic File menu
 *       (New / Open / Save / Save As / Save All / Close / Close All / Quit).
 *
 * The `main_*` callback functions at the bottom are what editor.c expects from
 * the host; each is a small dispatcher. Currently several are stubs that get
 * filled in later phases (recent files in G3.5, doclist refresh in G3.15,
 * window-title refresh wires here in G3.1).
 */

#include <gtk/gtk.h>
#include "gtk_compat.h"
#include <glib/gstdio.h>      /* GStatBuf, g_stat  — GAP-110 */
#include <glib-unix.h>         /* g_unix_signal_add — GH #19 */
#include <signal.h>
#include <unistd.h>
#include <sys/utsname.h>      /* uname             — GAP-110 */
#include <sys/resource.h>     /* getrusage         — GAP-110 */
#include <unistd.h>           /* getpid, sysconf   — GAP-110 */
#include <locale.h>           /* setlocale         — GAP-110 */
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "sci_c.h"
#include "branding.h"
#include "stylestore.h"
#include "lexer.h"
#include "editor.h"
#include "encoding.h"
#include "prefs.h"
#include "i18n.h"
#include "toolbar.h"
#include "updatecheck.h"
#include "updatecard.h"
#include "recent.h"
#include "langsmgr.h"
#include "macrobatch.h"
#include "session.h"
#include "backup.h"
#include "doclist.h"
#include "autocomplete.h"
#include "acapi.h"
#include "encoding.h"
#include "statusbar.h"
#include "findreplace.h"
#include "findinfiles.h"
#include "macro.h"
#include "funclist.h"
#include "docmap.h"
#include "workspace.h"
#include "searchresults.h"
#include "charpanel.h"
#include "cliphistory.h"
#include "shortcutmap.h"
#include "instance_router.h"
#include "styleeditor.h"
#include "columneditor.h"
#include "run.h"
#include "plugin.h"
#include "pluginsadmin.h"
#include "udladmin.h"
#include "project.h"
#include "spell.h"
#include "changehistory.h"
#include "gitpanel.h"
#include "floating.h"
#include "panelstate.h"
#include "mdpreview.h"
#include "split.h"
#include "paths.h"
#include "panel_frame.h"
#include "theme.h"
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif

/* GH #7 — remember the window POSITION between sessions. GTK4 removed
 * gtk_window_move/get_position by design (Wayland compositors own
 * placement), so the compat shims stub them and only SIZE survived a
 * restart — every launch let the WM drop the window wherever it liked.
 * On X11 we can still do it with the same raw-Xlib route Move-to-Monitor
 * uses. Device pixels both ways (capture AND restore go through raw X),
 * so no scale conversion is needed. On Wayland this stays impossible for
 * any app; we record the sentinel so restore skips cleanly. */
#define NPP_POS_UNSET (-32768)
static int s_restore_x = NPP_POS_UNSET, s_restore_y = NPP_POS_UNSET;

static void npp_window_get_origin(GtkWindow *win, int *x, int *y)
{
    *x = NPP_POS_UNSET; *y = NPP_POS_UNSET;
#ifdef GDK_WINDOWING_X11
    GdkDisplay *d = gtk_widget_get_display(GTK_WIDGET(win));
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
    if (!surf || !GDK_IS_X11_DISPLAY(d)) return;
    Display *xd = gdk_x11_display_get_xdisplay(d);
    Window   xw = gdk_x11_surface_get_xid(surf);
    Window   root = DefaultRootWindow(xd), child;
    int rx = 0, ry = 0;
    if (XTranslateCoordinates(xd, xw, root, 0, 0, &rx, &ry, &child)) {
        *x = rx; *y = ry;
    }
#else
    (void)win;
#endif
}

/* One-shot on the window's first map: the X surface only exists now. */
static void on_window_first_map(GtkWidget *w, gpointer ud)
{
    (void)ud;
    if (s_restore_x == NPP_POS_UNSET) return;
#ifdef GDK_WINDOWING_X11
    GdkDisplay *d = gtk_widget_get_display(w);
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
    if (surf && GDK_IS_X11_DISPLAY(d)) {
        Display *xd = gdk_x11_display_get_xdisplay(d);
        XMoveWindow(xd, gdk_x11_surface_get_xid(surf),
                    s_restore_x, s_restore_y);
        XFlush(xd);
    }
#endif
    s_restore_x = s_restore_y = NPP_POS_UNSET;
    g_signal_handlers_disconnect_by_func(w, on_window_first_map, ud);
}

#ifdef GDK_WINDOWING_X11
#include <X11/Xlib.h>
#endif
#include "udl_editor.h"
#include "pastelinks.h"

static const char *kAppId = "org.nextpad.NextpadPP";

/* Globals — single-window app for G3. Multi-window comes in a later phase. */
static GtkApplication       *g_app    = NULL;
static GtkApplicationWindow *g_window = NULL;

/* ------------------------------------------------------------------ */
/* G3.14: CLI per-file flags                                           */
/* ------------------------------------------------------------------ */
/* Mirrors the macOS-port NppCommandLineParams subset that's practical on
 * Linux. Applied to the LAST file opened in the current invocation, matching
 * the macOS port's behaviour. */
typedef struct {
    int     line;        /* -l N / -nN (1-based), 0 = none */
    int     column;      /* -c N / -cN (1-based), 0 = none */
    int     position;    /* -p N / -pN (0-based byte), -1 = none */
    char   *lang;        /* -lang NAME / -lLANG, owned, NULL = none */
    char   *udl;         /* -udl NAME / -udl=NAME, owned, NULL = none */
    gboolean read_only;  /* -ro / -fullReadOnly* */
    gboolean monitor;    /* -monitor (tail -f) */
} CliPerFile;
static CliPerFile g_cli = { 0, 0, -1, NULL, NULL, FALSE, FALSE };

/* GAP-62 — session-wide flags (macOS NppCommandLineParams parity). */
static gboolean g_cli_multi_inst;      /* -multiInst   */
static gboolean g_cli_nosession;       /* -nosession   */
static gboolean g_cli_notabbar;        /* -notabbar    */
static gboolean g_cli_noplugin;        /* -noPlugin    */
static gboolean g_cli_folders_ws;      /* -openFoldersAsWorkspace */
static gboolean g_cli_open_session;    /* -openSession */
static char    *g_cli_title_add;       /* -titleAdd=STR */
/* GAP-109 */
static gboolean g_cli_recursive;       /* -r           */
static gboolean g_cli_quick_print;     /* -quickPrint  */
static gboolean g_cli_loading_time;    /* -loadingTime */
static gint64   g_cli_start_us;        /* process start, for -loadingTime */

const char *main_cli_title_add(void) { return g_cli_title_add; }

static const char kUsage[] =
    "Usage: nextpad++ [options] [file(s)]\n"
    "\n"
    "Session options (apply to the whole launch):\n"
    "  -multiInst                launch a separate instance\n"
    "  -nosession                don't restore or save the session\n"
    "  -notabbar                 hide the tab bar\n"
    "  -noPlugin                 start without loading plugins\n"
    "  -openSession              treat the file argument as a session file\n"
    "  -openFoldersAsWorkspace   open folder arguments in the Workspace panel\n"
    "  -settingsDir=DIR          use DIR for settings\n"
    "  -titleAdd=STR             append STR to the window title\n"
    "  -LXX                      UI localization override (e.g. -Lfr)\n"
    "  -r                        recurse into folder arguments\n"
    "  -quickPrint               print the file(s), then quit\n"
    "  -loadingTime              report startup time\n"
    "  --help, -help             show this help\n"
    "\n"
    "Per-file options (apply to the LAST file on the command line):\n"
    "  -nN | -l N                go to line N (1-based)\n"
    "  -cN | -c N                go to column N (1-based)\n"
    "  -pN | -p N                go to byte position N\n"
    "  -lLANG | -lang LANG       apply language LANG (e.g. -lcpp)\n"
    "  -udl=NAME | -udl NAME     apply User Defined Language NAME\n"
    "  -ro                       open read-only\n"
    "  -fullReadOnly             same as -ro\n"
    "  -fullReadOnlySavingForbidden  same as -ro\n"
    "  -monitor                  monitor the file (tail -f)\n"
    "\n"
    "Accepted for compatibility, but inert on this platform:\n"
    "  -xN -yN                   GTK4/Wayland cannot position windows\n"
    "  -alwaysOnTop              GTK4 removed keep-above; Wayland has no\n"
    "                            client-side equivalent\n"
    "\n"
    "A folder argument opens the files inside it (add -r to recurse);\n"
    "opening more than 20 files asks for confirmation first.\n"
    "Option flags only take effect on a fresh instance — when a window is\n"
    "already open, file arguments are handed to it and flags are ignored.\n";

/* macOS NppCommandLineParams extractValue strips a surrounding pair of
 * double quotes (shells usually remove them, but -titleAdd="a b" typed
 * inside another quoting layer arrives with them attached). */
static char *cli_unquote(const char *v)
{
    size_t n = v ? strlen(v) : 0;
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"')
        return g_strndup(v + 1, n - 2);
    return g_strdup(v ? v : "");
}

/* Strip our recognised flags from argv (in place). Returns new argc. */
static int parse_cli_flags(int argc, char **argv)
{
    int out = 1;
    g_cli.line = 0; g_cli.column = 0; g_cli.position = -1;
    g_free(g_cli.lang); g_cli.lang = NULL;
    g_free(g_cli.udl);  g_cli.udl  = NULL;
    g_cli.read_only = FALSE; g_cli.monitor = FALSE;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-l") == 0 && i + 1 < argc) {
            g_cli.line = atoi(argv[++i]);
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc) {
            g_cli.column = atoi(argv[++i]);
        } else if (strcmp(a, "-p") == 0 && i + 1 < argc) {
            g_cli.position = atoi(argv[++i]);
        } else if (strcmp(a, "-lang") == 0 && i + 1 < argc) {
            g_cli.lang = g_strdup(argv[++i]);
        } else if (strcmp(a, "-udl") == 0 && i + 1 < argc) {
            g_cli.udl = g_strdup(argv[++i]);
        } else if (g_ascii_strcasecmp(a, "-ro") == 0 ||
                   g_ascii_strcasecmp(a, "-fullReadOnly") == 0 ||
                   g_ascii_strcasecmp(a, "-fullReadOnlySavingForbidden") == 0) {
            g_cli.read_only = TRUE;
        } else if (g_ascii_strcasecmp(a, "-monitor") == 0) {
            g_cli.monitor = TRUE;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-help") == 0) {
            fputs(kUsage, stdout);
            exit(0);
        } else if (g_ascii_strcasecmp(a, "-multiInst") == 0) {
            g_cli_multi_inst = TRUE;
        } else if (g_ascii_strcasecmp(a, "-nosession") == 0) {
            g_cli_nosession = TRUE;
        } else if (g_ascii_strcasecmp(a, "-notabbar") == 0) {
            g_cli_notabbar = TRUE;
        } else if (g_ascii_strcasecmp(a, "-noPlugin") == 0) {
            g_cli_noplugin = TRUE;
        } else if (g_ascii_strcasecmp(a, "-openFoldersAsWorkspace") == 0) {
            g_cli_folders_ws = TRUE;
        } else if (g_ascii_strcasecmp(a, "-openSession") == 0) {
            g_cli_open_session = TRUE;
        } else if (g_str_has_prefix(a, "-settingsDir=")) {
            npp_paths_set_override(a + strlen("-settingsDir="));
        } else if (g_str_has_prefix(a, "-titleAdd=") ||
                   (g_str_has_prefix(a, "-titleAdd") && a[9])) {
            /* Both -titleAdd=STR and the glued -titleAddSTR (macOS). */
            const char *v = a + strlen("-titleAdd");
            if (*v == '=') v++;
            g_free(g_cli_title_add);
            g_cli_title_add = cli_unquote(v);
        } else if (g_str_has_prefix(a, "-udl=") ||
                   (g_str_has_prefix(a, "-udl") && a[4])) {
            const char *v = a + strlen("-udl");
            if (*v == '=') v++;
            g_free(g_cli.udl);
            g_cli.udl = cli_unquote(v);
        } else if (a[0] == '-' && a[1] == 'L' && g_ascii_isalpha(a[2])) {
            extern void i18n_set_cli_locale(const char *code);
            i18n_set_cli_locale(a + 2);
        } else if (a[0] == '-' && strchr("ncpxy", a[1]) &&
                   (g_ascii_isdigit(a[2]) ||
                    (a[2] == '-' && g_ascii_isdigit(a[3])))) {
            /* Glued numerics (Windows/macOS style): -n42 -c3 -p100 -x.. -y.. */
            int v = atoi(a + 2);
            switch (a[1]) {
                case 'n': g_cli.line = v;     break;
                case 'c': g_cli.column = v;   break;
                case 'p': g_cli.position = v; break;
                case 'x': case 'y':
                    g_message("cli: -%c is not supported by GTK4/Wayland "
                              "(windows cannot be positioned)", a[1]);
                    break;
            }
        } else if (a[0] == '-' && a[1] == 'l' && a[2] && a[2] != 'o' &&
                   !g_ascii_isdigit(a[2])) {
            /* Glued language: -lpython (excludes -loadingTime). */
            g_free(g_cli.lang);
            g_cli.lang = g_strdup(a + 2);
        } else if (strcmp(a, "-r") == 0) {
            g_cli_recursive = TRUE;
        } else if (g_ascii_strcasecmp(a, "-quickPrint") == 0) {
            g_cli_quick_print = TRUE;
        } else if (g_ascii_strcasecmp(a, "-loadingTime") == 0) {
            g_cli_loading_time = TRUE;
        } else if (g_ascii_strcasecmp(a, "-alwaysOnTop") == 0) {
            /* GTK4 removed gtk_window_set_keep_above and Wayland has no
             * client-side equivalent — the View menu item is inert for
             * the same reason. Accepted so scripts do not break. */
            g_message("cli: -alwaysOnTop is not supported by GTK4/Wayland");
        } else {
            argv[out++] = argv[i];
        }
    }
    argv[out] = NULL;
    return out;
}

/* Apply parsed flags to the current document (must be the last one opened). */
static void apply_cli_flags_to_current(void)
{
    NppDoc *doc = editor_current_doc();
    if (!doc) return;

    if (g_cli.lang) {
        /* Reapply lexer by language name. lexer_apply takes the NPP language
         * key (e.g. "cpp", "python"). */
        extern void lexer_apply(GtkWidget *sci, const char *lang_name);
        lexer_apply(doc->sci, g_cli.lang);
    }
    if (g_cli.udl) {
        /* UDL lookup happens inside lexer_apply when name matches a UDL. */
        extern void lexer_apply(GtkWidget *sci, const char *lang_name);
        lexer_apply(doc->sci, g_cli.udl);
    }
    if (g_cli.position >= 0) {
        editor_send(SCI_GOTOPOS, (uptr_t)g_cli.position, 0);
    } else if (g_cli.line > 0) {
        int line0 = g_cli.line - 1;
        sptr_t pos = editor_send(SCI_POSITIONFROMLINE, (uptr_t)line0, 0);
        if (g_cli.column > 0) pos += (g_cli.column - 1);
        editor_send(SCI_GOTOPOS, (uptr_t)pos, 0);
    }
    if (g_cli.read_only) {
        editor_send(SCI_SETREADONLY, 1, 0);
    }
    if (g_cli.monitor) {
        doc->monitoring = TRUE;
    }
}

/* ------------------------------------------------------------------ */
/* Window title                                                        */
/* ------------------------------------------------------------------ */

/* GAP-152 — the "Show full path in title" pref's live-apply hook. The
 * logic lives in editor.c update_window_title (it reads the pref); this
 * was an empty stub, so the checkbox did nothing until the next tab
 * switch (macOS applies immediately, MWC:11553). */
void main_refresh_title(void) { editor_update_window_title(); }

/* ------------------------------------------------------------------ */
/* main_* callbacks expected by editor.c                               */
/* ------------------------------------------------------------------ */

/* G7: apply per-view symbol margins (line numbers, fold, bookmarks). For G3
 * we apply the line-number margin in editor.c directly. No-op here. */
void main_apply_view_symbols(GtkWidget *sci) { (void)sci; }

/* G7: toggle bookmark on the given line in the given sci. Called from
 * editor.c when the user clicks margin 1 (the bookmark margin) — without
 * this body, margin clicks were silently dropped. */
void main_toggle_bookmark_at_line(GtkWidget *sci, int line) {
    if (!sci || line < 0) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t mk = scintilla_send_message(s, SCI_MARKERGET, line, 0);
    if (mk & (1 << SC_MARKNUM_BOOKMARK))
        scintilla_send_message(s, SCI_MARKERDELETE, line, SC_MARKNUM_BOOKMARK);
    else
        scintilla_send_message(s, SCI_MARKERADD,    line, SC_MARKNUM_BOOKMARK);
}

/* G3.5: add a path to the Recent Files list and rebuild that menu. */
static GMenu *g_recent_menu = NULL;        /* Submenu rebuilt on every add/clear. */

/* Q-fix: named macros section at the bottom of the Macro menu — refreshed
 * after every macro-save so newly-saved macros become playable. */
static GMenu *g_named_macros_menu = NULL;
void main_retranslate_menu(void);   /* defined later in this file */
static void rebuild_macro_menu(void) {
    if (!g_named_macros_menu) return;
    g_menu_remove_all(g_named_macros_menu);
    int n = macro_named_count();
    for (int i = 0; i < n; i++) {
        const char *name = macro_named_at(i);
        if (!name) continue;
        GMenuItem *mi = g_menu_item_new(name, NULL);
        g_menu_item_set_action_and_target(mi, "app.macro-play-named", "i", i);
        g_menu_append_item(g_named_macros_menu, mi);
        g_object_unref(mi);
    }
    /* The menubar shows an i18n DEEP COPY of the model — mutating the
     * live GMenu is invisible until a fresh copy is pushed (the
     * set_update_badge idiom). Without this, saved macros only appeared
     * after a restart (user report 2026-08-13). */
    main_retranslate_menu();
}
static void action_macro_play_named(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    int idx = p ? g_variant_get_int32(p) : -1;
    macro_play_named(idx);
}

static void rebuild_recent_menu(void)
{
    if (!g_recent_menu) return;
    g_menu_remove_all(g_recent_menu);

    GPtrArray *files = recent_files_get();
    if (files->len == 0) {
        GMenuItem *empty = g_menu_item_new("(empty)", NULL);
        g_menu_append_item(g_recent_menu, empty);
        g_object_unref(empty);
        return;
    }

    GMenu *paths = g_menu_new();
    for (guint i = 0; i < files->len; i++) {
        const char *full = (const char *)files->pdata[i];
        char *base = g_path_get_basename(full);
        /* Use full path as detailed action target so multiple files with the
         * same basename still route correctly. */
        GMenuItem *mi = g_menu_item_new(base, NULL);
        g_menu_item_set_action_and_target(mi, "app.open-recent", "s", full);
        g_menu_append_item(paths, mi);
        g_object_unref(mi);
        g_free(base);
    }
    g_menu_append_section(g_recent_menu, NULL, G_MENU_MODEL(paths));
    g_object_unref(paths);

    GMenu *clear = g_menu_new();
    g_menu_append(clear, "Clear Recent Files", "app.clear-recent");
    g_menu_append_section(g_recent_menu, NULL, G_MENU_MODEL(clear));
    g_object_unref(clear);
}

/* Forward declaration — see "Reopen Closed Tab" section below. */
static void closed_tabs_push(const char *path);

void main_recent_file_add(const char *path)
{
    recent_files_add(path);
    rebuild_recent_menu();
    /* G34: push to the reopen-closed-tab stack too. The next time a tab is
     * closed, this is the path we'd want to bring back. */
    closed_tabs_push(path);
}

/* G3.15: refresh the Document List side panel. */
void main_doclist_refresh(void) {
    doclist_refresh();
    NppDoc *doc = editor_current_doc();
    /* G33 — file open / tab switch / close triggers a doclist refresh in
     * editor.c. Use that as a convenient hook to fire notifications. */
    if (doc) plugin_notify_buffer_activated(doc);
    plugin_notify_doc_order_changed();
}

/* G3.10: sync the Encoding menu's radio with the current document. */
static GSimpleAction *g_enc_action = NULL;
void main_sync_encoding_menu(const char *enc) {
    if (!g_enc_action) return;
    g_simple_action_set_state(g_enc_action,
                              g_variant_new_string(enc ? enc : "UTF-8"));
    /* G41 — also push the encoding to the live status bar. */
    statusbar_set_encoding(enc ? enc : "UTF-8");
}

/* #4: sync the Language menu's radio check with the active document's
 * language (set on every tab switch / file open via on_switch_page). */
static GSimpleAction *g_lang_action = NULL;
/* GAP-112 — Language menu content, letter-grouped like macOS
 * MenuBuilder.mm. `current_key` marks the letter submenu that contains the
 * active language with a trailing check glyph — the GTK equivalent of macOS
 * _refreshLanguagesMenuParentHeaders (NSMenuItem.state on the letter
 * header): GMenu submenu rows cannot carry a checkmark, so the mark is part
 * of the label. Declared before kLangs is defined, hence the forwards. */
struct LangEntryFwd { const char *display, *key; };
static void populate_language_menu(GMenu *lang, const char *current_key);
static char main_lang_letter_for_key(const char *key);
void main_retranslate_menu(void);            /* defined later in this file */
static GMenu *g_language_menu;   /* shared: menubar + status-bar popup */
/* GAP-172 (macOS a5959dd #313) — the Encoding and EOL Conversion models
 * are retained the same way so the status-bar tokens can pop the LIVE
 * menus (checkmarks / enabling come from the shared actions). */
static GMenu *g_encoding_menu;
static GMenu *g_eol_menu;

void main_sync_language_menu(const char *key) {
    if (!g_lang_action) return;
    g_simple_action_set_state(g_lang_action,
                              g_variant_new_string(key ? key : ""));
    /* Letter-parent mark (GAP-112). Rebuild the shared Language menu model
     * only when the marked letter actually changes — the menubar and the
     * status-bar popup both reference g_language_menu, so mutating it in
     * place updates every consumer. macOS does this in menuWillOpen:; GMenu
     * has no per-open hook, so we refresh on language change instead. */
    if (g_language_menu) {
        /* The marked letter is remembered ON the menu object (stamped by
         * populate_language_menu): a menubar rebuild produces a fresh
         * menu, and stale function-state would then skip the refresh. */
        char want = main_lang_letter_for_key(key);
        char have = (char)GPOINTER_TO_INT(
            g_object_get_data(G_OBJECT(g_language_menu), "npp-marked-letter"));
        if (want != have) {
            g_menu_remove_all(g_language_menu);
            populate_language_menu(g_language_menu, key);
            /* The menubar does NOT display g_language_menu — it always
             * shows an i18n_translate_menu() deep copy (set at startup
             * and re-set by every main_rebuild_menubar). Mutating the
             * live model is invisible until a fresh copy is pushed, so
             * push one — the exact idiom set_update_badge uses. */
            main_retranslate_menu();
        }
    }
}

/* G4 — printing. The real GtkPrintOperation runner is defined further
 * down (it needs the page-setup + Scintilla helpers); declare it here so
 * the File ▸ Print actions above can reach it.
 * GAP-109: this used to be an empty stub, which meant File ▸ Print and
 * File ▸ Print Now silently did nothing — the working implementation was
 * registered only as the menu-less "print-real" action. */
static void run_print_operation(gboolean with_dialog);
void main_do_print(void) { run_print_operation(FALSE); }
/* Toolbar Print + File > Print show the system print dialog; Print Now
 * and -quickPrint go straight to the default printer (main_do_print). */
void main_do_print_dialog(void) { run_print_operation(TRUE); }

/* G29 — Markdown preview: pull current buffer text and push to renderer.
 * Called on toggle, on tab switch, and when a markdown buffer is modified. */
static GtkWidget *current_sci(void);
static void main_mdpreview_refresh(void) {
    if (!mdpreview_is_visible()) return;
    GtkWidget *sci = current_sci();
    if (!sci) { mdpreview_render("", 0); return; }
    int n = (int)scintilla_send_message(SCINTILLA(sci), SCI_GETLENGTH, 0, 0);
    if (n <= 0) { mdpreview_render("", 0); return; }
    char *buf = g_malloc((size_t)n + 1);
    /* SCI_GETTEXT(length+1, char*) — fills up to `length` bytes plus NUL. */
    scintilla_send_message(SCINTILLA(sci), SCI_GETTEXT,
                           (uptr_t)(n + 1), (sptr_t)buf);
    mdpreview_render(buf, (size_t)n);
    g_free(buf);
}

/* Public bridge — editor.c calls this from SCN_MODIFIED / tab-switch.
 * Cheap when the panel is hidden. */
void main_mdpreview_notify_changed(void) { main_mdpreview_refresh(); }

/* ------------------------------------------------------------------ */
/* Action handlers                                                     */
/* ------------------------------------------------------------------ */

static void action_new(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_new_doc();
}

static void action_open(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_open_dialog();
}

static void action_save(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_save();
}

static void action_save_as(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_save_as_dialog();
}

static void action_save_copy_as(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_save_copy_as();
}

static void action_save_all(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    /* P3 — confirm before Save All when the pref is set. */
    if (g_prefs.save_all_confirm) {
        GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL,
            "Save all modified documents?");
        int r = gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
        if (r != GTK_RESPONSE_OK) return;
    }
    editor_save_all();
}

static void action_rename(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_rename();
}

static void action_reload(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_reload_current();
}

static void action_close(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_close_page(-1);
}

static void action_close_others(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    editor_close_all_but_current();
}

/* Q-fix File → Close Multiple Documents (5 items, matches macOS).
 * Each batch threads a local dont-save-all flag so the unsaved-changes
 * prompt can offer "Don't Save All" (macOS #214). */
static void action_close_all(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    GtkWidget *nb = editor_get_notebook();
    gboolean dsa = FALSE;
    for (int i = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb)) - 1; i >= 0; i--)
        if (!editor_close_page_multi(i, &dsa)) return;
}
static void action_close_to_left(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    GtkWidget *nb = editor_get_notebook();
    int keep = gtk_notebook_get_current_page(GTK_NOTEBOOK(nb));
    gboolean dsa = FALSE;
    for (int i = keep - 1; i >= 0; i--)
        if (!editor_close_page_multi(i, &dsa)) return;
}
static void action_close_to_right(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    GtkWidget *nb = editor_get_notebook();
    int keep = gtk_notebook_get_current_page(GTK_NOTEBOOK(nb));
    gboolean dsa = FALSE;
    for (int i = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb)) - 1; i > keep; i--)
        if (!editor_close_page_multi(i, &dsa)) return;
}
static void action_close_unchanged(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    GtkWidget *nb = editor_get_notebook();
    for (int i = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb)) - 1; i >= 0; i--) {
        NppDoc *doc = editor_doc_at(i);
        if (doc && !doc->modified) editor_close_page(i);
    }
}

static void action_quit(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    /* Capture the current zoom so the editor reopens at the same level
     * (kPrefZoomLevel on macOS; ScintillaPrimaryView/@zoom on Linux). */
    {
        GtkWidget *sci = current_sci();
        if (sci) {
            g_prefs.zoom_level =
                (int)scintilla_send_message(SCINTILLA(sci), SCI_GETZOOM, 0, 0);
            prefs_save();
        }
    }
    /* Capture window frame so the next launch restores it. */
    if (g_window) {
        int ww = 0, wh = 0, wx = 0, wy = 0;
        gtk_window_get_size(GTK_WINDOW(g_window), &ww, &wh);
        npp_window_get_origin(GTK_WINDOW(g_window), &wx, &wy);  /* GH #7 */
        gboolean maxim = gtk_window_is_maximized(GTK_WINDOW(g_window));
        session_stash_geometry(ww, wh, wx, wy, maxim);
    }
    /* GH #19 — the session write happens ONCE, inside
     * editor_close_all_quit, AFTER the quit snapshots (the old
     * save-here-then-save-again ordering wrote a manifest that predated
     * the snapshots and swept freshly claimed files; GAP-132 gating
     * lives inside editor_close_all_quit / session_save). */
    /* GAP-82/83 — final width/float capture + freeze, so teardown
     * hide-signals can't clobber the saved panel state. */
    panelstate_freeze();
    if (g_app) editor_close_all_quit(G_APPLICATION(g_app));
}

static void action_open_recent(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)ud;
    const char *path = g_variant_get_string(p, NULL);
    if (path && *path) editor_open_path(path);
}

static void action_clear_recent(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    recent_files_clear();
    rebuild_recent_menu();
}

static void action_toggle_doclist(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    doclist_set_visible(!doclist_is_visible());
}
static void action_toggle_workspace(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; workspace_set_visible(!workspace_is_visible());
}
static void action_toggle_funclist(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; funclist_set_visible(!funclist_is_visible());
}
static void action_toggle_docmap(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; docmap_set_visible(!docmap_is_visible());
}
static void action_toggle_gitpanel(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; gitpanel_set_visible(!gitpanel_is_visible());
}

/* G29 — Markdown preview toggle. Pulls the current Scintilla buffer and
 * pushes it through the renderer. */
static void main_mdpreview_refresh(void);
static void action_toggle_mdpreview(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    gboolean show = !mdpreview_is_visible();
    mdpreview_set_visible(show);
    if (show) main_mdpreview_refresh();
}

/* G14 — Split view actions. */
static void action_split_toggle(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; split_toggle();
}
static void action_split_clone(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; split_clone_current();
}
static void action_split_focus_other(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; split_focus_other();
}
static void action_split_close(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; split_close_secondary_tab();
}

/* G5 / G7 / G9 actions ────────────────────────────────────────────────── */
/* Q-align: route Find / Replace / Find in Files through the unified
 * find_window.c 5-tab dialog matching macOS FindWindow.mm exactly. */
#include "find_window.h"
static void action_find(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                     FW_TAB_FIND, NULL);
}
static void action_replace(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                     FW_TAB_REPLACE, NULL);
}
static void action_find_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    /* GAP-163c — search with the live tab state, not the options from
     * the last button press. */
    find_window_sync_options();
    /* GAP-163h — F3 with nothing to search opens the Find window. */
    if (!findreplace_has_needle()) {
        find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                         FW_TAB_FIND, NULL);
        return;
    }
    findreplace_find_next();
}
static void action_find_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    find_window_sync_options();
    if (!findreplace_has_needle()) {
        find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                         FW_TAB_FIND, NULL);
        return;
    }
    findreplace_find_prev();
}
static void action_find_in_files(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                     FW_TAB_FIND_IN_FILES, NULL);
}
static void action_show_mark_dialog_q(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    find_window_show(g_window ? GTK_WINDOW(g_window) : NULL,
                     FW_TAB_MARK, NULL);
}
static void action_macro_start(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    if (d) macro_start_recording(d->sci);
}
static void action_macro_stop(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    if (d) macro_stop_recording(d->sci);
}
static void action_macro_play(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    if (d) macro_playback(d->sci);
}
static void action_macro_play_n(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    if (d) macro_run_multiple_dialog(d->sci, GTK_WINDOW(g_window));
}
static void action_macro_batch(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    macrobatch_show_dialog(GTK_WINDOW(g_window), NULL);
}
static void action_macro_save_as(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    /* Menu refresh happens via the macro changed-hook. */
    if (d) macro_save_as_dialog(d->sci, GTK_WINDOW(g_window));
}
static void action_run(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    NppDoc *d = editor_current_doc();
    run_dialog(GTK_WINDOW(g_window), d ? d->filepath : NULL);
}
static void action_preferences(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u; prefs_dialog_show(GTK_WIDGET(g_window));
}
/* Settings → Appearance radio entries. Parameter is "auto" / "light" /
 * "dark"; anything else falls through to auto. Persists via prefs and
 * re-applies live so the user sees the switch immediately. */
static void action_theme_mode(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    const char *key = p ? g_variant_get_string(p, NULL) : NULL;
    ThemeMode m = THEME_AUTO;
    if      (key && !strcmp(key, "dark"))  m = THEME_DARK;
    else if (key && !strcmp(key, "light")) m = THEME_LIGHT;
    theme_set_and_apply(m);
}
static void action_shortcut_map(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    shortcut_mapper_show(GTK_WIDGET(g_window));
}
static void on_styles_applied(void) {
    /* Reapply theme to all editors after the user accepts changes in the
     * Style Configurator. */
    editor_reapply_styles();
}
static void action_style_editor(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    styleeditor_show(GTK_WIDGET(g_window), on_styles_applied);
}
static void action_column_editor(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    columneditor_show(GTK_WIDGET(g_window));
}
static void action_udl_admin(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    udladmin_show(g_window ? GTK_WINDOW(g_window) : NULL);
}
/* GAP-20 — dispatch a loaded plugin's FuncItem from its menu entry.
 * Recorded into macros as the macOS/Windows-interoperable
 * "pluginMenuAction:" + cmdID type-2 form. */
/* GAP-88b — activate handler for the per-cmdID plugin check actions.
 * Runs the plugin command like action_plugin_cmd; deliberately does NOT
 * toggle the boolean state — the checkmark is owned by the plugin via
 * NPPM_SETMENUITEMCHECK (Windows/macOS semantics). */
static void action_plugin_check_cmd(GSimpleAction *a, GVariant *p,
                                    gpointer u) {
    (void)a; (void)p;
    int cmd_id = GPOINTER_TO_INT(u);
    if (cmd_id <= 0) return;
    if (macro_menu_wrap_begin()) {
        plugin_run_command_by_id(cmd_id);
        macro_menu_wrap_end(NULL, cmd_id);
    } else {
        plugin_run_command_by_id(cmd_id);
    }
}

/* NPPM_SETMENUITEMCHECK (plugin.c) — drive the item's checkmark. */
void main_plugin_menu_set_check(int cmd_id, gboolean on) {
    GApplication *app = g_application_get_default();
    if (!app || cmd_id <= 0) return;
    char act[40];
    g_snprintf(act, sizeof act, "plugin-check-%d", cmd_id);
    GAction *a = g_action_map_lookup_action(G_ACTION_MAP(app), act);
    if (a && G_IS_SIMPLE_ACTION(a))
        g_simple_action_set_state(G_SIMPLE_ACTION(a),
                                  g_variant_new_boolean(on));
}

static void action_plugin_cmd(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    int cmd_id = p ? g_variant_get_int32(p) : 0;
    if (cmd_id <= 0) return;
    if (macro_menu_wrap_begin()) {
        plugin_run_command_by_id(cmd_id);
        macro_menu_wrap_end(NULL, cmd_id);
    } else {
        plugin_run_command_by_id(cmd_id);
    }
}

static void action_plugins_admin(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    pluginsadmin_show(GTK_WINDOW(g_window));
}

/* Q6/Q9 — Open ~/.nextpad++/plugins/ in the file manager. */
static void action_open_plugins_folder(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    gchar *dir = npp_local_file("plugins", NULL);
    g_mkdir_with_parents(dir, 0700);
    gchar *uri = g_filename_to_uri(dir, NULL, NULL);
    if (uri)
        gtk_show_uri_on_window(GTK_WINDOW(g_window), uri, GDK_CURRENT_TIME, NULL);
    g_free(uri);
    g_free(dir);
}

/* G3.10: encoding choice. Action state is the currently-selected encoding's
 * display name; each menu item targets a string and the GTK radio-style
 * indicator lights up automatically when state == target. */
static void action_set_encoding_change(GSimpleAction *a, GVariant *new_state,
                                       gpointer ud) {
    (void)ud;
    g_simple_action_set_state(a, new_state);
    const char *enc = g_variant_get_string(new_state, NULL);
    NppDoc *doc = editor_current_doc();
    if (doc) {
        g_free(doc->encoding);
        doc->encoding = g_strdup(enc);
    }
}

/* Reload-with-<encoding> — re-reads the file from disk forcing the chosen
 * encoding instead of running auto-detection. Mirrors macOS
 * reloadWithEncoding: (EditorView.mm) so the same Encoding-menu options
 * are reachable on both platforms. Parametric: app.reload-as(s "UTF-8"). */
static void action_reload_as(GSimpleAction *a, GVariant *param, gpointer ud) {
    (void)a; (void)ud;
    if (!param) return;
    const char *enc = g_variant_get_string(param, NULL);
    if (enc && *enc) editor_reload_as(enc);
}

static void action_undo(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_undo();
}
static void action_redo(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_redo();
}
static void action_cut(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_cut();
}
static void action_copy(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud;
    /* GAP-143 — the accel fires app-wide; give the Search Results
     * panel first refusal when it owns the focus (macOS copy: hook). */
    if (searchresults_copy_if_focused()) return;
    editor_copy();
}
static void action_paste(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_paste();
}
static void action_select_all(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_select_all();
}
static void action_goto_line(GSimpleAction *a, GVariant *p, gpointer ud) {
    (void)a; (void)p; (void)ud; editor_goto_line_dialog();
}

/* ──────────────────────────────────────────────────────────────────────
 * G11 helper: current Scintilla widget
 * ────────────────────────────────────────────────────────────────────── */
static GtkWidget *current_sci(void) {
    NppDoc *d = editor_current_doc();
    return d ? d->sci : NULL;
}
static sptr_t sci_send(unsigned int msg, uptr_t wp, sptr_t lp) {
    GtkWidget *s = current_sci();
    return s ? scintilla_send_message(SCINTILLA(s), msg, wp, lp) : 0;
}

/* G11.3 View → Show Symbol */
/* GAP-40 — session-wide + persistent (macOS 8b3f282). */
static void action_show_ws(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_show_whitespace(!g_prefs.show_whitespace);
}
static void action_show_eol(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_show_eol(!g_prefs.show_eol);
}
static void action_show_all_chars(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_show_all_chars(!g_prefs.show_whitespace);
}
/* GAP-165 — persisted, session-wide (were live per-view flips). */
static void action_show_indent_guide(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_show_indent_guides(!g_prefs.show_indent_guides);
}
static void action_show_line_numbers(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_show_line_numbers(!g_prefs.show_line_numbers);
}
static void action_show_wrap_symbol(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    int cur = (int)sci_send(SCI_GETWRAPVISUALFLAGS, 0, 0);
    sci_send(SCI_SETWRAPVISUALFLAGS, cur ? SC_WRAPVISUALFLAG_NONE
                                          : SC_WRAPVISUALFLAG_END, 0);
}

/* G11.3 View → Zoom.
 * GAP-115 — macOS routing (zoomIn:/zoomOut:/resetZoom:): a focused
 * zoomable PANEL takes priority; otherwise the editor zooms. The zoom
 * accelerators are application-global (they fire from any window,
 * including floating panels — hence active-window focus, not g_window),
 * so the routing lives here rather than in per-widget key controllers. */
static gboolean zoom_focused_panel(int step) {
    GtkApplication *app =
        GTK_APPLICATION(g_application_get_default());
    GtkWindow *win = app ? gtk_application_get_active_window(app) : NULL;
    GtkWidget *focus = win ? gtk_window_get_focus(win) : NULL;
    return focus && panel_frame_zoom_from_focus(focus, step);
}
static void action_zoom_in(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!zoom_focused_panel(+1)) sci_send(SCI_ZOOMIN, 0, 0);
}
static void action_zoom_out(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!zoom_focused_panel(-1)) sci_send(SCI_ZOOMOUT, 0, 0);
}
static void action_zoom_reset(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!zoom_focused_panel(0)) sci_send(SCI_SETZOOM, 0, 0);
}

/* G11.5 View → Fold All / Unfold All */
static void action_fold_all(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_FOLDALL, SC_FOLDACTION_CONTRACT, 0);
}
static void action_unfold_all(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_FOLDALL, SC_FOLDACTION_EXPAND, 0);
}
static void action_toggle_fold(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_FOLDALL, SC_FOLDACTION_TOGGLE, 0);
}

/* Q-fix View → Fold Level / Unfold Level (16 items, matches macOS).
 * Walks visible lines, finds header lines at the requested fold level,
 * and contracts or expands them — each header ALONE (SCI_FOLDLINE, the
 * Windows SCI_TOGGLEFOLD semantic), so descendants keep their state.
 *
 * GAP-197 (macOS b3c6e03, issue #343, Windows foldIndentationBasedLevel):
 * indentation-folded lexers derive the raw fold-level NUMBER from the
 * indent amount, so it is gappy — an 8-space body under a column-0
 * header is numerically level 2 with no level-1 header in between, and
 * raw-number matching folds the wrong set. For those lexers the level
 * is the RELATIVE nesting depth, counted with a stack of strictly-
 * increasing raw levels; after acting on a header its whole subtree is
 * skipped via SCI_GETLASTCHILD (Windows parity, and keeps the walk
 * linear). UDL buffers report lexer "user" → raw branch, like Windows. */
static gboolean fold_lexer_is_indent_based(void) {
    char name[64] = { 0 };
    sci_send(SCI_GETLEXERLANGUAGE, 0, (sptr_t)name);
    static const char *const k[] = {
        "python", "coffeescript", "haskell", "nimrod", "vb", "yaml",
    };
    for (size_t i = 0; i < G_N_ELEMENTS(k); i++)
        if (strcmp(name, k[i]) == 0) return TRUE;
    return FALSE;
}

static void fold_apply_header(int line, gboolean fold) {
    int expanded = (int)sci_send(SCI_GETFOLDEXPANDED, (uptr_t)line, 0);
    if (fold && expanded)
        sci_send(SCI_FOLDLINE, (uptr_t)line, SC_FOLDACTION_CONTRACT);
    else if (!fold && !expanded)
        sci_send(SCI_FOLDLINE, (uptr_t)line, SC_FOLDACTION_EXPAND);
}

static void fold_at_level(int level_1based, gboolean fold) {
    int n = (int)sci_send(SCI_GETLINECOUNT, 0, 0);
    if (fold_lexer_is_indent_based()) {
        /* target = 1-based nesting depth (menu "Fold Level 1" → 1). */
        enum { MAX_DEPTH = 64 };   /* Windows caps at 8; roomier here */
        int stack[MAX_DEPTH];
        int depth = 0;
        for (int line = 0; line < n; line++) {
            int lvl = (int)sci_send(SCI_GETFOLDLEVEL, (uptr_t)line, 0);
            if (!(lvl & SC_FOLDLEVELHEADERFLAG)) continue;
            int num = lvl & SC_FOLDLEVELNUMBERMASK;
            while (depth != 0 && num <= stack[depth - 1]) depth--;
            if (depth < MAX_DEPTH) stack[depth] = num;
            depth++;
            if (depth == level_1based) {
                fold_apply_header(line, fold);
                line = (int)sci_send(SCI_GETLASTCHILD, (uptr_t)line,
                                     (sptr_t)-1);
            }
        }
        return;
    }
    int target = SC_FOLDLEVELBASE + (level_1based - 1);
    for (int line = 0; line < n; line++) {
        int lvl = (int)sci_send(SCI_GETFOLDLEVEL, (uptr_t)line, 0);
        if (!(lvl & SC_FOLDLEVELHEADERFLAG)) continue;
        if ((lvl & SC_FOLDLEVELNUMBERMASK) != target) continue;
        fold_apply_header(line, fold);
    }
}
#define DEFINE_FOLD_LEVEL(N) \
    static void action_fold_level_##N(GSimpleAction *a, GVariant *p, gpointer u) { \
        (void)a;(void)p;(void)u; fold_at_level(N, TRUE); \
    } \
    static void action_unfold_level_##N(GSimpleAction *a, GVariant *p, gpointer u) { \
        (void)a;(void)p;(void)u; fold_at_level(N, FALSE); \
    }
DEFINE_FOLD_LEVEL(1) DEFINE_FOLD_LEVEL(2) DEFINE_FOLD_LEVEL(3) DEFINE_FOLD_LEVEL(4)
DEFINE_FOLD_LEVEL(5) DEFINE_FOLD_LEVEL(6) DEFINE_FOLD_LEVEL(7) DEFINE_FOLD_LEVEL(8)
#undef DEFINE_FOLD_LEVEL

/* Q-fix Search → Change History (3 items). changehistory.c is grafted and
 * already attaches markers; these helpers walk to the next/prev marker. */
/* npplnx-8pu.5 — these walked markers 0/1 via MARKERNEXT: wrong twice
 * over. Native change history lives on the synthesized 21-24 marks,
 * which MARKERNEXT never reports (MARKERGET/MARKERPREVIOUS do), and
 * 0/1 belong to plugins (ComparePlus) — "Clear All Changes" was
 * deleting their markers. changehistory.c has carried the correct
 * macOS-parity walkers since the graft; route to them. */
static void action_change_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (doc) changehistory_next(doc->sci);
}
static void action_change_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (doc) changehistory_prev(doc->sci);
}
static void action_change_clear(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* macOS EditorView.mm clearAllChanges: disable + re-enable, nothing
     * else — changehistory_clear() is that recipe verbatim. */
    NppDoc *doc = editor_current_doc();
    if (doc) changehistory_clear(doc->sci);
}

/* Q-fix Edit → Multi-Select All / Multi-Select Next (8 items).
 * SCI_TARGETWHOLEDOCUMENT + SCI_MULTIPLESELECTADDEACH does the All variants;
 * SCI_MULTIPLESELECTADDNEXT does the Next variants. Case + whole-word are
 * controlled via SCI_SETSEARCHFLAGS before the call. */
static void multi_select(gboolean all, int flags) {
    /* Need a current selection to seed. If none, take the word at caret. */
    sptr_t s = sci_send(SCI_GETSELECTIONSTART, 0, 0);
    sptr_t e = sci_send(SCI_GETSELECTIONEND,   0, 0);
    if (s == e) {
        sptr_t pos = sci_send(SCI_GETCURRENTPOS, 0, 0);
        sptr_t ws  = sci_send(SCI_WORDSTARTPOSITION, (uptr_t)pos, TRUE);
        sptr_t we  = sci_send(SCI_WORDENDPOSITION,   (uptr_t)pos, TRUE);
        if (ws == we) return;
        sci_send(SCI_SETSEL, (uptr_t)ws, we);
    }
    sci_send(SCI_SETSEARCHFLAGS, (uptr_t)flags, 0);
    if (all) {
        sci_send(SCI_TARGETWHOLEDOCUMENT, 0, 0);
        sci_send(SCI_MULTIPLESELECTADDEACH, 0, 0);
    } else {
        sci_send(SCI_MULTIPLESELECTADDNEXT, 0, 0);
    }
}
static void action_msa_ignore(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(TRUE, 0);
}
static void action_msa_case(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(TRUE, SCFIND_MATCHCASE);
}
static void action_msa_word(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(TRUE, SCFIND_WHOLEWORD);
}
static void action_msa_case_word(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(TRUE, SCFIND_MATCHCASE|SCFIND_WHOLEWORD);
}
static void action_msn_ignore(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(FALSE, 0);
}
static void action_msn_case(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(FALSE, SCFIND_MATCHCASE);
}
static void action_msn_word(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(FALSE, SCFIND_WHOLEWORD);
}
static void action_msn_case_word(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; multi_select(FALSE, SCFIND_MATCHCASE|SCFIND_WHOLEWORD);
}
static void action_ms_undo(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_DROPSELECTIONN,
        (uptr_t)(sci_send(SCI_GETSELECTIONS, 0, 0) - 1), 0);
}
static void action_ms_skip(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* Drop current main selection then add next match. */
    sci_send(SCI_DROPSELECTIONN,
        (uptr_t)sci_send(SCI_GETMAINSELECTION, 0, 0), 0);
    sci_send(SCI_MULTIPLESELECTADDNEXT, 0, 0);
}

/* G11.6 View → Word Wrap / Always on Top / Full Screen */
static void action_word_wrap(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_word_wrap(!g_prefs.word_wrap);   /* GAP-165 — persisted */
}
static void action_always_on_top(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_window) return;
    GtkWindow *w = GTK_WINDOW(g_window);
    gboolean above = !GPOINTER_TO_INT(
        g_object_get_data(G_OBJECT(g_window), "npp-ontop"));
    g_object_set_data(G_OBJECT(g_window), "npp-ontop",
                      GINT_TO_POINTER(above));
    gtk_window_set_keep_above(w, above);
}
static void action_fullscreen(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_window) return;
    if (gtk_window_is_fullscreen(GTK_WINDOW(g_window)))
        gtk_window_unfullscreen(GTK_WINDOW(g_window));
    else
        gtk_window_fullscreen(GTK_WINDOW(g_window));
}

/* G11.4 View → Tab navigation */
static void action_tab_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *n = editor_get_notebook();
    if (!n) return;
    int cur = gtk_notebook_get_current_page(GTK_NOTEBOOK(n));
    int last = gtk_notebook_get_n_pages(GTK_NOTEBOOK(n)) - 1;
    gtk_notebook_set_current_page(GTK_NOTEBOOK(n), cur < last ? cur + 1 : 0);
}
static void action_tab_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *n = editor_get_notebook();
    if (!n) return;
    int cur = gtk_notebook_get_current_page(GTK_NOTEBOOK(n));
    int last = gtk_notebook_get_n_pages(GTK_NOTEBOOK(n)) - 1;
    gtk_notebook_set_current_page(GTK_NOTEBOOK(n), cur > 0 ? cur - 1 : last);
}
static void action_tab_first(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *n = editor_get_notebook();
    if (n) gtk_notebook_set_current_page(GTK_NOTEBOOK(n), 0);
}
static void action_tab_last(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *n = editor_get_notebook();
    if (n) gtk_notebook_set_current_page(GTK_NOTEBOOK(n),
            gtk_notebook_get_n_pages(GTK_NOTEBOOK(n)) - 1);
}
/* GAP-34 — View ▸ Tab ▸ Move (was action_menu_stub). Split-aware. */
static void action_tab_move_start(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_current_tab(-2); }
static void action_tab_move_backward(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_current_tab(-1); }
static void action_tab_move_forward(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_current_tab(+1); }
static void action_tab_move_end(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_current_tab(+2); }

static void action_tab_goto(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    int idx = g_variant_get_int32(p);  /* 1-based */
    GtkWidget *n = editor_get_notebook();
    if (n && idx >= 1) gtk_notebook_set_current_page(GTK_NOTEBOOK(n), idx - 1);
}

/* G11.7 File menu fillers */
static void action_open_workspace(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Open Folder as Workspace", GTK_WINDOW(g_window),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Open",   GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (path) {
            /* P10 — append (multi-root) and persist. */
            workspace_add_folder(path);
            workspace_set_visible(TRUE);
            gchar **roots = workspace_get_roots();
            int n = 0; while (roots && roots[n]) n++;
            prefs_workspace_roots_set((const char *const *)roots, n);
            g_strfreev(roots);
            prefs_save();
            g_free(path);
        }
    }
    gtk_widget_destroy(dlg);
}
static void action_open_containing_folder(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc();
    if (!d || !d->filepath) return;
    gchar *dir = g_path_get_dirname(d->filepath);
    gchar *uri = g_filename_to_uri(dir, NULL, NULL);
    if (uri) { gtk_show_uri_on_window(GTK_WINDOW(g_window), uri, GDK_CURRENT_TIME, NULL); g_free(uri); }
    g_free(dir);
}
static void action_open_in_default_viewer(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc();
    if (!d || !d->filepath) return;
    gchar *uri = g_filename_to_uri(d->filepath, NULL, NULL);
    if (uri) { gtk_show_uri_on_window(GTK_WINDOW(g_window), uri, GDK_CURRENT_TIME, NULL); g_free(uri); }
}
static void action_save_session(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; session_save();
}
static void action_load_session(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; session_restore();
}
static void action_print(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; run_print_operation(TRUE);
}

/* G11.8 Help menu */
static void action_help_home(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gtk_show_uri_on_window(GTK_WINDOW(g_window),
        "https://nextpad.org/", GDK_CURRENT_TIME, NULL);
}
static void action_help_project(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gtk_show_uri_on_window(GTK_WINDOW(g_window),
        "https://github.com/nextpad-plus-plus/nextpad-plus-plus-linux",
        GDK_CURRENT_TIME, NULL);
}
static void action_help_manual(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gtk_show_uri_on_window(GTK_WINDOW(g_window),
        "https://npp-user-manual.org/", GDK_CURRENT_TIME, NULL);
}
/* ──────────────────────────────────────────────────────────────────────
 * Help → Command Line Arguments
 * ────────────────────────────────────────────────────────────────────── */

static void action_help_cli_args(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* GAP-109 — this dialog used to list 7 of the ~24 flags the parser
     * actually accepts; everything else was undiscoverable. It is now
     * generated from the same contract as the terminal --help, and each
     * inert flag says so rather than being quietly omitted. Scrollable
     * because the list no longer fits a message dialog. */
    const char *body =
        "Usage: nextpad++ [options] [file(s)]\n"
        "\n"
        "── Session options (apply to the whole launch) ──\n"
        "  -multiInst                Launch a separate Nextpad++ instance\n"
        "  -nosession                Start without restoring or saving the session\n"
        "  -notabbar                 Hide the tab bar\n"
        "  -noPlugin                 Start without loading any plugin\n"
        "  -openSession              Treat the file argument as a session file\n"
        "  -openFoldersAsWorkspace   Open folder arguments in the Workspace panel\n"
        "  -settingsDir=DIR          Use DIR for settings instead of the default\n"
        "  -titleAdd=STR             Append STR to the window title\n"
        "  -LXX                      Apply UI localization XX (e.g. -Lfr)\n"
        "  -r                        Recurse into folder arguments\n"
        "  -quickPrint               Print the file(s), then quit\n"
        "  -loadingTime              Report how long startup took\n"
        "  --help, -help             Print this list to the terminal\n"
        "\n"
        "── Per-file options (apply to the LAST file listed) ──\n"
        "  -nN   | -l N              Go to line N (1-based)\n"
        "  -cN   | -c N              Go to column N (1-based)\n"
        "  -pN   | -p N              Go to byte position N\n"
        "  -lLANG | -lang LANG       Apply language LANG (e.g. -lcpp)\n"
        "  -udl=NAME | -udl NAME     Apply User Defined Language NAME\n"
        "  -ro                       Open read-only\n"
        "  -fullReadOnly             Same as -ro\n"
        "  -fullReadOnlySavingForbidden   Same as -ro\n"
        "  -monitor                  Monitor the file (tail -f)\n"
        "\n"
        "── Accepted, but inert on this platform ──\n"
        "  -xN, -yN                  GTK4/Wayland cannot position windows\n"
        "  -alwaysOnTop              GTK4 removed keep-above and Wayland has\n"
        "                            no client-side equivalent\n"
        "\n"
        "── Notes ──\n"
        "A folder argument opens the files directly inside it; add -r to\n"
        "recurse into subfolders. Hidden files are skipped. Opening more\n"
        "than 20 files asks for confirmation first.\n"
        "\n"
        "Option flags apply only to a fresh instance. When a Nextpad++\n"
        "window is already open, file arguments are handed to it and the\n"
        "flags are ignored — use -multiInst to force a new instance.\n"
        "\n"
        "── Examples ──\n"
        "  nextpad++ -n50 -ro /var/log/syslog\n"
        "  nextpad++ -lang python script.py\n"
        "  nextpad++ -r ~/project\n"
        "\n"
        "The 'nextpad++' command comes from Help > Install Command Line\n"
        "Tools… (which also installs 'npp', the terminal editor). After\n"
        "installing the package, 'Nextpad++' and 'nextpad-plus-plus' are\n"
        "on PATH as well.";

    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        i18n_translate("Command Line Arguments"),
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        i18n_translate("_Copy to Clipboard"), 1,
        i18n_translate("_Close"), GTK_RESPONSE_CLOSE, NULL);
    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 10);
    GtkWidget *tv = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    gtk_text_buffer_set_text(
        gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), body, -1);
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sw), 620);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 460);
    gtk_container_add(GTK_CONTAINER(sw), tv);
    gtk_container_add(GTK_CONTAINER(ca), sw);
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == 1)
        npp_clipboard_set_text(body);
    gtk_widget_destroy(dlg);
}


/* ──────────────────────────────────────────────────────────────────────
 * View → Summary — word/line/char counts for the current doc
 * ────────────────────────────────────────────────────────────────────── */

static void action_view_summary(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci();
    if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t bytes = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    sptr_t lines = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);

    /* Word count: scan whole doc for word boundaries. */
    sptr_t words = 0;
    gboolean in_word = FALSE;
    for (sptr_t i = 0; i < bytes; i++) {
        char c = (char)scintilla_send_message(s, SCI_GETCHARAT, i, 0);
        gboolean is_ws = (c == ' ' || c == '\t' || c == '\n' || c == '\r');
        if (!is_ws && !in_word) { words++; in_word = TRUE; }
        else if (is_ws) in_word = FALSE;
    }

    /* Selection length, if any. */
    sptr_t sel_start = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t sel_end   = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    sptr_t sel_len = sel_end > sel_start ? sel_end - sel_start : 0;

    NppDoc *doc = editor_current_doc();
    char body[1024];
    g_snprintf(body, sizeof(body),
        "Document: %s\n\n"
        "  Lines:        %lld\n"
        "  Characters:   %lld\n"
        "  Words:        %lld\n"
        "  Selection:    %lld characters\n"
        "  Encoding:     %s\n",
        doc && doc->filepath ? doc->filepath
                              : (doc ? "an unsaved document" : "(no document)"),
        (long long)lines, (long long)bytes, (long long)words, (long long)sel_len,
        doc && doc->encoding ? doc->encoding : "UTF-8");

    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "Summary");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", body);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

/* ──────────────────────────────────────────────────────────────────────
 * Reopen Closed Tab (Ctrl+Shift+T)
 *
 * Tracks the last N closed-file paths on a small stack. Pop reopens.
 * ────────────────────────────────────────────────────────────────────── */

#define CLOSED_TAB_STACK 20
static char *s_closed_paths[CLOSED_TAB_STACK];
static int   s_closed_top = 0;

/* Called from main_doclist_refresh hook (every refresh checks for closed
 * tabs and pushes their paths). Lower-cost alternative: integrate with
 * editor_close_page. For now this is opportunistic. */
static void closed_tabs_push(const char *path) {
    if (!path || !*path) return;
    /* Dedupe most-recent-first. */
    if (s_closed_top > 0 && s_closed_paths[s_closed_top - 1] &&
        strcmp(s_closed_paths[s_closed_top - 1], path) == 0) return;
    if (s_closed_top >= CLOSED_TAB_STACK) {
        g_free(s_closed_paths[0]);
        memmove(&s_closed_paths[0], &s_closed_paths[1],
                sizeof(char *) * (CLOSED_TAB_STACK - 1));
        s_closed_top = CLOSED_TAB_STACK - 1;
    }
    s_closed_paths[s_closed_top++] = g_strdup(path);
}

static void action_reopen_closed(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (s_closed_top <= 0) return;
    char *path = s_closed_paths[--s_closed_top];
    s_closed_paths[s_closed_top] = NULL;
    if (path) {
        editor_open_path(path);
        g_free(path);
    }
}

/* GAP-112 — About. Laid out like the macOS panel: logo top-left with
 * every line left-aligned beside and beneath it. GtkAboutDialog centres
 * its content and cannot do that, so this is a plain dialog. */
static GtkWidget *about_line(const char *markup, gboolean wrap)
{
    GtkWidget *l = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(l), markup);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    if (wrap) {
        gtk_label_set_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(l), 62);
    }
    gtk_label_set_selectable(GTK_LABEL(l), TRUE);
    return l;
}

static void action_help_about(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;

#if defined(__aarch64__)
    const char *arch = "ARM 64-bit";
#elif defined(__x86_64__)
    const char *arch = "x86 64-bit";
#else
    const char *arch = "unknown architecture";
#endif

    /* GAP-193 (macOS 6fa0969) — donate companion to the update-card link
     * (the About dialog has room for the full ask — macOS
     * docs/DONATION-APPROACH-2026-08.md). Added FIRST so it sits left of
     * OK, mirroring the macOS alert's button order. */
    enum { RESPONSE_DONATE = 100 };
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        i18n_translate("About Nextpad++"),
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        i18n_translate("Donate to Support Development"), RESPONSE_DONATE,
        i18n_translate("_OK"), GTK_RESPONSE_CLOSE, NULL);
    {   /* A text "♥" would lose its color to the button's own label
         * styling on macOS; in GTK Pango markup survives the theme (the
         * GAP-91 markup-for-menu-icons trick), so the red heart rides in
         * the label itself. */
        GtkWidget *db = gtk_dialog_get_widget_for_response(GTK_DIALOG(dlg),
                                                           RESPONSE_DONATE);
        GtkWidget *dl = db ? gtk_bin_get_child(GTK_BIN(db)) : NULL;
        if (dl && GTK_IS_LABEL(dl)) {
            gchar *esc = g_markup_escape_text(
                i18n_translate("Donate to Support Development"), -1);
            gchar *mk  = g_strdup_printf(
                "<span foreground=\"#e01b24\">\xE2\x99\xA5</span> %s", esc);
            gtk_label_set_markup(GTK_LABEL(dl), mk);
            g_free(mk); g_free(esc);
        }
        /* Nudge both action buttons off the dialog's bottom-right corner
         * (user request 2026-09-29): margin_bottom raises, margin_end
         * shifts left. Donate up 10 / left 20, OK up 10 / left 10. */
        if (db) {
            gtk_widget_set_margin_bottom(db, 10);
            gtk_widget_set_margin_end(db, 7);
        }
        GtkWidget *okb = gtk_dialog_get_widget_for_response(
            GTK_DIALOG(dlg), GTK_RESPONSE_CLOSE);
        if (okb) {
            gtk_widget_set_margin_bottom(okb, 10);
            gtk_widget_set_margin_end(okb, 10);
        }
    }
    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 18);

    /* [logo] [text column] — the macOS arrangement. */
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    npp_box_pack(GTK_BOX(ca), row, TRUE, 0);

    const char *logo_path = RESOURCES_DIR "/icons/standard/about/logo100px.png";
    if (g_file_test(logo_path, G_FILE_TEST_EXISTS)) {
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_size(logo_path, 72, 72, NULL);
        if (pb) {
            GtkWidget *img = gtk_image_new_from_pixbuf(pb);
            g_object_unref(pb);
            gtk_widget_set_size_request(img, 72, 72);
            gtk_widget_set_valign(img, GTK_ALIGN_START);
            npp_box_pack(GTK_BOX(row), img, FALSE, 0);
        }
    }

    GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_hexpand(col, TRUE);
    npp_box_pack(GTK_BOX(row), col, TRUE, 0);

    char *head = g_markup_printf_escaped(
        "<b><big>%s Linux v%s</big></b>     (%s)", APP_NAME, APP_VERSION, arch);
    npp_box_pack(GTK_BOX(col), about_line(head, FALSE), FALSE, 0);
    g_free(head);

    char *build = g_markup_printf_escaped("Build time: %s - %s", __DATE__, __TIME__);
    npp_box_pack(GTK_BOX(col), about_line(build, FALSE), FALSE, 0);
    g_free(build);

    npp_box_pack(GTK_BOX(col),
        about_line("Home: <a href=\"https://nextpad.org\">https://nextpad.org</a>",
                   FALSE), FALSE, 0);

    npp_box_pack(GTK_BOX(col), about_line(
        "A native Linux port of Notepad++ — multi-tab editing with "
        "Scintilla and Lexilla.", TRUE), FALSE, 0);

    /* The two facts specific to this port. */
    char *tech = g_markup_printf_escaped(
        "Built on GTK %d.%d.%d, written in C11 — a full "
        "GTK4 application.\n\n"
        "Full Scintilla GTK4 support was added to Nextpad++ to make the "
        "application fully GTK4 (Scintilla %s, Lexilla %s).",
        gtk_get_major_version(), gtk_get_minor_version(), gtk_get_micro_version(),
        NPP_SCI_VERSION, NPP_LEX_VERSION);
    npp_box_pack(GTK_BOX(col), about_line(tech, TRUE), FALSE, 0);
    g_free(tech);

    npp_box_pack(GTK_BOX(col), about_line("<b>GNU General Public Licence</b>",
                                          FALSE), FALSE, 0);
    npp_box_pack(GTK_BOX(col), about_line(
        "This program is free software; you can redistribute it and/or "
        "modify it under the terms of the GNU General Public License as "
        "published by the Free Software Foundation; either version 3 of "
        "the License, or at your option any later version.\n\n"
        "This program is distributed in the hope that it will be useful, "
        "but WITHOUT ANY WARRANTY; without even the implied warranty of "
        "MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the "
        "GNU General Public License for more details.\n\n"
        "You should have received a copy of the GNU General Public License "
        "along with this program. If not, see "
        "&lt;https://www.gnu.org/licenses/&gt;.", TRUE), FALSE, 0);

    npp_box_pack(GTK_BOX(col), about_line("© 2026 Andrew Letov", FALSE), FALSE, 0);

    gtk_widget_show_all(dlg);
    gint resp = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    if (resp == RESPONSE_DONATE)
        gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
                               "https://nextpad.org/donate/",
                               GDK_CURRENT_TIME, NULL);
}



/* ──────────────────────────────────────────────────────────────────────
 * G11.2 Language menu
 *
 * Hardcoded list (mirrors macOS MenuBuilder.mm enumeration of
 * NppLangsManager.allLanguages). Display label + Lexilla lexer key.
 * Grouped alphabetically. "None" wraps lexer_apply(sci, NULL).
 * ────────────────────────────────────────────────────────────────────── */

typedef struct { const char *display; const char *key; } LangEntry;
/* GAP-158 — the Indentation pane's per-language dropdown re-uses this
 * table; prefs.c walks it via main_lang_entry(). */
const char *main_lang_entry(int i, const char **key);
static const LangEntry kLangs[] = {
    /* A */
    { "Ada",          "ada"        },
    { "ActionScript", "actionscript"},
    { "ASN.1",        "asn1"       },
    { "ASP",          "asp"        },
    { "Assembly",     "asm"        },
    { "AutoIt",       "autoit"     },
    { "AviSynth",     "avs"        },
    /* B */
    { "BaanC",        "baanc"      },
    { "Bash",         "bash"       },
    { "Batch",        "batch"      },
    { "Blitzbasic",   "blitzbasic" },
    /* C */
    { "C",            "c"          },
    { "C#",           "cs"         },
    { "C++",          "cpp"        },
    { "Caml",         "caml"       },
    { "CMake",        "cmake"      },
    { "COBOL",        "cobol"      },
    { "CoffeeScript", "coffeescript"},
    { "CSound",       "csound"     },
    { "CSS",          "css"        },
    /* D */
    { "D",            "d"          },
    { "Dart",         "dart"       },
    { "Diff",         "diff"       },
    /* E */
    { "Elixir",       "elixir"     },
    { "Erlang",       "erlang"     },
    { "ErrorList",    "errorlist"  },
    { "ESCRIPT",      "escript"    },
    /* F */
    { "Forth",        "forth"      },
    { "Fortran",      "fortran"    },
    { "Fortran (fixed form)", "fortran77" },
    { "FreeBASIC",    "freebasic"  },
    /* G */
    { "GDScript",     "gdscript"   },
    { "Go",           "go"         },
    { "Groovy",       "groovy"     },
    { "Gui4Cli",      "gui4cli"    },
    /* H */
    { "Haskell",      "haskell"    },
    { "Hollywood",    "hollywood"  },
    { "HTML",         "html"       },
    /* I */
    { "INI",          "ini"        },
    { "Inno Setup",   "inno"       },
    { "Intel HEX",    "ihex"       },
    /* J */
    { "Java",         "java"       },
    { "JavaScript",   "javascript.js" },
    { "Julia",        "julia"      },
    { "JSON",         "json"       },
    { "JSON5",        "json5"      },
    { "JSP",          "jsp"        },
    /* K */
    { "KIXtart",      "kix"        },
    { "Kotlin",       "kotlin"     },
    /* L */
    { "LaTeX",        "latex"      },
    { "Lisp",         "lisp"       },
    { "Lua",          "lua"        },
    /* M */
    { "Makefile",     "makefile"   },
    { "MATLAB",       "matlab"     },
    { "Microsoft Transact-SQL", "mssql" },
    { "MMIXAL",       "mmixal"     },
    { "MS-DOS Style", "nfo"        },
    /* N */
    { "Nim",          "nim"        },
    { "Nncrontab",    "nncrontab"  },
    { "NSIS",         "nsis"       },
    /* O */
    { "Objective-C",  "objc"       },
    { "OCaml",        "ocaml"      },
    { "OScript",      "oscript"    },
    /* P */
    { "Pascal",       "pascal"     },
    { "Perl",         "perl"       },
    { "PHP",          "php"        },
    { "PostScript",   "postscript" },
    { "PowerShell",   "powershell" },
    { "Properties",   "props"      },
    { "Purebasic",    "purebasic"  },
    { "Python",       "python"     },
    /* R */
    { "R",            "r"          },
    { "Raku",         "raku"       },
    { "REBOL",        "rebol"      },
    { "Registry",     "registry"   },
    { "Resource file","rc"         },
    { "Ruby",         "ruby"       },
    { "Rust",         "rust"       },
    /* S */
    { "S-Record",     "srec"       },
    { "SAS",          "sas"        },
    { "Scheme",       "scheme"     },
    { "Smalltalk",    "smalltalk"  },
    { "Spice",        "spice"      },
    { "SQL",          "sql"        },
    { "Swift",        "swift"      },
    /* T */
    { "Tcl",          "tcl"        },
    { "Tektronix extended HEX", "tehex" },
    { "TeX",          "tex"        },
    { "TOML",         "toml"       },
    { "txt2tags",     "txt2tags"   },
    { "TypeScript",   "typescript" },
    /* V */
    { "VBScript",     "vb"         },
    { "Verilog",      "verilog"    },
    { "VHDL",         "vhdl"       },
    { "Visual Prolog","visualprolog" },
    { "Visual Basic", "vb"         },
    /* X */
    { "XML",          "xml"        },
    /* Y */
    { "YAML",         "yaml"       },
    /* Z */
    { "Zig",          "zig"        },
};
const char *main_lang_entry(int i, const char **key)
{
    if (i < 0 || i >= (int)G_N_ELEMENTS(kLangs)) return NULL;
    if (key) *key = kLangs[i].key;
    return kLangs[i].display;
}

static const int kLangsCount = (int)(sizeof(kLangs) / sizeof(kLangs[0]));

/* GAP-112 — uppercased first letter of the display name whose key matches,
 * or 0 when the key names no built-in entry (Normal Text, UDLs). */
static char main_lang_letter_for_key(const char *key)
{
    if (!key || !*key) return 0;
    for (int i = 0; i < kLangsCount; i++) {
        if (strcmp(kLangs[i].key, key) == 0) {
            char c = kLangs[i].display[0];
            return (char)((c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c);
        }
    }
    return 0;
}

/* Fill `lang` (assumed empty) with the full Language-menu content:
 * None row, letter-grouped built-ins, the UDL submenu/admin, and one row
 * per loaded UDL. The letter submenu containing `current_key` gets a
 * trailing check glyph in its label (see main_sync_language_menu). */
static void populate_language_menu(GMenu *lang, const char *current_key)
{
    char marked = main_lang_letter_for_key(current_key);
    g_object_set_data(G_OBJECT(lang), "npp-marked-letter",
                      GINT_TO_POINTER((int)marked));
    {
        GMenu *none_grp = g_menu_new();
        GMenuItem *mi = g_menu_item_new("None (Normal Text)", NULL);
        g_menu_item_set_action_and_target(mi, "app.set-language", "s", "");
        g_menu_append_item(none_grp, mi);
        g_object_unref(mi);
        g_menu_append_section(lang, NULL, G_MENU_MODEL(none_grp));
        g_object_unref(none_grp);
    }
    {
        char letter = 0;
        GMenu *letter_grp = NULL;
        char letter_label[8];
        for (int i = 0; i < kLangsCount; i++) {
            char first = (char)((kLangs[i].display[0] >= 'a' && kLangs[i].display[0] <= 'z')
                                ? (kLangs[i].display[0] - 'a' + 'A')
                                : kLangs[i].display[0]);
            if (first != letter) {
                if (letter_grp) {
                    g_menu_append_submenu(lang, letter_label, G_MENU_MODEL(letter_grp));
                    g_object_unref(letter_grp);
                }
                letter = first;
                g_snprintf(letter_label, sizeof letter_label,
                           (letter == marked) ? "%c   ✓" : "%c", letter);
                letter_grp = g_menu_new();
            }
            GMenuItem *mi = g_menu_item_new(kLangs[i].display, NULL);
            g_menu_item_set_action_and_target(mi, "app.set-language", "s",
                                              kLangs[i].key);
            g_menu_append_item(letter_grp, mi);
            g_object_unref(mi);
        }
        if (letter_grp) {
            g_menu_append_submenu(lang, letter_label, G_MENU_MODEL(letter_grp));
            g_object_unref(letter_grp);
        }
    }
    /* Q-fix Language → User Defined Language submenu (matches macOS — 3 items). */
    {
        GMenu *udl = g_menu_new();
        g_menu_append(udl, "Define your language…",                "app.udl-define");
        g_menu_append(udl, "Open User Defined Language Folder…",   "app.udl-open-folder");
        g_menu_append(udl, "Nextpad++ User Defined Languages Collection", "app.udl-collection");
        g_menu_append_submenu(lang, "User Defined Language", G_MENU_MODEL(udl));
        g_object_unref(udl);
        /* Top-level Admin entry, no separator (macOS 426b88c/ad33623). */
        g_menu_append(lang, "User Defined Language Admin…", "app.udl-admin");
    }
    /* #4 — every loaded User Defined Language as a selectable, radio-checked
     * Language-menu entry (macOS lists them after the UDL submenu, from
     * ~/.nextpad++/userDefineLangs/). */
    {
        extern void udl_load_all(void);
        extern int  udl_count(void);
        extern const char *udl_name(int);
        extern const char *udl_key(int);
        udl_load_all();
        int nudl = udl_count();
        if (nudl > 0) {
            GMenu *udls = g_menu_new();
            for (int i = 0; i < nudl; i++) {
                const char *nm = udl_name(i), *ky = udl_key(i);
                if (!nm || !ky) continue;
                GMenuItem *mi = g_menu_item_new(nm, NULL);
                g_menu_item_set_action_and_target(mi, "app.set-language",
                                                  "s", ky);
                g_menu_append_item(udls, mi);
                g_object_unref(mi);
            }
            g_menu_append_section(lang, NULL, G_MENU_MODEL(udls));
            g_object_unref(udls);
        }
    }
}

/* set-language is a stateful (radio) action: the Language-menu item whose
 * target equals the current state shows the check mark. change-state is
 * fired both by a menu pick and by main_sync_language_menu() on tab
 * switch / file open. */
static void action_set_language_change(GSimpleAction *a, GVariant *new_state,
                                        gpointer u) {
    (void)u;
    g_simple_action_set_state(a, new_state);
    const char *key = new_state ? g_variant_get_string(new_state, NULL) : NULL;
    GtkWidget *sci = current_sci();
    if (sci) lexer_apply(sci, (key && *key) ? key : NULL);
    NppDoc *doc = editor_current_doc();
    if (doc) {                       /* persist the per-document override */
        g_free(doc->language);
        doc->language = g_strdup(key ? key : "");
        /* GAP-80 (macOS setLanguage: fires on every path) — the buffer's
         * language just changed by explicit choice. Styling-only
         * reapplies (theme toggles) intentionally do NOT fire. */
        plugin_notify_lang_changed(doc);
    }
}

/* ──────────────────────────────────────────────────────────────────────
 * G16 Smart Highlight + Brace Matching
 * ────────────────────────────────────────────────────────────────────── */

static void action_goto_matching_brace(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sptr_t pos = sci_send(SCI_GETCURRENTPOS, 0, 0);
    sptr_t match = sci_send(SCI_BRACEMATCH, (uptr_t)pos, 0);
    if (match < 0 && pos > 0) {
        /* Try one position back — caret might be right after the brace */
        match = sci_send(SCI_BRACEMATCH, (uptr_t)(pos - 1), 0);
    }
    if (match >= 0) {
        sci_send(SCI_GOTOPOS, (uptr_t)match, 0);
    }
}

static void action_select_in_brackets(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sptr_t pos = sci_send(SCI_GETCURRENTPOS, 0, 0);
    sptr_t match = sci_send(SCI_BRACEMATCH, (uptr_t)pos, 0);
    if (match < 0 && pos > 0)
        match = sci_send(SCI_BRACEMATCH, (uptr_t)(pos - 1), 0);
    if (match >= 0) {
        sptr_t a2 = pos < match ? pos + 1 : match + 1;
        sptr_t b2 = pos < match ? match    : pos;
        sci_send(SCI_SETSEL, (uptr_t)a2, b2);
    }
}

/* GAP-134 — Smart Highlight (macOS updateSmartHighlight, EditorView.mm:
 * 4114-4168): mark every occurrence of the selected text with indicator 8.
 * Runs from editor.c's SCN_UPDATEUI (deferred to idle there — this
 * backend delivers UPDATEUI from inside Editor::Paint, and mutating
 * indicators mid-paint abandons the frame; the GAP-37 link lesson). */
#define NPP_INDIC_SMARTHIGHLIGHT NPP_INDIC_SMART_HIGHLIGHT /* npp_scintilla_ids.h */

gboolean main_large_file_allows(GtkWidget *sci, const char *feature);  /* below */

void main_smarthighlight_update(GtkWidget *sci)
{
    if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);

    /* One-time indicator styling per view — macOS styles once at editor
     * setup (EditorView.mm:2386-2390); re-sending SETSTYLE every pass
     * would dirty the view for nothing. Gold roundbox: macOS
     * RGB(1.0, 0.85, 0) → BGR 0x00D9FF, alpha 80. */
    if (!g_object_get_data(G_OBJECT(sci), "npp-sh-styled")) {
        scintilla_send_message(s, SCI_INDICSETSTYLE, NPP_INDIC_SMARTHIGHLIGHT,
                               INDIC_ROUNDBOX);
        scintilla_send_message(s, SCI_INDICSETFORE,  NPP_INDIC_SMARTHIGHLIGHT,
                               0x00D9FF);
        scintilla_send_message(s, SCI_INDICSETALPHA, NPP_INDIC_SMARTHIGHLIGHT, 80);
        g_object_set_data(G_OBJECT(sci), "npp-sh-styled", GINT_TO_POINTER(1));
    }

    /* Always clear FIRST, unconditionally (macOS rule) — this is also
     * what retires Find-All-in-Current marks on the next selection
     * change instead of leaving them stranded forever. */
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, NPP_INDIC_SMARTHIGHLIGHT, 0);
    scintilla_send_message(s, SCI_INDICATORCLEARRANGE, 0, doc_len);

    if (!g_prefs.smart_highlight) return;

    /* Large-file gate (macOS: _largeFileMode && !allowSmartHilite —
     * sweeping a multi-million-line buffer dominates wall time). */
    if (!main_large_file_allows(sci, "smarthilite")) return;

    /* Selection-driven: ≥ 2 chars, single line (macOS's no-newline test;
     * the old 80-char cap was a Linux-only invention — macOS has none). */
    sptr_t sel_start = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t sel_end   = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    sptr_t sel_len   = sel_end - sel_start;
    if (sel_len < 2) return;
    if (scintilla_send_message(s, SCI_LINEFROMPOSITION, sel_start, 0) !=
        scintilla_send_message(s, SCI_LINEFROMPOSITION, sel_end,   0)) return;

    /* A column (rectangular) or multiple selection must NOT drive single-word
     * highlighting (GH #26). For such a selection SCI_GETSELTEXT concatenates
     * each row/range and appends an EOL separator after *every* row (including
     * the last — see Editor::CopySelectionRange), so its byte length exceeds
     * sel_end-sel_start; sizing the needle buffer from the span then overran
     * the heap and aborted in g_free. Bail here as macOS does (it rejects any
     * needle containing a newline). A one-row rectangle reports
     * SCI_GETSELECTIONS==1, so the rectangle test is the one that catches it —
     * the selection-count test alone would miss it. */
    if (scintilla_send_message(s, SCI_SELECTIONISRECTANGLE, 0, 0) ||
        scintilla_send_message(s, SCI_GETSELECTIONS, 0, 0) > 1) return;

    /* Size the buffer by what SCI_GETSELTEXT will actually write, never by the
     * selection span — they differ for anything but a plain stream selection. */
    sptr_t needle_len = scintilla_send_message(s, SCI_GETSELTEXT, 0, 0);
    if (needle_len < 2) return;
    char *needle = g_malloc((gsize)needle_len + 1);
    scintilla_send_message(s, SCI_GETSELTEXT, 0, (sptr_t)needle);

    /* Defence in depth (and exact macOS parity): never search for a needle
     * that carries a line break. */
    if (strpbrk(needle, "\r\n")) { g_free(needle); return; }

    /* Flags per prefs; both OFF = substring + case-insensitive (macOS
     * issue #64 — the four toggle states stay orthogonal to the labels).
     * Save/restore the global search state around the sweep — findreplace
     * re-pushes its own flags per operation, but a plugin's in-flight
     * target must not be clobbered by a caret move (GAP-133 lesson). */
    sptr_t save_flags = scintilla_send_message(s, SCI_GETSEARCHFLAGS, 0, 0);
    sptr_t save_ts    = scintilla_send_message(s, SCI_GETTARGETSTART, 0, 0);
    sptr_t save_te    = scintilla_send_message(s, SCI_GETTARGETEND,   0, 0);

    int flags = 0;
    if (g_prefs.smart_hilite_case) flags |= SCFIND_MATCHCASE;
    if (g_prefs.smart_hilite_word) flags |= SCFIND_WHOLEWORD;
    scintilla_send_message(s, SCI_SETSEARCHFLAGS, (uptr_t)flags, 0);

    sptr_t cur = 0;
    while (cur < doc_len) {
        scintilla_send_message(s, SCI_SETTARGETRANGE, cur, doc_len);
        sptr_t hit = scintilla_send_message(s, SCI_SEARCHINTARGET,
                                            (uptr_t)needle_len, (sptr_t)needle);
        if (hit < 0) break;
        sptr_t end = scintilla_send_message(s, SCI_GETTARGETEND, 0, 0);
        if (end <= cur) break;               /* zero-width safety */
        /* Don't re-mark the actual selection itself (macOS rule). */
        if (hit != sel_start)
            scintilla_send_message(s, SCI_INDICATORFILLRANGE, hit, end - hit);
        cur = end;
    }
    g_free(needle);

    scintilla_send_message(s, SCI_SETSEARCHFLAGS, (uptr_t)save_flags, 0);
    scintilla_send_message(s, SCI_SETTARGETRANGE, save_ts, save_te);
}

/* Live-apply hook for the three Searching-page checkboxes: re-run (or
 * clear, when just disabled) on every open editor immediately instead of
 * waiting for each tab's next selection change. */
void main_smarthighlight_refresh_all(void)
{
    GPtrArray *docs = editor_all_docs();
    for (guint i = 0; i < docs->len; i++) {
        NppDoc *d = g_ptr_array_index(docs, i);
        if (d && d->sci) main_smarthighlight_update(d->sci);
    }
    g_ptr_array_free(docs, TRUE);
}

/* ──────────────────────────────────────────────────────────────────────
 * G19 Hash + MIME Tools
 * ────────────────────────────────────────────────────────────────────── */

/* Get the selected text or whole doc text from current Scintilla. */
static char *grab_text_for_op(gsize *out_len) {
    GtkWidget *sci = current_sci(); if (!sci) { *out_len = 0; return g_strdup(""); }
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    sptr_t len, src_start;
    if (a == b) {
        len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
        src_start = 0;
    } else {
        if (a > b) { sptr_t t = a; a = b; b = t; }
        len = b - a;
        src_start = a;
    }
    char *buf = g_malloc((gsize)len + 1);
    struct Sci_TextRangeFull tr;
    tr.chrg.cpMin = src_start;
    tr.chrg.cpMax = src_start + len;
    tr.lpstrText  = buf;
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    *out_len = (gsize)len;
    return buf;
}

static void show_result_dialog(const char *title, const char *body) {
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", body);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    /* Make the body monospace + selectable. */
    GList *labels = gtk_container_get_children(GTK_CONTAINER(content));
    for (GList *l = labels; l; l = l->next) {
        if (GTK_IS_BOX(l->data)) {
            GList *kids = gtk_container_get_children(GTK_CONTAINER(l->data));
            for (GList *k = kids; k; k = k->next) {
                if (GTK_IS_LABEL(k->data)) {
                    gtk_label_set_selectable(GTK_LABEL(k->data), TRUE);
                }
            }
            g_list_free(kids);
        }
    }
    g_list_free(labels);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

static void do_hash(GChecksumType type, const char *title) {
    gsize len; char *buf = grab_text_for_op(&len);
    gchar *hex = g_compute_checksum_for_data(type, (const guchar *)buf, len);
    if (hex) {
        show_result_dialog(title, hex);
        g_free(hex);
    }
    g_free(buf);
}
static void do_hash_clip(GChecksumType type) {
    gsize len; char *buf = grab_text_for_op(&len);
    gchar *hex = g_compute_checksum_for_data(type, (const guchar *)buf, len);
    if (hex) {
        npp_clipboard_set_text(hex);
        g_free(hex);
    }
    g_free(buf);
}

#define HASH_PAIR(NAME, CTYPE) \
    static void action_hash_##NAME(GSimpleAction *a, GVariant *p, gpointer u) {\
        (void)a;(void)p;(void)u; do_hash(CTYPE, "" #NAME " hash"); } \
    static void action_hash_##NAME##_clip(GSimpleAction *a, GVariant *p, gpointer u) {\
        (void)a;(void)p;(void)u; do_hash_clip(CTYPE); }

HASH_PAIR(md5,    G_CHECKSUM_MD5)
HASH_PAIR(sha1,   G_CHECKSUM_SHA1)
HASH_PAIR(sha256, G_CHECKSUM_SHA256)
HASH_PAIR(sha512, G_CHECKSUM_SHA512)
#undef HASH_PAIR

/* Q-align "Generate Hash from Files…" (macOS hashMD5FromFiles:, etc.).
 * Opens a multi-file picker, hashes each, and shows a result dialog with
 * a copyable text view. */
static void do_hash_from_files(GChecksumType type, const char *title) {
    GtkWidget *picker = gtk_file_chooser_dialog_new(
        "Select files to hash",
        g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Hash",   GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(picker), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(picker)) != GTK_RESPONSE_ACCEPT) {
        gtk_widget_destroy(picker);
        return;
    }
    GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(picker));
    gtk_widget_destroy(picker);
    GString *out = g_string_new(NULL);
    for (GSList *it = files; it; it = it->next) {
        const char *path = it->data;
        gchar *body = NULL; gsize len = 0;
        if (g_file_get_contents(path, &body, &len, NULL)) {
            gchar *hex = g_compute_checksum_for_data(type, (guchar *)body, len);
            if (hex) {
                g_string_append_printf(out, "%s  %s\n", hex, path);
                g_free(hex);
            }
            g_free(body);
        } else {
            g_string_append_printf(out, "(failed)  %s\n", path);
        }
    }
    g_slist_free_full(files, g_free);

    GtkWidget *dlg = gtk_dialog_new_with_buttons(title,
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        "_Copy", 1, "_Close", GTK_RESPONSE_CLOSE, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    GtkWidget *tv = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    GtkTextBuffer *tb = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
    gtk_text_buffer_set_text(tb, out->str, -1);
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sw), 640);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 280);
    gtk_container_add(GTK_CONTAINER(sw), tv);
    npp_box_pack(GTK_BOX(box), sw, TRUE, 0);
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == 1)
        npp_clipboard_set_text(out->str);
    gtk_widget_destroy(dlg);
    g_string_free(out, TRUE);
}
#define HASH_FILES(NAME, CTYPE, LBL) \
    static void action_hash_##NAME##_files(GSimpleAction *a, GVariant *p, gpointer u) {\
        (void)a;(void)p;(void)u; do_hash_from_files(CTYPE, LBL " from Files"); }
HASH_FILES(md5,    G_CHECKSUM_MD5,    "MD5")
HASH_FILES(sha1,   G_CHECKSUM_SHA1,   "SHA-1")
HASH_FILES(sha256, G_CHECKSUM_SHA256, "SHA-256")
HASH_FILES(sha512, G_CHECKSUM_SHA512, "SHA-512")
#undef HASH_FILES

/* Q-align Search → Mark dialog: opens Find dialog with mark semantics.
 * Simplest first cut: open the Find dialog (the user can then use one of
 * the Mark All Occurrences submenu items afterward). */
static void action_show_mark_dialog(GSimpleAction *a, GVariant *p, gpointer u);
/* Q-align Search → Search Results Window: toggle the panel. */
static void action_show_search_results_window(GSimpleAction *a, GVariant *p, gpointer u);

/* Q-align Path Completion: when triggered, show filesystem completions for
 * the path the caret is in. Minimal first cut: scan the word boundary back
 * for a path prefix, list matching files, show in SCI autocomplete UI. */
static void action_path_completion(GSimpleAction *a, GVariant *p, gpointer u);

static void action_show_mark_dialog(GSimpleAction *a, GVariant *p, gpointer u) {
    /* Q-align: now routes to the unified 5-tab Find dialog's Mark tab. */
    action_show_mark_dialog_q(a, p, u);
}

static void action_show_search_results_window(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    extern gboolean searchresults_is_visible(void);
    extern void     searchresults_set_visible(gboolean);
    searchresults_set_visible(!searchresults_is_visible());
}

static void action_path_completion(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    /* Walk backwards from caret collecting path-safe characters. */
    GString *prefix = g_string_new(NULL);
    for (sptr_t p2 = pos - 1; p2 >= 0; p2--) {
        char c = (char)scintilla_send_message(s, SCI_GETCHARAT, (uptr_t)p2, 0);
        if (c == ' ' || c == '\t' || c == '\n' || c == '"' || c == '\'' ||
            c == '(' || c == '[' || c == '<' || c == ':' ||
            (c == ',' && prefix->len > 0)) break;
        g_string_prepend_c(prefix, c);
    }
    if (prefix->len == 0) { g_string_free(prefix, TRUE); return; }
    /* Split into dir + partial basename. */
    char *slash = strrchr(prefix->str, '/');
    gchar *dir, *partial;
    if (!slash) {
        dir = g_strdup(".");
        partial = g_strdup(prefix->str);
    } else {
        dir = g_strndup(prefix->str, slash - prefix->str + 1);
        if (dir[0] == '~') {
            gchar *home = g_strdup(g_get_home_dir());
            gchar *expanded = g_strconcat(home, dir + 1, NULL);
            g_free(dir); dir = expanded; g_free(home);
        }
        partial = g_strdup(slash + 1);
    }
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) {
        g_string_free(prefix, TRUE); g_free(dir); g_free(partial);
        return;
    }
    GString *list = g_string_new(NULL);
    const char *name;
    while ((name = g_dir_read_name(d))) {
        if (!*partial || strncmp(name, partial, strlen(partial)) == 0) {
            if (list->len > 0) g_string_append_c(list, ' ');
            g_string_append(list, name);
        }
    }
    g_dir_close(d);
    if (list->len > 0)
        scintilla_send_message(s, SCI_AUTOCSHOW,
                               (uptr_t)strlen(partial), (sptr_t)list->str);
    g_string_free(list, TRUE);
    g_string_free(prefix, TRUE);
    g_free(dir); g_free(partial);
}

/* Base64 encode / decode (replaces selection / whole doc). */
static void replace_target(const char *text, gsize len) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (a == b) {
        /* Replace whole doc. */
        scintilla_send_message(s, SCI_SETTEXT, 0, (sptr_t)text);
    } else {
        char *zterm = g_strndup(text, len);
        scintilla_send_message(s, SCI_REPLACESEL, 0, (sptr_t)zterm);
        g_free(zterm);
    }
}

static void action_base64_enc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    gchar *enc = g_base64_encode((const guchar *)buf, len);
    replace_target(enc, enc ? strlen(enc) : 0);
    g_free(enc); g_free(buf);
}
static void action_base64_dec(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    gsize out_len = 0;
    guchar *dec = g_base64_decode(buf ? buf : "", &out_len);
    replace_target((const char *)dec, out_len);
    g_free(dec); g_free(buf);
}

/* Q6 — matching macOS MIME Tools (MainWindowController.mm:6867-6872). */

/* "Encode with Padding" is the standard Base64 (= padding). GLib's
 * g_base64_encode already produces padded output, so this is just an alias
 * that gives the menu item a separate name for clarity. */
static void action_base64_enc_padded(GSimpleAction *a, GVariant *p, gpointer u) {
    action_base64_enc(a, p, u);
}

/* "Strict Mode" decoder: reject any input that contains characters outside
 * the Base64 alphabet (including whitespace). g_base64_decode silently
 * skips invalid chars, so we pre-validate. */
static void action_base64_dec_strict(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    /* Validate: only [A-Za-z0-9+/=] allowed, length divisible by 4. */
    gboolean ok = (len % 4) == 0;
    for (gsize i = 0; ok && i < len; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '='))
            ok = FALSE;
    }
    if (!ok) {
        GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(g_window),
            GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_OK,
            "Strict-mode decode rejected: invalid Base64 characters or bad padding.");
        gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
        g_free(buf);
        return;
    }
    gsize out_len = 0;
    guchar *dec = g_base64_decode(buf ? buf : "", &out_len);
    replace_target((const char *)dec, out_len);
    g_free(dec); g_free(buf);
}

/* URL-safe Base64: replaces "+" with "-", "/" with "_", strips "=" padding
 * (matches RFC 4648 §5 base64url). */
static void action_base64_enc_urlsafe(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    gchar *std = g_base64_encode((const guchar *)buf, len);
    if (std) {
        /* In-place rewrite: standard alphabet → URL-safe alphabet, drop '='. */
        gsize w = 0;
        for (gsize r = 0; std[r]; r++) {
            char c = std[r];
            if      (c == '+') std[w++] = '-';
            else if (c == '/') std[w++] = '_';
            else if (c == '=') /* skip */;
            else               std[w++] = c;
        }
        std[w] = '\0';
        replace_target(std, w);
    }
    g_free(std); g_free(buf);
}

static void action_base64_dec_urlsafe(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    /* Re-pad and translate URL-safe → standard so g_base64_decode accepts it. */
    GString *std = g_string_sized_new(len + 4);
    for (gsize i = 0; i < len; i++) {
        char c = buf[i];
        if      (c == '-') g_string_append_c(std, '+');
        else if (c == '_') g_string_append_c(std, '/');
        else if (c == '\n' || c == '\r' || c == ' ' || c == '\t') /* skip */;
        else               g_string_append_c(std, c);
    }
    while (std->len % 4) g_string_append_c(std, '=');
    gsize out_len = 0;
    guchar *dec = g_base64_decode(std->str, &out_len);
    replace_target((const char *)dec, out_len);
    g_free(dec); g_string_free(std, TRUE); g_free(buf);
}

static void action_ascii_to_hex(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    GString *hex = g_string_sized_new(len * 2);
    for (gsize i = 0; i < len; i++) g_string_append_printf(hex, "%02X", (unsigned char)buf[i]);
    replace_target(hex->str, hex->len);
    g_string_free(hex, TRUE); g_free(buf);
}
static int hex_nyb(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void action_hex_to_ascii(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; char *buf = grab_text_for_op(&len);
    GString *out = g_string_sized_new(len / 2);
    int hi = -1;
    for (gsize i = 0; i < len; i++) {
        int n = hex_nyb(buf[i]);
        if (n < 0) continue;  /* Skip whitespace / non-hex */
        if (hi < 0) hi = n;
        else { g_string_append_c(out, (char)((hi << 4) | n)); hi = -1; }
    }
    replace_target(out->str, out->len);
    g_string_free(out, TRUE); g_free(buf);
}

/* ──────────────────────────────────────────────────────────────────────
 * G25 Toggle actions for remaining panels (Char Panel / Clip History /
 *      Project Panel) — these modules are grafted; we just wire toggles.
 * ────────────────────────────────────────────────────────────────────── */
static gboolean s_charpanel_visible = FALSE;
static gboolean s_cliphistory_visible = FALSE;
static gboolean s_project_visible    = FALSE;

static void action_toggle_charpanel(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    s_charpanel_visible = !s_charpanel_visible;
    extern void charpanel_set_visible(gboolean);
    charpanel_set_visible(s_charpanel_visible);
}
static void action_toggle_cliphistory(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    s_cliphistory_visible = !s_cliphistory_visible;
    extern void cliphistory_set_visible(gboolean);
    cliphistory_set_visible(s_cliphistory_visible);
}
static void action_toggle_project(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    s_project_visible = !s_project_visible;
    extern gboolean project_is_visible(void);
    extern void     project_set_visible(gboolean);
    project_set_visible(!project_is_visible());
}

/* ──────────────────────────────────────────────────────────────────────
 * G12 Edit menu — full macOS parity
 * ────────────────────────────────────────────────────────────────────── */

static void insert_text_at_caret(const char *s) {
    GtkWidget *w = current_sci(); if (!w) return;
    scintilla_send_message(SCINTILLA(w), SCI_REPLACESEL, 0, (sptr_t)s);
}
static void action_insert_dt_short(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    char buf[64]; strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    insert_text_at_caret(buf);
}
static void action_insert_dt_long(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    char buf[128]; strftime(buf, sizeof(buf), "%A, %B %e, %Y at %I:%M %p", &tm);
    insert_text_at_caret(buf);
}
static void action_insert_blank_above(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_HOME, 0, 0);
    sci_send(SCI_NEWLINE, 0, 0);
    sci_send(SCI_LINEUP, 0, 0);
}
/* Q-fix: Insert Date/Time (Custom) — strftime format via GtkEntry dialog. */
static void action_insert_datetime_custom(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *dlg = gtk_dialog_new_with_buttons("Insert Date/Time (Custom Format)",
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Insert", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    npp_box_pack(GTK_BOX(box), gtk_label_new(i18n_translate("strftime format (e.g. %Y-%m-%d %H:%M):")), FALSE, 4);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), "%Y-%m-%d %H:%M:%S");
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    npp_box_pack(GTK_BOX(box), entry, FALSE, 4);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        const char *fmt = gtk_entry_get_text(GTK_ENTRY(entry));
        time_t t = time(NULL);
        struct tm *lt = localtime(&t);
        char out[256];
        if (strftime(out, sizeof(out), fmt, lt) > 0)
            sci_send(SCI_REPLACESEL, 0, (sptr_t)out);
    }
    gtk_widget_destroy(dlg);
}

/* Q-fix Paste Special: HTML / RTF / binary copy+paste (4 items).
 * GTK Clipboard exposes typed targets; we request the matching MIME and
 * splat the byte stream into Scintilla. Binary copy/paste round-trips
 * through a base64 fence so embedded NULs survive a paste into the
 * editor body (which is otherwise UTF-8 only). */
/* Paste-special (HTML / RTF source). GTK4 clipboard reads are async and
 * mime-typed: read the requested mime as a stream and splat the bytes into
 * Scintilla. */
static void on_paste_mime_spliced(GObject *src, GAsyncResult *res, gpointer ud) {
    GInputStream *in = G_INPUT_STREAM(ud);
    GOutputStream *mem = G_OUTPUT_STREAM(src);
    g_output_stream_splice_finish(mem, res, NULL);
    gsize len = g_memory_output_stream_get_data_size(G_MEMORY_OUTPUT_STREAM(mem));
    if (len) {
        char *txt = g_strndup(g_memory_output_stream_get_data(
                                  G_MEMORY_OUTPUT_STREAM(mem)), len);
        sci_send(SCI_REPLACESEL, 0, (sptr_t)txt);
        g_free(txt);
    }
    g_object_unref(mem);
    g_object_unref(in);
}
static void on_paste_mime_ready(GObject *src, GAsyncResult *res, gpointer ud) {
    (void)ud;
    GInputStream *stream = gdk_clipboard_read_finish(GDK_CLIPBOARD(src),
                                                     res, NULL, NULL);
    if (!stream) return;
    /* Found with GAP-171: a synchronous g_input_stream_read loop here
     * deadlocked — the X11 selection stream is fed by the same main loop
     * this callback blocks (reproduced: Paste HTML hung the app with an
     * xclip owner). Drain asynchronously into a memory stream instead,
     * exactly like pastelinks' reader. */
    GOutputStream *mem = g_memory_output_stream_new_resizable();
    g_output_stream_splice_async(mem, stream,
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE, G_PRIORITY_DEFAULT, NULL,
        on_paste_mime_spliced, stream);
}
static void paste_special_mime(const char *mime) {
    GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
    const char *mimes[] = { mime, NULL };
    gdk_clipboard_read_async(cb, mimes, G_PRIORITY_DEFAULT, NULL,
                             on_paste_mime_ready, NULL);
}
static void action_paste_html(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    paste_special_mime("text/html");
}
static void action_paste_rtf(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    paste_special_mime("text/rtf");
}

/* GAP-171 (macOS 48335e2, issue #299): Paste Special ▸ Paste with Hyperlinks.
 * A browser copy carries text/plain, text/html and sometimes text/rtf; a
 * normal paste keeps only the plain text, where anchor hrefs don't exist —
 * links "vanish". This converts the HTML flavour (RTF as fallback, plain
 * text as last resort) into readable text where every anchor becomes
 * Markdown-style [text](url) — see pastelinks.c for the 1:1 walker port.
 * Inserted via SCI_REPLACESEL: one undo step, read-only-safe, the same
 * semantics as the sibling Paste Special commands; Ctrl-V is untouched.
 *
 * GTK4 clipboard reads are async, so the macOS if-chain becomes a chain of
 * callbacks over one job: [source URL] → text/html → text/rtf → text.
 *
 * Source-URL side channel (macOS reads org.chromium.source-url /
 * public.url to resolve relative hrefs): on Linux, Firefox exports
 * text/x-moz-url-priv (its kURLPrivateMime — the copied page's URL,
 * UTF-16) next to its HTML; Chromium's Linux clipboard code exports no
 * source-URL flavour (org.chromium.source-url is macOS-only), so
 * chromium/x-source-url is probed only in case a build starts offering
 * it. Neither was checked against a live browser here (headless Xvfb +
 * xclip only) — gdk_content_formats_to_string(gdk_clipboard_get_formats())
 * is the way to re-verify. With no side channel available, relative
 * hrefs stay verbatim, exactly like macOS with an empty base. */
enum { kPasteLinksMaxHTML = 4 * 1024 * 1024 };   /* whole-page copies stay sane */

typedef struct {
    GdkClipboard *cb;
    char         *base;     /* source URL for relative hrefs, may be NULL */
    int           step;     /* 0 base, 1 html, 2 rtf */
} PasteLinksJob;

static void paste_links_step(PasteLinksJob *job);

static void paste_links_done(PasteLinksJob *job, char *txt) {
    if (txt && *txt) sci_send(SCI_REPLACESEL, 0, (sptr_t)txt);
    else gdk_display_beep(gdk_display_get_default());   /* NSBeep */
    g_free(txt);
    g_free(job->base);
    g_free(job);
}

static void on_paste_links_text(GObject *src, GAsyncResult *res, gpointer ud) {
    PasteLinksJob *job = ud;
    char *txt = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);
    paste_links_done(job, txt);          /* plain fallback — or beep */
}

/* One flavour's bytes are in (NULL/0 when the owner doesn't offer it). */
static void paste_links_consume(PasteLinksJob *job, const guchar *bytes, gsize len) {
    char *txt = NULL;
    if (job->step == 0) {
        /* Firefox's x-moz-url-priv is "url" (sometimes "url\ntitle"), UTF-16. */
        char *u = pastelinks_bytes_to_utf8(bytes, len);
        if (u) {
            char *nl = strchr(u, '\n');
            if (nl) *nl = '\0';
            g_strstrip(u);
            if (*u) job->base = g_strdup(u);
            g_free(u);
        }
    } else if (job->step == 1) {
        if (len && len < kPasteLinksMaxHTML) {
            char *html = pastelinks_bytes_to_utf8(bytes, len);
            txt = pastelinks_from_html(html, -1, job->base);
            g_free(html);
        }
    } else {
        txt = pastelinks_from_rtf((const char *)bytes, (gssize)len);
    }
    if (txt) { paste_links_done(job, txt); return; }
    job->step++;
    paste_links_step(job);
}

static void on_paste_links_spliced(GObject *src, GAsyncResult *res, gpointer ud) {
    PasteLinksJob *job = ud;
    GOutputStream *mem = G_OUTPUT_STREAM(src);
    g_output_stream_splice_finish(mem, res, NULL);
    GBytes *b = g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(mem));
    g_object_unref(mem);
    gsize len = 0;
    const guchar *bytes = g_bytes_get_data(b, &len);
    paste_links_consume(job, bytes, len);
    g_bytes_unref(b);
}

/* The selection stream must be drained ASYNCHRONOUSLY: on X11 it is fed by
 * SelectionNotify/INCR events that only arrive through the main loop, so a
 * blocking g_input_stream_read() loop here deadlocks the app (verified
 * under Xvfb with xclip owning text/html). */
static void on_paste_links_mime(GObject *src, GAsyncResult *res, gpointer ud) {
    PasteLinksJob *job = ud;
    GInputStream *in = gdk_clipboard_read_finish(GDK_CLIPBOARD(src), res, NULL, NULL);
    if (!in) { paste_links_consume(job, NULL, 0); return; }
    GOutputStream *mem = g_memory_output_stream_new_resizable();
    g_output_stream_splice_async(mem, in,
                                 G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                 G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                 G_PRIORITY_DEFAULT, NULL, on_paste_links_spliced, job);
    g_object_unref(in);
}

/* Ask only for flavours the owner advertises: GDK's X11 backend requests
 * whatever target it is handed, and promiscuous owners (xclip) answer ANY
 * target with their one payload — RTF would come back labelled text/html.
 * A still-unfetched (empty) format list means "unknown" → ask anyway. */
static gboolean paste_links_offered(GdkClipboard *cb, const char *mime) {
    GdkContentFormats *f = gdk_clipboard_get_formats(cb);
    gsize n = 0;
    gdk_content_formats_get_mime_types(f, &n);
    return n == 0 || gdk_content_formats_contain_mime_type(f, mime);
}

static void paste_links_step(PasteLinksJob *job) {
    static const char *kHtml[] = { "text/html", NULL };
    static const char *kRtf[]  = { "text/rtf", NULL };
    for (;;) {
        if (job->step == 1) {
            if (paste_links_offered(job->cb, kHtml[0])) {
                gdk_clipboard_read_async(job->cb, kHtml, G_PRIORITY_DEFAULT, NULL,
                                         on_paste_links_mime, job);
                return;
            }
            job->step = 2;
        } else if (job->step == 2) {
            if (paste_links_offered(job->cb, kRtf[0])) {
                gdk_clipboard_read_async(job->cb, kRtf, G_PRIORITY_DEFAULT, NULL,
                                         on_paste_links_mime, job);
                return;
            }
            job->step = 3;
        } else {
            gdk_clipboard_read_text_async(job->cb, NULL, on_paste_links_text, job);
            return;
        }
    }
}

static void action_paste_hyperlinks(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!current_sci()) return;          /* [self currentEditor] guard */
    PasteLinksJob *job = g_new0(PasteLinksJob, 1);
    job->cb = gdk_display_get_clipboard(gdk_display_get_default());
    /* Only ask for a source URL the owner actually offers — an unmet
     * read_async just errors, but it costs a round trip. */
    static const char *const kBaseMimes[] = { "text/x-moz-url-priv", "chromium/x-source-url" };
    GdkContentFormats *fmts = gdk_clipboard_get_formats(job->cb);
    for (gsize i = 0; i < G_N_ELEMENTS(kBaseMimes); i++) {
        if (gdk_content_formats_contain_mime_type(fmts, kBaseMimes[i])) {
            const char *mimes[] = { kBaseMimes[i], NULL };
            job->step = 0;
            gdk_clipboard_read_async(job->cb, mimes, G_PRIORITY_DEFAULT, NULL,
                                     on_paste_links_mime, job);
            return;
        }
    }
    job->step = 1;
    paste_links_step(job);
}
static void action_copy_binary(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sptr_t s = sci_send(SCI_GETSELECTIONSTART, 0, 0);
    sptr_t e = sci_send(SCI_GETSELECTIONEND, 0, 0);
    if (s == e) return;
    sptr_t len = e - s;
    char *buf = g_malloc(len + 1);
    Sci_TextRangeFull tr = { { s, e }, buf };
    sci_send(SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    gchar *enc = g_base64_encode((guchar *)buf, len);
    gchar *fenced = g_strdup_printf("--BINARY-BEGIN--\n%s\n--BINARY-END--", enc);
    npp_clipboard_set_text(fenced);
    g_free(fenced); g_free(enc); g_free(buf);
}
static void on_paste_binary_ready(GObject *src, GAsyncResult *res, gpointer u) {
    (void)u;
    gchar *txt = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);
    if (!txt) return;
    const char *open = strstr(txt, "--BINARY-BEGIN--\n");
    const char *close = strstr(txt, "\n--BINARY-END--");
    if (open && close && close > open + 17) {
        gchar *enc = g_strndup(open + 17, (gsize)(close - (open + 17)));
        gsize n = 0;
        guchar *dec = g_base64_decode(enc, &n);
        if (dec) {
            char *cstr = g_malloc(n + 1);
            memcpy(cstr, dec, n); cstr[n] = '\0';
            sci_send(SCI_REPLACESEL, 0, (sptr_t)cstr);
            g_free(cstr); g_free(dec);
        }
        g_free(enc);
    } else {
        sci_send(SCI_REPLACESEL, 0, (sptr_t)txt);
    }
    g_free(txt);
}
static void action_paste_binary(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
    gdk_clipboard_read_text_async(cb, NULL, on_paste_binary_ready, NULL);
}

/* Q-fix Search → Find Characters in Range (find any char in selected range). */
static void action_find_chars_in_range(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *dlg = gtk_dialog_new_with_buttons("Find Characters in Range",
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Find", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    npp_box_pack(GTK_BOX(box), gtk_label_new(i18n_translate("Find any character with codepoint in range:")), FALSE, 4);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *e1 = gtk_entry_new(); gtk_entry_set_text(GTK_ENTRY(e1), "0");
    GtkWidget *e2 = gtk_entry_new(); gtk_entry_set_text(GTK_ENTRY(e2), "31");
    npp_box_pack(GTK_BOX(row), gtk_label_new(i18n_translate("Min:")), FALSE, 0);
    npp_box_pack(GTK_BOX(row), e1, TRUE, 0);
    npp_box_pack(GTK_BOX(row), gtk_label_new(i18n_translate("Max:")), FALSE, 0);
    npp_box_pack(GTK_BOX(row), e2, TRUE, 0);
    npp_box_pack(GTK_BOX(box), row, FALSE, 4);
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        int lo = atoi(gtk_entry_get_text(GTK_ENTRY(e1)));
        int hi = atoi(gtk_entry_get_text(GTK_ENTRY(e2)));
        if (lo > hi) { int t=lo; lo=hi; hi=t; }
        sptr_t pos  = sci_send(SCI_GETCURRENTPOS, 0, 0);
        sptr_t total = sci_send(SCI_GETLENGTH, 0, 0);
        for (sptr_t i = pos + 1; i < total; i++) {
            int c = (int)sci_send(SCI_GETCHARAT, (uptr_t)i, 0);
            if (c >= lo && c <= hi) {
                sci_send(SCI_GOTOPOS, (uptr_t)i, 0);
                sci_send(SCI_SCROLLCARET, 0, 0);
                break;
            }
        }
    }
    gtk_widget_destroy(dlg);
}

/* Q-fix View → View Current File In (4 items, xdg-open variants). */
static void open_current_file_in(const char *binary) {
    NppDoc *doc = editor_current_doc();
    if (!doc || !doc->filepath || !*doc->filepath) return;
    const char *argv[3] = { binary, doc->filepath, NULL };
    g_spawn_async(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
                  NULL, NULL, NULL, NULL);
}
static void action_view_in_firefox(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; open_current_file_in("firefox");
}
static void action_view_in_chrome(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; open_current_file_in("google-chrome");
}
static void action_view_in_chromium(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; open_current_file_in("chromium");
}
static void action_view_in_default(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; open_current_file_in("xdg-open");
}
/* GAP-94c — View ▸ open in a user-configured browser (macOS
 * viewInCustomBrowser). The command is stored in
 * g_prefs.custom_browser; prompt for it the first time (or when the
 * user picks the item with none set), then launch it on the file. */
static void action_view_in_custom(GSimpleAction *a, GVariant *p, gpointer u);

static void on_custbrowser_response(GtkDialog *dlg, int resp, gpointer entry) {
    if (resp == GTK_RESPONSE_ACCEPT) {
        const char *t = gtk_editable_get_text(GTK_EDITABLE(entry));
        g_strlcpy(g_prefs.custom_browser, t ? t : "",
                  sizeof g_prefs.custom_browser);
        prefs_save();
        if (g_prefs.custom_browser[0])
            open_current_file_in(g_prefs.custom_browser);
    }
    gtk_window_destroy(GTK_WINDOW(dlg));
}
static void action_view_in_custom(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (g_prefs.custom_browser[0]) {           /* configured — just launch */
        open_current_file_in(g_prefs.custom_browser);
        return;
    }
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Custom Browser", g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 12);
    gtk_box_set_spacing(GTK_BOX(ca), 8);
    GtkWidget *lbl = gtk_label_new(
        i18n_translate("Browser command (e.g. \"brave\", \"epiphany\", or a full path):"));
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 40);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    npp_box_pack(GTK_BOX(ca), lbl, FALSE, 0);
    npp_box_pack(GTK_BOX(ca), entry, FALSE, 0);
    g_signal_connect(dlg, "response",
                     G_CALLBACK(on_custbrowser_response), entry);
    gtk_widget_show_all(dlg);
    gtk_window_present(GTK_WINDOW(dlg));
}

/* Q-fix View → Distraction Free Mode (matches macOS).
 * Toggles full-screen + hides menubar/toolbar/sidepanel/status for a clean
 * writing surface. Stores prior visibility on the window so we can restore. */
/* GAP-154 — chrome widgets hidden by Post-It / Distraction Free.
 * Filled during on_activate UI construction. */
static GtkWidget *g_toolbar_widget   = NULL;
static GtkWidget *g_statusbar_widget = NULL;
static GtkWidget *g_menubar_hide_ref = NULL;   /* = g_menubar_widget */

/* Recompute the window chrome from BOTH mode flags (macOS
 * togglePostItMode / toggleDistractionFreeMode hide the same widget
 * set; deriving from the flags keeps the two modes composable — leaving
 * one while the other is active must not restore chrome). Restore
 * follows the prefs (#183): tab bar and status bar return to their PREF
 * state, never force-shown. Menubar: only Distraction Free hides it
 * (macOS fullscreen auto-hides the system bar but reveals it on hover;
 * our escape hatch is the Shift+F11 accel). Post-It keeps it — the
 * macOS system menu bar stays reachable in Post-It. */
static void chrome_update(void) {
    if (!g_window) return;
    GObject *w = G_OBJECT(g_window);
    gboolean postit = GPOINTER_TO_INT(g_object_get_data(w, "npp-postit"));
    gboolean dfree  = GPOINTER_TO_INT(g_object_get_data(w, "npp-dfree"));
    gboolean hide = postit || dfree;
    /* GAP-170 — Preferences ▸ Toolbar ▸ Hide: the modes hide, and the
     * restore follows the pref (macOS 5c876f1 replaced its captured
     * snapshots with kPrefShowToolbar so a change made while in a mode
     * wins on exit). */
    if (g_toolbar_widget)
        gtk_widget_set_visible(g_toolbar_widget,
                               !hide && g_prefs.show_toolbar);
    if (g_statusbar_widget)
        gtk_widget_set_visible(g_statusbar_widget,
                               hide ? FALSE : g_prefs.show_status_bar);
    editor_set_tab_bar_hidden_override(hide);
    if (g_menubar_hide_ref)
        gtk_widget_set_visible(g_menubar_hide_ref, !dfree);
}

/* GAP-170 — prefs.c (Toolbar ▸ Hide) and plugin.c (NPPM_HIDETOOLBAR)
 * apply a toolbar-visibility change through the same chrome recompute. */
void main_chrome_update(void) { chrome_update(); }

/* View → Distraction Free (macOS toggleDistractionFreeMode): fullscreen
 * + toolbar/status/tab/menu chrome hidden; restore honours prefs. */
static void action_distraction_free(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_window) return;
    gboolean on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(g_window),
                                                    "npp-dfree"));
    on = !on;
    g_object_set_data(G_OBJECT(g_window), "npp-dfree", GINT_TO_POINTER(on));
    chrome_update();
    if (on) gtk_window_fullscreen(GTK_WINDOW(g_window));
    else    gtk_window_unfullscreen(GTK_WINDOW(g_window));
}

/* View → Post-It Mode (macOS togglePostItMode): borderless sticky-note
 * window — toolbar/status/tab chrome hidden (menubar stays so the mode
 * can be left without the F12 accel), window undecorated, 3 px yellow
 * frame. The macOS keep-above half (NSFloatingWindowLevel) has NO GTK4
 * equivalent — gtk_window_set_keep_above is a documented no-op on
 * GTK4/Wayland (same platform limit as Always on Top); still invoked
 * so X11 environments that honour the hint via the compat layer keep
 * whatever the WM offers. */
static GtkCssProvider *g_postit_css = NULL;

static void action_post_it(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_window) return;
    gboolean on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(g_window),
                                                    "npp-postit"));
    on = !on;
    g_object_set_data(G_OBJECT(g_window), "npp-postit", GINT_TO_POINTER(on));
    chrome_update();
    gtk_window_set_decorated(GTK_WINDOW(g_window), !on);
    if (!g_postit_css) {
        g_postit_css = gtk_css_provider_new();
        /* macOS: 3 px border, colour (1.0, 0.85, 0.3). */
        gtk_css_provider_load_from_data(g_postit_css,
            "window.npp-postit { border: 3px solid rgb(255,217,77); }", -1);
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(), GTK_STYLE_PROVIDER(g_postit_css),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    if (on) gtk_widget_add_css_class(GTK_WIDGET(g_window), "npp-postit");
    else    gtk_widget_remove_css_class(GTK_WIDGET(g_window), "npp-postit");
    gtk_window_set_keep_above(GTK_WINDOW(g_window), on);
}

/* Q-fix View → Hide Line Marks (toggle the bookmark margin width). */
static void action_hide_line_marks(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (!doc) return;
    sptr_t cur = scintilla_send_message(SCINTILLA(doc->sci),
        SCI_GETMARGINWIDTHN, 1, 0);
    scintilla_send_message(SCINTILLA(doc->sci),
        SCI_SETMARGINWIDTHN, 1, cur > 0 ? 0 : 9);
}

/* Q-fix View → Synchronize Scrolling. Pre-existing placeholders in toolbar.c
 * said "until split-pane scroll-sync is wired". This pair toggles a window-
 * level flag we read in split.c on every scroll event in the secondary view. */
static void sync_scroll_toggle(const char *key) {
    if (!g_window) return;
    gboolean on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(g_window), key));
    g_object_set_data(G_OBJECT(g_window), key, GINT_TO_POINTER(!on));
}
static void action_sync_scroll_v(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sync_scroll_toggle("npp-sync-v");
}
static void action_sync_scroll_h(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sync_scroll_toggle("npp-sync-h");
}

/* Q-fix Focus on Another View (cycles focus between primary + secondary). */
static void action_focus_other_view(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; split_focus_other();
}

/* Q-fix File → Print Now — print without showing the page-setup dialog.
 * The current main_do_print is a stub (line ~245) — wire to it so the
 * action surface is complete; future improvement is real default-printer
 * pipeline. */
static void action_print_now(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    main_do_print();
}

/* Q-fix File → Open Containing Folder → {Files, Terminal} split. */
static void action_open_containing_files(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (!doc || !doc->filepath) return;
    gchar *dir = g_path_get_dirname(doc->filepath);
    gchar *uri = g_strdup_printf("file://%s", dir);
    gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
                           uri, GDK_CURRENT_TIME, NULL);
    g_free(uri); g_free(dir);
}
static void action_open_containing_terminal(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (!doc || !doc->filepath) return;
    gchar *dir = g_path_get_dirname(doc->filepath);
    /* Try common terminals in order of preference. */
    const char *terms[] = { "gnome-terminal", "konsole", "xfce4-terminal",
                            "xterm", NULL };
    for (int i = 0; terms[i]; i++) {
        gchar *cmd = g_strdup_printf("%s --working-directory=\"%s\"",
                                     terms[i], dir);
        GError *err = NULL;
        if (g_spawn_command_line_async(cmd, &err)) { g_free(cmd); break; }
        if (err) g_error_free(err);
        g_free(cmd);
    }
    g_free(dir);
}

/* Q-fix Language → User Defined Language (3 actions). The Define dialog
 * itself (udl_editor_show) is being built in a follow-up — for now the
 * action surfaces a placeholder dialog so the menu entry is wired and
 * the action map is complete. */
static void action_udl_define(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    udl_editor_show(g_window ? GTK_WINDOW(g_window) : NULL);
}
static void action_udl_open_folder(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gchar *dir = npp_user_file("userDefineLangs", "");
    if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
        g_mkdir_with_parents(dir, 0755);
    gchar *uri = g_strdup_printf("file://%s", dir);
    gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
                           uri, GDK_CURRENT_TIME, NULL);
    g_free(uri); g_free(dir);
}
static void action_udl_collection(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
        "https://github.com/notepad-plus-plus/userDefinedLanguages",
        GDK_CURRENT_TIME, NULL);
}

/* Q-align Settings → Import submenu (macOS parity). Both forms open a
 * file picker; the chosen file is copied into the appropriate user dir. */
static void npp_info_dialog(const char *msg, const char *detail);
static void import_to_user_dir(const char *subdir, const char *title) {
    GtkWidget *p = gtk_file_chooser_dialog_new(title,
        g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Import", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(p), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(p)) == GTK_RESPONSE_ACCEPT) {
        GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(p));
        gchar *dst_dir = npp_user_file(subdir, "");
        g_mkdir_with_parents(dst_dir, 0755);
        /* GAP-178 (macOS d0ba68b importStyleTheme:) — report failures
         * instead of silently doing nothing, treat "already lives here"
         * as installed rather than as a copy, and open the Style
         * Configurator afterwards so the theme can be picked. The
         * copy itself was already safe here: the source is read fully
         * before g_file_set_contents' atomic temp+rename write, so a
         * failed import never destroys the theme it would replace. */
        int imported = 0, already = 0;
        GString *failures = g_string_new(NULL);
        gchar   *first_reason = NULL;
        for (GSList *it = files; it; it = it->next) {
            gchar *src = it->data;
            gchar *base = g_path_get_basename(src);
            gchar *dst = g_build_filename(dst_dir, base, NULL);
            GFile *fs = g_file_new_for_path(src), *fd = g_file_new_for_path(dst);
            gchar *body = NULL; gsize len = 0; GError *err = NULL;
            if (g_file_equal(fs, fd)) {
                already++;
            } else if (g_file_get_contents(src, &body, &len, &err) &&
                       g_file_set_contents(dst, body, len, &err)) {
                imported++;
            } else {
                if (failures->len) g_string_append(failures, ", ");
                g_string_append(failures, base);
                if (!first_reason && err) first_reason = g_strdup(err->message);
            }
            g_clear_error(&err);
            g_free(body);
            g_object_unref(fs); g_object_unref(fd);
            g_free(dst); g_free(base);
        }
        g_slist_free_full(files, g_free);
        g_free(dst_dir);
        if (failures->len) {
            gchar *list = g_strdup_printf(i18n_translate("Could not import: %s"),
                                          failures->str);
            gchar *detail = first_reason
                ? g_strdup_printf("%s\n\n%s", list, first_reason) : g_strdup(list);
            npp_info_dialog(i18n_translate(title), detail);
            g_free(detail); g_free(list);
        }
        g_string_free(failures, TRUE);
        g_free(first_reason);
        if ((imported > 0 || already > 0) && g_strcmp0(subdir, "themes") == 0)
            styleeditor_show(GTK_WIDGET(g_window), on_styles_applied);
    }
    gtk_widget_destroy(p);
}
static void action_import_plugin(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    import_to_user_dir("plugins", "Import Plugin .so files");
}
static void action_import_style_theme(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    import_to_user_dir("themes", "Import Style Theme");
}

/* Q-align Run menu helpers (macOS parity per 11-run_menu.png).
 * "Get PHP help" runs the canonical PHP doc lookup on selected text.
 * "Wikipedia Search" opens an English Wikipedia search on selected text.
 * "Open selected file path in new instance" tries to launch a fresh
 * Nextpad++ on the path under the cursor / selection. */
static gchar *current_selection_or_word(void) {
    NppDoc *doc = editor_current_doc();
    if (!doc) return NULL;
    ScintillaObject *s = SCINTILLA(doc->sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND, 0, 0);
    if (a == b) {
        sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
        a = scintilla_send_message(s, SCI_WORDSTARTPOSITION, (uptr_t)pos, TRUE);
        b = scintilla_send_message(s, SCI_WORDENDPOSITION,   (uptr_t)pos, TRUE);
    }
    if (a == b) return NULL;
    sptr_t n = b - a;
    gchar *buf = g_malloc(n + 1);
    Sci_TextRangeFull tr = {{a, b}, buf};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    return buf;
}
static void action_get_php_help(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gchar *word = current_selection_or_word(); if (!word) return;
    gchar *url = g_strdup_printf("https://php.net/%s", word);
    gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
                           url, GDK_CURRENT_TIME, NULL);
    g_free(url); g_free(word);
}
static void action_wikipedia_search(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gchar *word = current_selection_or_word(); if (!word) return;
    gchar *esc  = g_uri_escape_string(word, NULL, FALSE);
    gchar *url  = g_strdup_printf(
        "https://en.wikipedia.org/wiki/Special:Search?search=%s", esc);
    gtk_show_uri_on_window(g_window ? GTK_WINDOW(g_window) : NULL,
                           url, GDK_CURRENT_TIME, NULL);
    g_free(url); g_free(esc); g_free(word);
}
/* ── GAP-96 — Window menu (macOS MenuBuilder.mm:946-971) ─────────────── */

/* "Windows…" — the macOS showWindowsList: panel (MWC:6678-6790): a
 * 540x300 resizable modal listing every open document across the
 * primary and both split notebooks — File Name / Type / Path columns —
 * with Activate (default, double-click too) and Close. */
static void action_windows_list(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GPtrArray *docs = editor_all_docs();
    if (!docs || docs->len == 0) { if (docs) g_ptr_array_free(docs, TRUE); return; }

    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        i18n_translate("Windows"),
        g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        i18n_translate("_Close"),   GTK_RESPONSE_CLOSE,
        i18n_translate("Activate"), GTK_RESPONSE_ACCEPT,
        NULL);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 540, 300);
    gtk_window_set_resizable(GTK_WINDOW(dlg), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);

    /* store: name, ext, path, doc pointer */
    GtkListStore *ls = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING,
                                          G_TYPE_STRING, G_TYPE_POINTER);
    for (guint d = 0; d < docs->len; d++) {
        NppDoc *doc = g_ptr_array_index(docs, d);
        char name[256];
        editor_doc_display_name(doc, name, sizeof(name));
        gchar *disp = g_strdup_printf("%s%s", doc->modified ? "*" : "", name);
        const char *dot = strrchr(name, '.');
        const char *ext = (dot && dot != name) ? dot + 1 : "";
        GtkTreeIter it;
        gtk_list_store_append(ls, &it);
        gtk_list_store_set(ls, &it, 0, disp, 1, ext,
                           2, doc->filepath ? doc->filepath : "", 3, doc, -1);
        g_free(disp);
    }
    g_ptr_array_free(docs, TRUE);

    GtkWidget *tv = gtk_tree_view_new_with_model(GTK_TREE_MODEL(ls));
    g_object_unref(ls);
    gtk_tree_selection_set_mode(
        gtk_tree_view_get_selection(GTK_TREE_VIEW(tv)),
        GTK_SELECTION_MULTIPLE);   /* macOS allowsMultipleSelection */
    struct { const char *title; int col; int width; } cols[] = {
        { "File Name", 0, 160 }, { "Type", 1, 60 }, { "Path", 2, 260 },
    };
    for (guint c = 0; c < G_N_ELEMENTS(cols); c++) {
        GtkCellRenderer *r = gtk_cell_renderer_text_new();
        if (cols[c].col == 2)
            g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
        GtkTreeViewColumn *cc = gtk_tree_view_column_new_with_attributes(
            i18n_translate(cols[c].title), r, "text", cols[c].col, NULL);
        gtk_tree_view_column_set_resizable(cc, TRUE);
        gtk_tree_view_column_set_fixed_width(cc, cols[c].width);
        gtk_tree_view_append_column(GTK_TREE_VIEW(tv), cc);
    }
    /* Select the first row like macOS. */
    {
        GtkTreePath *tp = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(tv), tp, NULL, FALSE);
        gtk_tree_path_free(tp);
    }
    /* Double-click = Activate (macOS doubleAction). */
    g_signal_connect_swapped(tv, "row-activated",
        G_CALLBACK(gtk_widget_activate_default), dlg);

    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(sw, TRUE);
    gtk_widget_set_margin_start(sw, 8);
    gtk_widget_set_margin_end(sw, 8);
    gtk_widget_set_margin_top(sw, 8);
    gtk_widget_set_margin_bottom(sw, 8);
    gtk_container_add(GTK_CONTAINER(sw), tv);
    gtk_container_add(GTK_CONTAINER(
        gtk_dialog_get_content_area(GTK_DIALOG(dlg))), sw);
    gtk_widget_show_all(dlg);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        GtkTreeModel *m = NULL;
        GList *rows = gtk_tree_selection_get_selected_rows(
            gtk_tree_view_get_selection(GTK_TREE_VIEW(tv)), &m);
        if (rows) {   /* first selected row, like macOS selectedRow */
            GtkTreeIter it;
            if (gtk_tree_model_get_iter(m, &it, (GtkTreePath *)rows->data)) {
                gpointer doc = NULL;
                gtk_tree_model_get(m, &it, 3, &doc, -1);
                /* Dialog is modal: the doc set cannot change while
                 * it is open, so the pointer is still live. */
                if (doc)
                    editor_activate_doc((NppDoc *)doc);
            }
            g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
        }
    }
    gtk_widget_destroy(dlg);
}

/* "New Window" — macOS openNewWindow (⇧⌘N). One process per window on
 * this port: spawn ourselves with -multiInst so the instance is
 * separate and -nosession so it neither restores nor saves the session
 * (the primary window remains the session owner). */
static void action_new_window(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) return;
    self[n] = '\0';
    const char *argv[] = { self, "-multiInst", "-nosession", NULL };
    g_spawn_async(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
                  NULL, NULL, NULL, NULL);
}

/* "Move to Monitor N" — the Linux-sensible cousin of macOS's
 * "Move to <display>" items. X11 only: Wayland offers no API to
 * position toplevels (same platform limit as Always-on-Top), so the
 * submenu is only built when running on X11 with >1 monitor. */
static void action_move_to_monitor(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)u;
#ifdef GDK_WINDOWING_X11
    if (!g_window || !p) return;
    int want = (int)g_variant_get_int32(p);
    GdkDisplay *d = gtk_widget_get_display(GTK_WIDGET(g_window));
    if (!GDK_IS_X11_DISPLAY(d)) return;
    GListModel *mons = gdk_display_get_monitors(d);
    if (want < 0 || (guint)want >= g_list_model_get_n_items(mons)) return;
    GdkMonitor *mon = g_list_model_get_item(mons, (guint)want);
    GdkRectangle geo;
    gdk_monitor_get_geometry(mon, &geo);
    int scale = gdk_monitor_get_scale_factor(mon);
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(g_window));
    if (surf) {
        Display *xd = gdk_x11_display_get_xdisplay(d);
        Window   xw = gdk_x11_surface_get_xid(surf);
        /* geometry is in logical px; X wants device px. +48 offset keeps
         * the title bar reachable under any panel/dock. */
        XMoveWindow(xd, xw, (geo.x + 48) * scale, (geo.y + 48) * scale);
        XFlush(xd);
    }
    g_object_unref(mon);
#else
    (void)p;
#endif
}

static void action_open_in_new_instance(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gchar *path = current_selection_or_word(); if (!path) return;
    /* If the selection is a relative path, resolve against current doc dir. */
    gchar *full = path;
    if (path[0] != '/') {
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) {
            gchar *dir = g_path_get_dirname(doc->filepath);
            full = g_build_filename(dir, path, NULL);
            g_free(dir);
        }
    }
    /* spawn the same binary with `--new-instance <path>` semantics. */
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) {
        self[n] = '\0';
        const char *argv[] = { self, "--gapplication-app-id=org.nextpad.Aux",
                               full, NULL };
        g_spawn_async(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
                      NULL, NULL, NULL, NULL);
    }
    if (full != path) g_free(full);
    g_free(path);
}

/* Q-align: Modify Shortcut/Delete Macro and Run-Command. We don't expose
 * per-tab focus yet — both routes open the existing Shortcut Mapper which
 * has 5 tabs (Main, Macros, Run, Plugin, Scintilla). User clicks the right
 * tab inside. */
static void action_modify_shortcut_macro(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GApplication *app = g_application_get_default();
    if (app) g_action_group_activate_action(G_ACTION_GROUP(app),
                                            "shortcut-map", NULL);
}
/* GAP-145 — a saved Run-menu command (target = the command text). */
static void action_run_saved(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    const char *cmd = p ? g_variant_get_string(p, NULL) : NULL;
    if (!cmd || !*cmd) return;
    NppDoc *d = editor_current_doc();
    run_execute(g_window ? GTK_WINDOW(g_window) : NULL, cmd,
                d ? d->filepath : NULL);
}
/* ── GAP-150 — menu checkmarks + context enable/disable ──────────────
 * GTK renders a check for stateful boolean actions and dims disabled
 * ones; macOS gets both lazily via validateUserInterfaceItem. Here the
 * single source of truth is main_menu_state_sync(), invoked from: app
 * startup, an after-activate hook on every toggle action, tab switch
 * (editor.c on_switch_page), editor_apply_prefs, and the toolbar's
 * macro record buttons. */

static void menu_sync_state(GActionMap *am, const char *name, gboolean on)
{
    GAction *a = g_action_map_lookup_action(am, name);
    if (a) g_simple_action_set_state(G_SIMPLE_ACTION(a),
                                     g_variant_new_boolean(on));
}
static void menu_sync_enabled(GActionMap *am, const char *name, gboolean en)
{
    GAction *a = g_action_map_lookup_action(am, name);
    if (a) g_simple_action_set_enabled(G_SIMPLE_ACTION(a), en);
}

void main_menu_state_sync(void)
{
    GApplication *app = g_application_get_default();
    if (!app) return;
    GActionMap *am = G_ACTION_MAP(app);

    NppDoc *d = editor_current_doc();
    GtkWidget *sci = (d && d->sci) ? d->sci : NULL;
    gboolean have  = sci != NULL;
    gboolean rec   = macro_is_recording();
    gboolean split = editor_split_active();

    /* ── checkmarks ── */
    /* GAP-165 — word wrap / line numbers / indent guides are persisted
     * prefs now; the checks read g_prefs like the Show-* family. */
    menu_sync_state(am, "word-wrap",        g_prefs.word_wrap);
    menu_sync_state(am, "show-ws",          g_prefs.show_whitespace);
    menu_sync_state(am, "show-eol",         g_prefs.show_eol);
    menu_sync_state(am, "show-all-chars",
                    g_prefs.show_whitespace && g_prefs.show_eol);
    menu_sync_state(am, "show-line-numbers", g_prefs.show_line_numbers);
    menu_sync_state(am, "toggle-tab-bar-wrap", g_prefs.tab_bar_wrap);
    menu_sync_state(am, "spell-toggle",     spell_is_enabled());

    if (g_window) {
        GObject *w = G_OBJECT(g_window);
        menu_sync_state(am, "always-on-top",
            GPOINTER_TO_INT(g_object_get_data(w, "npp-ontop")) != 0);
        menu_sync_state(am, "post-it",
            GPOINTER_TO_INT(g_object_get_data(w, "npp-postit")) != 0);
        menu_sync_state(am, "distraction-free",
            GPOINTER_TO_INT(g_object_get_data(w, "npp-dfree")) != 0);
        menu_sync_state(am, "sync-scroll-v",
            GPOINTER_TO_INT(g_object_get_data(w, "npp-sync-v")) != 0);
        menu_sync_state(am, "sync-scroll-h",
            GPOINTER_TO_INT(g_object_get_data(w, "npp-sync-h")) != 0);
    }

    sptr_t eol = -1;
    gboolean ro = FALSE, indent_g = FALSE, wrapsym = FALSE,
             marks_hidden = FALSE, be_armed = FALSE, rtl = FALSE;
    if (sci) {
        ScintillaObject *so = SCINTILLA(sci);
        eol      = scintilla_send_message(so, SCI_GETEOLMODE, 0, 0);
        ro       = scintilla_send_message(so, SCI_GETREADONLY, 0, 0) != 0;
        indent_g = scintilla_send_message(so, SCI_GETINDENTATIONGUIDES, 0, 0) != 0;
        wrapsym  = scintilla_send_message(so, SCI_GETWRAPVISUALFLAGS, 0, 0) != 0;
        marks_hidden =
            scintilla_send_message(so, SCI_GETMARGINWIDTHN, 1, 0) == 0;
        be_armed = g_object_get_data(G_OBJECT(sci), "npp-be-armed") != NULL;
        /* GAP-153 — read the app-side per-widget flag (kept as the
         * source of truth; patch 0016 also makes GETBIDIRECTIONAL
         * real on this backend). */
        rtl      = editor_text_direction_rtl(sci);
    }
    (void)indent_g;
    menu_sync_state(am, "show-indent-guide", g_prefs.show_indent_guides);
    menu_sync_state(am, "show-wrap-symbol",  wrapsym);
    menu_sync_state(am, "hide-line-marks",   marks_hidden);
    menu_sync_state(am, "toggle-readonly",   ro);
    menu_sync_state(am, "begin-end-select",        be_armed);
    menu_sync_state(am, "begin-end-select-column", be_armed);
    menu_sync_state(am, "text-dir-rtl",  have && rtl);
    menu_sync_state(am, "text-dir-ltr",  have && !rtl);
    menu_sync_state(am, "eol-crlf", eol == SC_EOL_CRLF);
    menu_sync_state(am, "eol-lf",   eol == SC_EOL_LF);
    menu_sync_state(am, "eol-cr",   eol == SC_EOL_CR);
    menu_sync_state(am, "toggle-monitoring",
                    d && d->filepath && d->monitoring);
    menu_sync_state(am, "tab-pin-toggle", sci && editor_tab_pinned(sci));

    /* ── enable/disable rules (macOS validateUserInterfaceItem) ── */
    menu_sync_enabled(am, "macro-start",   have && !rec);
    menu_sync_enabled(am, "macro-stop",    have && rec);
    menu_sync_enabled(am, "macro-play",    have && !rec && macro_has_macro());
    menu_sync_enabled(am, "macro-save-as", have && !rec && macro_has_macro());
    menu_sync_enabled(am, "macro-play-n",  have && !rec);
    menu_sync_enabled(am, "macro-batch",   !rec);
    menu_sync_enabled(am, "sync-scroll-v", split);
    menu_sync_enabled(am, "sync-scroll-h", split);
    menu_sync_enabled(am, "split-focus-other", split);
    menu_sync_enabled(am, "focus-other-view",  split);
    menu_sync_enabled(am, "split-close",       split);
    /* EOL radio: macOS also dims the active mode, but a GTK popover
     * renders NO checkmark on an insensitive item — the check is the
     * more useful signal, so the active mode stays enabled (converting
     * to itself is a harmless no-op). */
    menu_sync_enabled(am, "eol-crlf", have);
    menu_sync_enabled(am, "eol-lf",   have);
    menu_sync_enabled(am, "eol-cr",   have);
    /* Monitoring needs a real file on disk. */
    menu_sync_enabled(am, "toggle-monitoring", d && d->filepath != NULL);

    /* Toolbar record/stop/play buttons mirror the same truth. The
     * toolbar's own handlers already called this pair; menu-initiated
     * Start/Stop Recording reached only the menu half, leaving the
     * toolbar buttons stale (user report 2026-08-13). */
    toolbar_update_macro_buttons();
}

/* Idle trampoline — editor.c defers the tab-switch sync here because
 * the notebook still reports the OLD page during switch-page emission. */
gboolean main_menu_state_sync_idle(gpointer u)
{
    (void)u;
    main_menu_state_sync();
    return G_SOURCE_REMOVE;
}

/* After-activate trampoline: re-derive all states once the toggle's own
 * handler has flipped the underlying truth. */
static void menu_state_after_activate(GSimpleAction *a, GVariant *p,
                                      gpointer u)
{
    (void)a; (void)p; (void)u;
    main_menu_state_sync();
}

static void menu_state_hook_actions(GActionMap *am)
{
    static const char *names[] = {
        "word-wrap","show-ws","show-eol","show-all-chars",
        "show-indent-guide","show-line-numbers","show-wrap-symbol",
        "always-on-top","post-it","distraction-free","hide-line-marks",
        "sync-scroll-v","sync-scroll-h","begin-end-select",
        "begin-end-select-column","eol-crlf","eol-lf","eol-cr",
        "toggle-readonly","toggle-monitoring","toggle-tab-bar-wrap",
        "tab-pin-toggle","text-dir-ltr","text-dir-rtl","spell-toggle",
        "macro-start","macro-stop","macro-play","macro-save-as",
        "split-toggle","split-clone","split-close",
    };
    for (gsize i = 0; i < G_N_ELEMENTS(names); i++) {
        GAction *a = g_action_map_lookup_action(am, names[i]);
        if (a) g_signal_connect_after(a, "activate",
                   G_CALLBACK(menu_state_after_activate), NULL);
    }
}

static void action_modify_shortcut_run(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GApplication *app = g_application_get_default();
    if (app) g_action_group_activate_action(G_ACTION_GROUP(app),
                                            "shortcut-map", NULL);
}

/* Q-align Edit → Begin/End Select (column-mode variant too).
 * macOS behavior: first invocation sets the anchor; second extends the
 * selection from anchor to current caret. The column-mode variant does
 * the same but in rectangle (SC_SEL_RECTANGLE) selection mode. */
static void begin_end_select(gboolean column) {
    NppDoc *doc = editor_current_doc(); if (!doc) return;
    ScintillaObject *s = SCINTILLA(doc->sci);
    sptr_t anchor = (sptr_t)g_object_get_data(G_OBJECT(doc->sci),
                                              "npp-be-anchor");
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    if (anchor == 0 && !g_object_get_data(G_OBJECT(doc->sci),
                                          "npp-be-armed")) {
        /* First press: arm the anchor at current caret. */
        g_object_set_data(G_OBJECT(doc->sci), "npp-be-armed", GINT_TO_POINTER(1));
        g_object_set_data(G_OBJECT(doc->sci), "npp-be-anchor",
                          GSIZE_TO_POINTER((size_t)pos));
        return;
    }
    /* Second press: extend selection. */
    scintilla_send_message(s, SCI_SETSELECTIONMODE,
        column ? SC_SEL_RECTANGLE : SC_SEL_STREAM, 0);
    scintilla_send_message(s, SCI_SETSEL, (uptr_t)anchor, pos);
    g_object_set_data(G_OBJECT(doc->sci), "npp-be-armed", GINT_TO_POINTER(0));
}
static void action_begin_end_select(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; begin_end_select(FALSE);
}
static void action_begin_end_select_column(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; begin_end_select(TRUE);
}

/* Q-align Search → Select and Find Next/Previous: take selection as new
 * needle, then advance. */
static void volatile_find(int direction);
/* GAP-163d — Select-and-Find is the SAME macOS gesture as the volatile
 * pair (selection/word, match-case, wrap, centered) and must not
 * clobber the shared find-dialog state like the old
 * findreplace_set_options round-trip did. */
static void select_and_find(int direction) {
    volatile_find(direction);
}
static void action_select_find_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; select_and_find(+1);
}
static void action_select_find_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; select_and_find(-1);
}

/* Q-align View → Spell Check toggle (spell.c grafted long ago). */
extern void spell_set_enabled(gboolean);
extern gboolean spell_is_enabled(void);
static void action_toggle_spell_check(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gboolean cur = spell_is_enabled();
    spell_set_enabled(!cur);
}

/* Q-fix Settings → Edit Popup ContextMenu (opens contextMenu.xml). */
static void action_edit_popup_ctxmenu(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gchar *path = npp_user_file("", "contextMenu.xml");
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
        /* Seed from bundle if user file missing. */
        gchar *bundle = npp_bundle_file("", "contextMenu.xml");
        if (bundle && g_file_test(bundle, G_FILE_TEST_EXISTS)) {
            gchar *body = NULL; gsize len = 0;
            if (g_file_get_contents(bundle, &body, &len, NULL))
                g_file_set_contents(path, body, len, NULL);
            g_free(body);
        }
        g_free(bundle);
    }
    if (g_file_test(path, G_FILE_TEST_EXISTS))
        editor_open_path(path);
    g_free(path);
}

/* Q-fix Help → Debug Info (system + build snapshot for issue reports). */
/* ── Help ▸ Check for Updates / Install CLI Tool ────────────────────
 * Ports the two macOS app-menu items (AppDelegate checkForUpdates: and
 * MainWindowController installCommandLineTool:) into the Linux Help
 * menu. ────────────────────────────────────────────────────────────── */

/* Simple modal info dialog (GTK4 GtkAlertDialog). */
static void npp_info_dialog(const char *msg, const char *detail) {
#if GTK_CHECK_VERSION(4, 10, 0)
    GtkAlertDialog *d = gtk_alert_dialog_new("%s", msg);
    if (detail) gtk_alert_dialog_set_detail(d, detail);
    gtk_alert_dialog_show(d, g_window ? GTK_WINDOW(g_window) : NULL);
    g_object_unref(d);
#else
    /* GTK < 4.10 (docs/08 §4c): GtkAlertDialog is 4.10 — use
     * GtkMessageDialog (present in all GTK4; deprecated only FROM 4.10,
     * and this branch never compiles there). */
    GtkWidget *d = gtk_message_dialog_new(
        g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", msg);
    if (detail)
        gtk_message_dialog_format_secondary_text(
            GTK_MESSAGE_DIALOG(d), "%s", detail);
    g_signal_connect_swapped(d, "response",
                             G_CALLBACK(gtk_window_destroy), d);
    gtk_window_present(GTK_WINDOW(d));
#endif
}

/* The Help section holding the "Check for Updates" item — kept so its
 * status bullet can be refreshed after a check. */
static GMenu *g_updates_section = NULL;
void main_retranslate_menu(void);   /* defined later in this file */

/* Refresh the "Check for Updates" menu item with a status bullet.
 * GAP-107: three states now, matching macOS — yellow available, green up
 * to date, red check failed (red was never wired before).
 * The bullet is a coloured-circle emoji prefixed to the label —
 * GtkPopoverMenuBar renders it in colour via the emoji font.
 * (g_menu_item_set_icon is NOT used: a GIcon on a popover-menu item
 * crashes GTK's menu renderer with a GdkPixbuf/GdkPaintable type
 * mismatch. i18n_translate_menu preserves the leading bullet.)
 *
 * The item's TITLE is deliberately left alone — it belongs to the
 * localizer. The previous code assigned hard-coded English here
 * ("Update Available (v%s)"), which is not a catalog key, so a
 * translated menu silently reverted to English. */
/* The updates section is the i18n LIVE model (i18n_menu_set_live_model):
 * translated copies link it SHARED, so rebuilding it here updates the
 * DISPLAYED menu in place — GTK replaces just this section inside any
 * open popover WITHOUT destroying its surface. The old idiom pushed a
 * whole fresh menubar model per badge tick, which destroys OPEN
 * popovers under the pointer (the startup-click crash class); it also
 * means items here must arrive PRE-translated, and get re-labelled on
 * every full push so a language switch reaches them. */
static NppUpdateStatus s_badge_status = (NppUpdateStatus)-1;

static void rebuild_updates_section(void)
{
    if (!g_updates_section) return;
    const char *dot = (s_badge_status == NPP_UPDATE_AVAILABLE)  ? "🟡 "
                    : (s_badge_status == NPP_UPDATE_UP_TO_DATE) ? "🟢 "
                    : (s_badge_status == NPP_UPDATE_FAILED)     ? "🔴 "
                    :                                             "";
    char *lbl = g_strconcat(dot, i18n_translate("Check for Updates…"), NULL);
    g_menu_remove_all(g_updates_section);
    g_menu_append(g_updates_section, lbl, "app.check-updates");
    g_menu_append(g_updates_section,
                  i18n_translate("Install Command Line Tools…"),
                  "app.install-cli");
    g_free(lbl);
}

static void set_update_badge(NppUpdateStatus st) {
    if (!g_updates_section) return;
    if (st == s_badge_status) return;   /* unchanged — no churn at all */
    s_badge_status = st;
    rebuild_updates_section();          /* in place; NO model swap */
}

/* ── GAP-107 — the update card is the ONLY surface (no modal alerts) ── */

static void update_card_primary(gpointer u);

static void update_card_dismissed(gboolean never_remind, gpointer u) {
    NppUpdateCardStyle style = (NppUpdateCardStyle)GPOINTER_TO_INT(u);
    /* Only the update-available card carries a verdict. Dismissing an
     * "up to date" or a failure card must never mark a version seen —
     * that would silence a release the user has not actually been
     * shown. */
    if (style == NPP_CARD_UPDATE_AVAILABLE) {
        /* "Never remind me again" turns the automatic flow off entirely
         * (reversible in Preferences ▸ General ▸ Updates); a plain Close
         * silences only THIS version, so the next release speaks up. */
        if (never_remind) updatecheck_disable_auto();
        else              updatecheck_mark_seen();
    }
    set_update_badge(updatecheck_status());
}

static void present_update_card(gboolean forced) {
    GtkWidget *host = editor_card_host();
    if (!host) return;
    NppUpdateStatus st = updatecheck_status();
    if (!forced && !updatecheck_should_present_card()) return;

    NppUpdateCardStyle style;
    char *title, *message;
    switch (st) {
    case NPP_UPDATE_AVAILABLE:
        style   = NPP_CARD_UPDATE_AVAILABLE;
        title   = g_strdup_printf("Nextpad++ v%s %s",
                      updatecheck_latest_version(),
                      i18n_translate("is available"));
        message = g_strdup_printf("%s v%s", i18n_translate("You're running"),
                      updatecheck_current_version());
        break;
    case NPP_UPDATE_FAILED:
        style   = NPP_CARD_FAILED;
        title   = g_strdup(i18n_translate("Unable to Check for Updates"));
        message = g_strdup(updatecheck_failure_message()
                      ? updatecheck_failure_message()
                      : i18n_translate("No response from server."));
        break;
    default:
        style   = NPP_CARD_UP_TO_DATE;
        title   = g_strdup(i18n_translate("You're Up to Date"));
        message = g_strdup_printf("Nextpad++ %s %s",
                      updatecheck_current_version(),
                      i18n_translate("is the latest version."));
        break;
    }
    updatecard_show(host, style, title, message,
                    update_card_dismissed, update_card_primary,
                    GINT_TO_POINTER(style));
    g_free(title);
    g_free(message);
}

static void update_flow_done(gpointer u) {
    gboolean forced = GPOINTER_TO_INT(u);
    set_update_badge(updatecheck_status());
    present_update_card(forced);
}

static void update_card_primary(gpointer u) {
    NppUpdateCardStyle style = (NppUpdateCardStyle)GPOINTER_TO_INT(u);
    if (style == NPP_CARD_FAILED) {
        /* Try Again — same path as the menu command. */
        updatecheck_run(update_flow_done, GINT_TO_POINTER(TRUE));
        return;
    }
    if (g_window)
        gtk_show_uri_on_window(GTK_WINDOW(g_window),
                               updatecheck_download_url(),
                               GDK_CURRENT_TIME, NULL);
}

/* Launch / activation path: paint the indicator from cache first
 * (instant and offline-safe), then refresh over the network at most
 * once a day. */
static void run_automatic_update_flow(void) {
    set_update_badge(updatecheck_status());
    present_update_card(FALSE);
    if (!updatecheck_is_due()) return;
    updatecheck_run(update_flow_done, GINT_TO_POINTER(FALSE));
}

static void action_check_updates(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* The menu command always hits the network and always answers —
     * bypassing the daily throttle, the opt-out and the per-version
     * dismissal. Every outcome is reported in the card. */
    updatecheck_run(update_flow_done, GINT_TO_POINTER(TRUE));
}

/* Silent startup check (macOS _runAutomaticUpdateFlow) — runs once,
 * regardless of how many times it is scheduled. */
static gboolean startup_update_check(gpointer d) {
    (void)d;
    static gboolean done = FALSE;
    if (done) return G_SOURCE_REMOVE;
    done = TRUE;
    run_automatic_update_flow();
    return G_SOURCE_REMOVE;
}

/* GAP-111 — single-quote a path for safe embedding in /bin/sh
 * (macOS _shellQuote). A path containing a quote, backtick, $ or
 * backslash produced a broken wrapper before. */
static char *sh_quote(const char *v)
{
    GString *q = g_string_new("'");
    for (const char *c = v; c && *c; c++) {
        if (*c == '\'') g_string_append(q, "'\\''");
        else            g_string_append_c(q, *c);
    }
    g_string_append_c(q, '\'');
    return g_string_free(q, FALSE);
}

/* Which binary should the wrapper point at? The running one is the
 * obvious answer but the wrong one for a developer build: baking
 * .../build-release/Nextpad++ into ~/.local/bin means the command dies
 * the moment that tree is rebuilt elsewhere or removed. Prefer an
 * installed Nextpad++ on PATH; fall back to the running binary. */
static char *cli_target_binary(char **why_out)
{
    char *onpath = g_find_program_in_path("Nextpad++");
    if (onpath) {
        if (why_out) *why_out = g_strdup("the installed Nextpad++ on your PATH");
        return onpath;
    }
    GError *err = NULL;
    char *exe = g_file_read_link("/proc/self/exe", &err);
    if (err) g_error_free(err);
    /* A binary replaced while running reads back as "<path> (deleted)";
     * writing that into the wrapper would guarantee a broken command. */
    if (exe && g_str_has_suffix(exe, " (deleted)")) {
        g_free(exe);
        return NULL;
    }
    if (exe && why_out)
        *why_out = g_strdup("the running Nextpad++ (a build tree — re-run "
                            "this item after installing the package)");
    return exe;
}

/* GAP-189 (macOS 4c893a8, TUI T4.3) — the npp terminal editor shipped
 * beside the GUI binary (deb/rpm/Arch install both into the same bindir),
 * or NULL when this build carries none (a GUI-only build tree — degrade
 * gracefully, macOS parity). Unlike nextpad++, npp is installed as a
 * DIRECT symlink: a real terminal binary must own the tty, and a symlink
 * stays current across app updates. */
static char *npp_helper_path(void)
{
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (!exe) return NULL;
    char *dir = g_path_get_dirname(exe);
    g_free(exe);
    /* Package layout first (bindir sibling), then the build-tree layout
     * (<builddir>/tui/npp — NPP_BUILD_TUI on, e.g. a release-shaped
     * build-release, macOS T4.3's NPP_EMBED_TUI-in-cache analogue). */
    static const char *const rel[] = { "npp", "tui/npp" };
    for (gsize i = 0; i < G_N_ELEMENTS(rel); i++) {
        char *cand = g_build_filename(dir, rel[i], NULL);
        if (g_file_test(cand, G_FILE_TEST_IS_EXECUTABLE)) {
            g_free(dir);
            return cand;
        }
        g_free(cand);
    }
    g_free(dir);
    return NULL;
}

static void action_install_cli(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GError *err = NULL;
    char *why = NULL;
    char *exe = cli_target_binary(&why);
    if (!exe) {
        npp_info_dialog("Installation Failed",
            "Could not locate the Nextpad++ executable. If the application "
            "was rebuilt or replaced while running, restart it and try again.");
        g_free(why);
        return;
    }
    char *bindir = g_build_filename(g_get_home_dir(), ".local", "bin", NULL);
    gboolean bindir_existed = g_file_test(bindir, G_FILE_TEST_IS_DIR);
    g_mkdir_with_parents(bindir, 0755);
    char *target = g_build_filename(bindir, "nextpad++", NULL);

    /* Wrapper script (mirrors macOS _makeCLIScriptForApp). Option flags
     * are routed through a fresh instance: they are consumed at startup
     * and cannot be delivered to an already-running window, so without
     * this `nextpad++ -n42 file` would silently open at line 1 — the
     * same reason macOS re-launches via `open --args`. */
    char *qexe = sh_quote(exe);
    char *script = g_strdup_printf(
        "#!/bin/sh\n"
        "# nextpad++ — CLI wrapper for Nextpad++ (Linux).\n"
        "# Auto-generated; re-run Help > Install Command Line Tools…\n"
        "# if the application is moved.\n"
        "APP=%s\n"
        "# Files go to the running instance; option flags only take effect\n"
        "# at startup, so a command carrying flags gets its own instance.\n"
        "for a in \"$@\"; do\n"
        "  case \"$a\" in -*) exec \"$APP\" -multiInst \"$@\" ;; esac\n"
        "done\n"
        "exec \"$APP\" \"$@\"\n", qexe);
    g_free(qexe);

    char *existing = NULL;
    g_file_get_contents(target, &existing, NULL, NULL);
    /* "Already installed" must also mean "still works": an identical but
     * non-executable wrapper, or one pointing at a binary that no longer
     * exists, used to be reported as installed. */
    gboolean same       = (existing && g_strcmp0(existing, script) == 0);
    gboolean executable = g_file_test(target, G_FILE_TEST_IS_EXECUTABLE);
    g_free(existing);

    /* GAP-189 — v1.1.1 installs BOTH commands in one action: the
     * nextpad++ GUI wrapper and, when this build ships it, the npp
     * terminal editor. An npp already reachable on PATH (the packaged
     * layout: /usr/bin/npp beside the GUI) needs nothing; otherwise a
     * helper beside the GUI binary gets a direct symlink here. A
     * GUI-only build installs just nextpad++ — every dialog names what
     * was actually installed. PATH exposure stays opt-in: only this
     * menu item ever writes there. */
    char *npp_on_path = g_find_program_in_path("npp");
    char *npp_helper  = npp_on_path ? NULL : npp_helper_path();
    gboolean with_npp = (npp_on_path != NULL) || (npp_helper != NULL);
    char *npp_link    = g_build_filename(bindir, "npp", NULL);
    gboolean npp_current = TRUE;   /* nothing to do unless a helper needs linking */
    if (npp_helper) {
        char *dest = g_file_read_link(npp_link, NULL);
        npp_current = (dest && g_strcmp0(dest, npp_helper) == 0);
        g_free(dest);
    }
    gboolean already = same && executable && npp_current;

    gboolean on_path = FALSE;
    const char *pe = g_getenv("PATH");
    if (pe) {
        char **dirs = g_strsplit(pe, ":", -1);
        for (int i = 0; dirs[i]; i++)
            if (g_strcmp0(dirs[i], bindir) == 0) on_path = TRUE;
        g_strfreev(dirs);
    }
    /* Ubuntu's ~/.profile puts ~/.local/bin on PATH, but only when the
     * directory already existed at login — so a first install needs a
     * re-login, which the old text never said. */
    const char *path_note =
        on_path ? ""
        : (!bindir_existed
           ? "\n\nNote: ~/.local/bin was just created. On Ubuntu it joins "
             "your PATH automatically, but only after you log out and back "
             "in."
           : "\n\nNote: ~/.local/bin is not on your PATH — add it to run "
             "'nextpad++' from any terminal.");

    /* Usage blurb mentions npp only when this install actually covers it
     * (macOS _cliUsageText). */
    const char *usage = with_npp
        ? "Usage:  nextpad++ file.txt      (opens in the app)\n"
          "        npp file.txt            (terminal editor — works over SSH too)"
        : "Usage:  nextpad++ file.txt\n        nextpad++ -n42 main.cpp";
    const char *names = with_npp ? "'nextpad++' and 'npp' commands"
                                 : "'nextpad++' command";

    char npp_note[512] = "";
    if (npp_helper && !npp_current) {
        /* Create/replace bindir/npp → helper. Remove first so this works
         * as an upgrade over a stale link or a plain file. */
        g_unlink(npp_link);
        if (symlink(npp_helper, npp_link) == 0)
            g_snprintf(npp_note, sizeof npp_note,
                       "\n\nnpp installed at:\n%s → %s", npp_link, npp_helper);
        else
            g_snprintf(npp_note, sizeof npp_note,
                       "\n\nnpp could NOT be linked at %s: %s",
                       npp_link, g_strerror(errno));
    } else if (npp_on_path) {
        g_snprintf(npp_note, sizeof npp_note,
                   "\n\nnpp is already available at:\n%s", npp_on_path);
    }

    char detail[1400];
    if (already) {
        snprintf(detail, sizeof detail,
            "The %s are already installed.\n\nnextpad++ at:\n%s\n\n"
            "It points at %s.%s\n\n%s%s",
            names, target, why ? why : "", npp_note, usage, path_note);
        npp_info_dialog("Already Installed", detail);
    } else if (g_file_set_contents(target, script, -1, &err)) {
        chmod(target, 0755);
        snprintf(detail, sizeof detail,
            "Installed the %s.\n\nnextpad++ at:\n%s\n\nIt points at "
            "%s.%s\n\n%s%s",
            names, target, why ? why : "", npp_note, usage, path_note);
        npp_info_dialog(with_npp ? "Command Line Tools Installed"
                                 : "Command Line Tool Installed", detail);
    } else {
        npp_info_dialog("Installation Failed",
            err ? err->message : "Could not write the wrapper script.");
        if (err) g_error_free(err);
    }
    g_free(exe); g_free(why); g_free(bindir); g_free(target); g_free(script);
    g_free(npp_on_path); g_free(npp_helper); g_free(npp_link);
}


/* GAP-110 — Debug Info, mirroring the macOS report (9 sections). This
 * used to print 6 lines, one of which was wrong: it reported
 * g_get_user_config_dir() (~/.config) as "Config dir" while the port
 * actually stores everything under npp_local_dir()
 * ($XDG_DATA_HOME/nextpad++) — the one path a user would paste into a
 * bug report pointed at the wrong directory. */

/* First matching line of a key=value-ish file (e.g. /etc/os-release,
 * /proc/cpuinfo). Caller frees; NULL when absent. */
static char *dbg_probe_file(const char *path, const char *key, char sep)
{
    char *data = NULL;
    if (!g_file_get_contents(path, &data, NULL, NULL)) return NULL;
    char *found = NULL;
    gchar **lines = g_strsplit(data, "\n", -1);
    for (int i = 0; lines[i] && !found; i++) {
        if (!g_str_has_prefix(lines[i], key)) continue;
        const char *v = strchr(lines[i], sep);
        if (!v) continue;
        gchar *t = g_strstrip(g_strdup(v + 1));
        size_t n = strlen(t);
        if (n >= 2 && t[0] == '"' && t[n - 1] == '"') {
            found = g_strndup(t + 1, n - 2);
            g_free(t);
        } else {
            found = t;
        }
    }
    g_strfreev(lines);
    g_free(data);
    return found;
}

/* Whole-file value (sysfs / device-tree). Those are NUL-terminated and
 * sometimes NUL-padded, so take up to the first NUL and trim. */
static char *dbg_read_trimmed(const char *path)
{
    char *data = NULL; gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, NULL)) return NULL;
    gsize n = strnlen(data, len);
    char *out = g_strstrip(g_strndup(data, n));
    g_free(data);
    if (!*out || !g_utf8_validate(out, -1, NULL)) { g_free(out); return NULL; }
    return out;
}

static void dbg_file_line(GString *s, const char *label, const char *path)
{
    GStatBuf st;
    if (path && g_stat(path, &st) == 0)
        g_string_append_printf(s, "  %-22s %" G_GINT64_FORMAT " bytes\n",
                               label, (gint64)st.st_size);
    else
        g_string_append_printf(s, "  %-22s (not found)\n", label);
}

static int dbg_count_dir(const char *dir)
{
    GDir *d = dir ? g_dir_open(dir, 0, NULL) : NULL;
    if (!d) return -1;
    int n = 0;
    while (g_dir_read_name(d)) n++;
    g_dir_close(d);
    return n;
}

static char *build_debug_info(void)
{
    GString *s = g_string_new(NULL);
    NppDoc *doc = editor_current_doc();
    GtkWidget *sci = current_sci();

    /* ── App ────────────────────────────────────────────────────── */
#if defined(__aarch64__)
    const char *arch = "ARM 64-bit";
#elif defined(__x86_64__)
    const char *arch = "x86 64-bit";
#else
    const char *arch = "unknown arch";
#endif
    g_string_append_printf(s, "%s v%s   (%s)\n", APP_NAME, APP_VERSION, arch);
    g_string_append_printf(s, "Build time: %s - %s\n", __DATE__, __TIME__);
#if defined(__clang__)
    g_string_append_printf(s, "Built with: Clang %d.%d.%d\n",
        __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(__GNUC__)
    g_string_append_printf(s, "Built with: GCC %d.%d.%d\n",
        __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#endif
#ifdef __STDC_VERSION__
    g_string_append_printf(s, "C Standard: %ld\n", (long)__STDC_VERSION__);
#endif
    g_string_append_printf(s, "GTK:        %d.%d.%d (built %d.%d.%d)\n",
        gtk_get_major_version(), gtk_get_minor_version(), gtk_get_micro_version(),
        GTK_MAJOR_VERSION, GTK_MINOR_VERSION, GTK_MICRO_VERSION);
    g_string_append_printf(s, "GLib:       %d.%d.%d (built %d.%d.%d)\n",
        glib_major_version, glib_minor_version, glib_micro_version,
        GLIB_MAJOR_VERSION, GLIB_MINOR_VERSION, GLIB_MICRO_VERSION);
    g_string_append_printf(s, "Application ID: %s\n",
        g_app ? g_application_get_application_id(G_APPLICATION(g_app)) : "(none)");
    {
        char *exe = g_file_read_link("/proc/self/exe", NULL);
        g_string_append_printf(s, "Path:       %s\n", exe ? exe : "(unknown)");
        g_free(exe);
    }
    g_string_append_printf(s, "Resources:  %s\n", npp_bundle_dir());
    {
        gchar *cfg = npp_local_dir();
        g_string_append_printf(s, "Config Dir: %s\n", cfg);
        g_free(cfg);
    }

    /* ── Runtime ────────────────────────────────────────────────── */
    g_string_append_printf(s, "\nProcess ID: %d\n", (int)getpid());
    g_string_append_printf(s, "Admin mode: %s\n", geteuid() == 0 ? "ON" : "OFF");
    g_string_append_printf(s, "Sandbox:    %s\n",
        g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS) ? "Flatpak"
        : g_getenv("SNAP") ? "Snap" : "OFF");
    {
        GtkNative *nat = g_window ? GTK_NATIVE(g_window) : NULL;
        GskRenderer *r = nat ? gtk_native_get_renderer(nat) : NULL;
        g_string_append_printf(s, "Renderer:   %s\n",
            r ? G_OBJECT_TYPE_NAME(r) : "(none)");
    }
    g_string_append_printf(s, "Display:    %s\n",
        g_getenv("WAYLAND_DISPLAY") ? "Wayland" :
        g_getenv("DISPLAY")         ? "X11"     : "(none)");

    /* ── Settings ───────────────────────────────────────────────── */
    g_string_append(s, "\n── Settings ──\n");
    g_string_append_printf(s, "  Periodic Backup:       %s\n", g_prefs.backup_enabled ? "ON" : "OFF");
    g_string_append_printf(s, "  Auto-Indent:           %s\n", g_prefs.auto_indent ? "ON" : "OFF");
    g_string_append_printf(s, "  Show Line Numbers:     %s\n", g_prefs.show_line_numbers ? "ON" : "OFF");
    g_string_append_printf(s, "  Tab Width:             %d\n", g_prefs.tab_width);
    g_string_append_printf(s, "  Use Tabs:              %s\n", g_prefs.use_tabs ? "ON" : "OFF");
    g_string_append_printf(s, "  Highlight Cur. Line:   %s\n", g_prefs.highlight_current_line ? "ON" : "OFF");
    g_string_append_printf(s, "  Zoom Level:            %d\n", g_prefs.zoom_level);
    g_string_append_printf(s, "  EOL Type:              %s\n",
        g_prefs.default_eol == 0 ? "CRLF" : g_prefs.default_eol == 1 ? "CR" : "LF");
    g_string_append_printf(s, "  Default Encoding:      %s\n", g_prefs.default_encoding);
    g_string_append_printf(s, "  Theme Preset:          %s\n", g_prefs.theme_preset);
    g_string_append_printf(s, "  Auto-Complete:         %s\n", g_prefs.autocomplete_enabled ? "ON" : "OFF");
    g_string_append_printf(s, "  Auto-Complete Min:     %d\n", g_prefs.autocomplete_min_chars);
    g_string_append_printf(s, "  Auto Update Check:     %s\n", g_prefs.auto_check_updates ? "ON" : "OFF");

    /* ── Appearance ─────────────────────────────────────────────── */
    g_string_append(s, "\n── Appearance ──\n");
    g_string_append_printf(s, "  Dark Mode:             %s\n", theme_effective_dark() ? "ON" : "OFF");
    {
        char *tn = NULL;
        g_object_get(gtk_settings_get_default(), "gtk-theme-name", &tn, NULL);
        g_string_append_printf(s, "  GTK Theme:             %s\n", tn ? tn : "(unknown)");
        g_free(tn);
    }

    /* ── Display ────────────────────────────────────────────────── */
    g_string_append(s, "\n── Display Info ──\n");
    {
        GdkDisplay *dpy = gdk_display_get_default();
        GListModel *mons = dpy ? gdk_display_get_monitors(dpy) : NULL;
        guint n = mons ? g_list_model_get_n_items(mons) : 0;
        g_string_append_printf(s, "  Monitors: %u\n", n);
        for (guint i = 0; i < n; i++) {
            GdkMonitor *m = g_list_model_get_item(mons, i);
            GdkRectangle g;
            gdk_monitor_get_geometry(m, &g);
            const char *mk = gdk_monitor_get_manufacturer(m);
            const char *md = gdk_monitor_get_model(m);
            char *who = (mk && md) ? g_strdup_printf("%s %s", mk, md)
                      : g_strdup(md ? md : (mk ? mk : "(monitor)"));
            int hz = gdk_monitor_get_refresh_rate(m) / 1000;
            g_string_append_printf(s,
                "    [%u] %s — %dx%d at (%d,%d), scale %d", i, who,
                g.width, g.height, g.x, g.y,
                gdk_monitor_get_scale_factor(m));
            if (hz > 0) g_string_append_printf(s, ", %d Hz", hz);
            g_string_append_c(s, '\n');
            g_free(who);
            g_object_unref(m);
        }
    }

    /* ── Window ─────────────────────────────────────────────────── */
    g_string_append(s, "\n── Window Info ──\n");
    if (g_window) {
        g_string_append_printf(s, "  Size:                  %dx%d\n",
            gtk_widget_get_width(GTK_WIDGET(g_window)),
            gtk_widget_get_height(GTK_WIDGET(g_window)));
        g_string_append_printf(s, "  Maximized:             %s\n",
            gtk_window_is_maximized(GTK_WINDOW(g_window)) ? "YES" : "NO");
    }
    g_string_append_printf(s, "  Status bar visible:    %s\n", g_prefs.show_status_bar ? "YES" : "NO");
    g_string_append_printf(s, "  Tab bar visible:       %s\n", g_prefs.hide_tab_bar ? "NO" : "YES");
    g_string_append_printf(s, "  Open tabs:             %d\n", editor_page_count());

    /* ── Current editor ─────────────────────────────────────────── */
    g_string_append(s, "\n── Current Editor ──\n");
    if (doc) {
        g_string_append_printf(s, "  File:                  %s\n",
            doc->filepath ? doc->filepath : "(untitled)");
        g_string_append_printf(s, "  Language:              %s\n",
            doc->language ? doc->language : "Plain Text");
        g_string_append_printf(s, "  Encoding:              %s%s\n",
            doc->encoding ? doc->encoding : "UTF-8", doc->has_bom ? " (BOM)" : "");
        g_string_append_printf(s, "  Modified:              %s\n", doc->modified ? "YES" : "NO");
        g_string_append_printf(s, "  Read-Only:             %s\n", doc->user_readonly ? "YES" : "NO");
        g_string_append_printf(s, "  Word Wrap:             %s\n", doc->word_wrap ? "ON" : "OFF");
        g_string_append_printf(s, "  Monitoring:            %s\n", doc->monitoring ? "ON" : "OFF");
        if (sci) {
            ScintillaObject *o = SCINTILLA(sci);
            long len   = (long)scintilla_send_message(o, SCI_GETLENGTH, 0, 0);
            long lines = (long)scintilla_send_message(o, SCI_GETLINECOUNT, 0, 0);
            long pos   = (long)scintilla_send_message(o, SCI_GETCURRENTPOS, 0, 0);
            long ln    = (long)scintilla_send_message(o, SCI_LINEFROMPOSITION, (uptr_t)pos, 0);
            long col   = (long)scintilla_send_message(o, SCI_GETCOLUMN, (uptr_t)pos, 0);
            long eol   = (long)scintilla_send_message(o, SCI_GETEOLMODE, 0, 0);
            g_string_append_printf(s, "  Document length:       %ld bytes\n", len);
            g_string_append_printf(s, "  Line count:            %ld\n", lines);
            g_string_append_printf(s, "  Caret:                 Ln %ld, Col %ld\n", ln + 1, col + 1);
            g_string_append_printf(s, "  EOL:                   %s\n",
                eol == 0 ? "CRLF" : eol == 1 ? "CR" : "LF");
            g_string_append_printf(s, "  Zoom:                  %ld\n",
                (long)scintilla_send_message(o, SCI_GETZOOM, 0, 0));
            g_string_append_printf(s, "  Lexer ID:              %ld\n",
                (long)scintilla_send_message(o, SCI_GETLEXER, 0, 0));
            g_string_append_printf(s, "  Undo available:        %s\n",
                scintilla_send_message(o, SCI_CANUNDO, 0, 0) ? "yes" : "none");
        }
    } else {
        g_string_append(s, "  (no document open)\n");
    }

    /* ── OS & hardware ──────────────────────────────────────────── */
    g_string_append(s, "\n── OS & Hardware ──\n");
    {
        char *pretty = dbg_probe_file("/etc/os-release", "PRETTY_NAME", '=');
        g_string_append_printf(s, "  OS:                    %s\n",
            pretty ? pretty : "(unknown)");
        g_free(pretty);
        struct utsname un;
        if (uname(&un) == 0) {
            g_string_append_printf(s, "  Kernel:                %s %s\n", un.sysname, un.release);
            g_string_append_printf(s, "  Machine:               %s\n", un.machine);
        }
        char *model = dbg_read_trimmed("/sys/devices/virtual/dmi/id/product_name");
        if (!model) model = dbg_read_trimmed("/proc/device-tree/model");
        /* x86 exposes "model name"; ARM usually has none — fall back to
         * the SoC lines, and omit the row entirely rather than print
         * something meaningless. */
        char *cpu = dbg_probe_file("/proc/cpuinfo", "model name", ':');
        if (!cpu) cpu = dbg_probe_file("/proc/cpuinfo", "Hardware", ':');
        if (!cpu) cpu = dbg_probe_file("/proc/cpuinfo", "Processor", ':');
        /* Deliberately no "CPU implementer" fallback: it yields a raw
         * code like 0x61, which is less useful than omitting the row —
         * the Machine line above already gives the architecture. */
        if (model) { g_string_append_printf(s, "  Hardware Model:        %s\n", model); g_free(model); }
        if (cpu)   { g_string_append_printf(s, "  CPU:                   %s\n", cpu);   g_free(cpu); }
        g_string_append_printf(s, "  CPU Cores:             %u logical\n",
                               g_get_num_processors());
        long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
        if (pages > 0 && psz > 0)
            g_string_append_printf(s, "  Memory:                %.1f GB\n",
                (double)pages * (double)psz / (1024.0 * 1024.0 * 1024.0));
        g_string_append_printf(s, "  Page Size:             %ld bytes\n", psz);
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0)   /* Linux reports kilobytes */
            g_string_append_printf(s, "  Process Max RSS:       %.1f MB\n",
                                   (double)ru.ru_maxrss / 1024.0);
    }

    /* ── Locale ─────────────────────────────────────────────────── */
    g_string_append(s, "\n── Locale & Encoding ──\n");
    {
        const char *loc = setlocale(LC_ALL, NULL);
        const char * const *langs = g_get_language_names();
        const char *charset = NULL;
        g_get_charset(&charset);
        g_string_append_printf(s, "  Locale:                %s\n", loc ? loc : "(unset)");
        g_string_append_printf(s, "  Language:              %s\n",
                               langs && langs[0] ? langs[0] : "(unset)");
        g_string_append_printf(s, "  System Encoding:       %s\n",
                               charset ? charset : "(unknown)");
    }

    /* ── Plugins ────────────────────────────────────────────────── */
    g_string_append(s, "\n── Plugins ──\n");
    {
        int n = plugin_count();
        for (int i = 0; i < n; i++) {
            const char *nm = plugin_name_at(i);
            if (!nm) continue;
            gchar *rel = g_strdup_printf("%s/%s.so", nm, nm);
            gchar *so  = npp_local_file("plugins", rel);
            GStatBuf st;
            if (so && g_stat(so, &st) == 0) {
                GDateTime *dt = g_date_time_new_from_unix_local((gint64)st.st_mtime);
                char *when = g_date_time_format(dt, "%Y-%m-%d %H:%M");
                g_string_append_printf(s, "  %-22s %" G_GINT64_FORMAT " KB   %s\n",
                    nm, (gint64)st.st_size / 1024, when);
                g_free(when); g_date_time_unref(dt);
            } else {
                g_string_append_printf(s, "  %-22s (binary not found)\n", nm);
            }
            g_free(rel); g_free(so);
        }
        if (n == 0) g_string_append(s, "  (none installed)\n");
        g_string_append_printf(s, "  Total: %d plugin(s)\n", n);
    }

    /* ── Config files ───────────────────────────────────────────── */
    g_string_append(s, "\n── Config Files ──\n");
    {
        gchar *f;
        f = npp_local_file(NULL, "config.xml");   dbg_file_line(s, "config.xml", f);   g_free(f);
        f = npp_local_file(NULL, "session.xml");  dbg_file_line(s, "session.xml", f);  g_free(f);
        f = npp_local_file(NULL, "macros.xml");   dbg_file_line(s, "macros.xml", f);   g_free(f);
        gchar *bk = npp_backup_dir();
        int nb = dbg_count_dir(bk);
        if (nb < 0) g_string_append_printf(s, "  %-22s (not found)\n", "backup/ files:");
        else        g_string_append_printf(s, "  %-22s %d\n", "backup/ files:", nb);
        g_free(bk);
        gchar *udl = npp_user_subdir("userDefineLangs");
        int nu = dbg_count_dir(udl);
        if (nu < 0) g_string_append_printf(s, "  %-22s (not found)\n", "userDefineLangs/ files:");
        else        g_string_append_printf(s, "  %-22s %d\n", "userDefineLangs/ files:", nu);
        g_free(udl);
    }
    return g_string_free(s, FALSE);
}

static void action_debug_info(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    char *body = build_debug_info();
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        i18n_translate("Debug Info"),
        g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
        i18n_translate("_Copy to Clipboard"), 1,
        i18n_translate("_Close"), GTK_RESPONSE_CLOSE, NULL);
    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 10);
    GtkWidget *tv = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), body, -1);
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sw), 600);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 420);
    gtk_container_add(GTK_CONTAINER(sw), tv);
    gtk_container_add(GTK_CONTAINER(ca), sw);
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == 1)
        npp_clipboard_set_text(body);
    gtk_widget_destroy(dlg);
    g_free(body);
}


static void action_insert_blank_below(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_LINEEND, 0, 0);
    sci_send(SCI_NEWLINE, 0, 0);
}

static void copy_to_clipboard(const char *text) {
    if (text) npp_clipboard_set_text(text);
}
static void action_copy_full_path(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc(); if (d && d->filepath) copy_to_clipboard(d->filepath);
}
static void action_copy_file_name(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc(); if (!d || !d->filepath) return;
    char *b = g_path_get_basename(d->filepath); copy_to_clipboard(b); g_free(b);
}
static void action_copy_dir_path(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc(); if (!d || !d->filepath) return;
    char *dir = g_path_get_dirname(d->filepath); copy_to_clipboard(dir); g_free(dir);
}
static void action_copy_all_names(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GString *out = g_string_new(NULL);
    int n = editor_page_count();
    for (int i = 0; i < n; i++) {
        NppDoc *d = editor_doc_at(i); if (!d) continue;
        if (d->filepath) { char *b = g_path_get_basename(d->filepath);
                           g_string_append_printf(out, "%s\n", b); g_free(b); }
        else g_string_append_printf(out, "new %d\n", d->new_index);
    }
    copy_to_clipboard(out->str); g_string_free(out, TRUE);
}
static void action_copy_all_paths(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GString *out = g_string_new(NULL);
    int n = editor_page_count();
    for (int i = 0; i < n; i++) {
        NppDoc *d = editor_doc_at(i);
        if (d && d->filepath) g_string_append_printf(out, "%s\n", d->filepath);
    }
    copy_to_clipboard(out->str); g_string_free(out, TRUE);
}

static void action_indent(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_TAB, 0, 0);
}
static void action_unindent(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_BACKTAB, 0, 0);
}

static char *get_sel_or_doc(gsize *outlen, gboolean *whole_doc) {
    GtkWidget *sci = current_sci();
    if (!sci) { *outlen = 0; if(whole_doc)*whole_doc=TRUE; return g_strdup(""); }
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND, 0, 0);
    if (a == b) {
        sptr_t len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
        char *buf = g_malloc((gsize)len + 1);
        struct Sci_TextRangeFull tr = {{0, len}, buf};
        scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
        *outlen = (gsize)len; if (whole_doc) *whole_doc = TRUE;
        return buf;
    }
    if (a > b) { sptr_t t = a; a = b; b = t; }
    sptr_t len = b - a;
    char *buf = g_malloc((gsize)len + 1);
    struct Sci_TextRangeFull tr = {{a, b}, buf};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    *outlen = (gsize)len; if (whole_doc) *whole_doc = FALSE;
    return buf;
}
static void put_back(const char *text, gboolean whole_doc) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    if (whole_doc) scintilla_send_message(SCINTILLA(sci), SCI_SETTEXT, 0, (sptr_t)text);
    else           scintilla_send_message(SCINTILLA(sci), SCI_REPLACESEL, 0, (sptr_t)text);
}

static void action_case_upper(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_UPPERCASE, 0, 0);
}
static void action_case_lower(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_LOWERCASE, 0, 0);
}
typedef int (*case_fn)(gunichar, gunichar);
static void apply_case(case_fn fn) {
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    GString *out = g_string_sized_new(len);
    gunichar prev = ' ';
    const gchar *p = buf;
    while (p && *p) {
        gunichar c = g_utf8_get_char(p);
        gunichar nc = (gunichar)fn(c, prev);
        g_string_append_unichar(out, nc);
        prev = c;
        p = g_utf8_next_char(p);
    }
    put_back(out->str, wd);
    g_string_free(out, TRUE); g_free(buf);
}
static int cf_proper_force(gunichar c, gunichar prev) {
    return !g_unichar_isalnum(prev) ? (int)g_unichar_toupper(c) : (int)g_unichar_tolower(c);
}
static int cf_proper_blend(gunichar c, gunichar prev) {
    return !g_unichar_isalnum(prev) ? (int)g_unichar_toupper(c) : (int)c;
}
static int cf_sentence_force(gunichar c, gunichar prev) {
    gboolean ss = (prev == '.' || prev == '!' || prev == '?' || prev == '\n');
    return ss ? (int)g_unichar_toupper(c) : (int)g_unichar_tolower(c);
}
static int cf_sentence_blend(gunichar c, gunichar prev) {
    gboolean ss = (prev == '.' || prev == '!' || prev == '?' || prev == '\n');
    return ss ? (int)g_unichar_toupper(c) : (int)c;
}
static int cf_invert(gunichar c, gunichar prev) {
    (void)prev;
    if (g_unichar_isupper(c)) return (int)g_unichar_tolower(c);
    if (g_unichar_islower(c)) return (int)g_unichar_toupper(c);
    return (int)c;
}
static int cf_random(gunichar c, gunichar prev) {
    (void)prev; if (!g_unichar_isalpha(c)) return (int)c;
    return (g_random_int() & 1) ? (int)g_unichar_toupper(c) : (int)g_unichar_tolower(c);
}
static void action_case_proper_force(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_proper_force);
}
static void action_case_proper_blend(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_proper_blend);
}
static void action_case_sentence_force(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_sentence_force);
}
static void action_case_sentence_blend(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_sentence_blend);
}
static void action_case_invert(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_invert);
}
static void action_case_random(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; apply_case(cf_random);
}

static void action_line_duplicate(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_LINEDUPLICATE, 0, 0);
}
static void action_line_delete(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_LINEDELETE, 0, 0);
}
static void action_line_move_up(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_MOVESELECTEDLINESUP, 0, 0);
}
static void action_line_move_down(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_MOVESELECTEDLINESDOWN, 0, 0);
}
static void action_line_split(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_LINESSPLIT, 0, 0);
}
static void action_line_join(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sci_send(SCI_LINESJOIN, 0, 0);
}

static int sort_cmp_asc(const void *a, const void *b) {
    return strcmp(*(const char **)a, *(const char **)b);
}
static int sort_cmp_desc(const void *a, const void *b) {
    return -strcmp(*(const char **)a, *(const char **)b);
}
static int sort_cmp_asc_ci(const void *a, const void *b) {
    return g_ascii_strcasecmp(*(const char **)a, *(const char **)b);
}
static int sort_cmp_len(const void *a, const void *b) {
    /* Character count, not byte count — multibyte UTF-8 lines must sort
     * by their visible length (matches Windows/macOS semantics). */
    return (int)g_utf8_strlen(*(const char **)a, -1)
         - (int)g_utf8_strlen(*(const char **)b, -1);
}
static void sort_with(int (*cmp)(const void *, const void *)) {
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    int n = 0; while (lines[n]) n++;
    int sortable = (n > 0 && lines[n - 1][0] == '\0') ? n - 1 : n;
    qsort(lines, sortable, sizeof(char *), cmp);
    char *joined = g_strjoinv("\n", lines);
    put_back(joined, wd);
    g_free(joined); g_strfreev(lines); g_free(buf);
}
static void action_sort_asc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sort_with(sort_cmp_asc);
}
static void action_sort_desc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sort_with(sort_cmp_desc);
}
static void action_sort_asc_ci(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sort_with(sort_cmp_asc_ci);
}
static void action_sort_by_length(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sort_with(sort_cmp_len);
}
/* Q-fix sort variants: by-length-desc, random, integer, decimal (8 items). */
static int sort_cmp_len_desc(const void *a, const void *b) {
    int la = (int)g_utf8_strlen(*(char *const *)a, -1);
    int lb = (int)g_utf8_strlen(*(char *const *)b, -1);
    return lb - la;
}
static void action_sort_by_length_desc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; sort_with(sort_cmp_len_desc);
}
static void action_sort_random(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    int n = 0; while (lines[n]) n++;
    int sortable = (n > 0 && lines[n - 1][0] == '\0') ? n - 1 : n;
    /* Fisher-Yates */
    for (int i = sortable - 1; i > 0; i--) {
        int j = g_random_int_range(0, i + 1);
        char *t = lines[i]; lines[i] = lines[j]; lines[j] = t;
    }
    char *joined = g_strjoinv("\n", lines);
    put_back(joined, wd);
    g_free(joined); g_strfreev(lines); g_free(buf);
}
static int sort_cmp_int_asc(const void *a, const void *b) {
    long la = strtol(*(char *const *)a, NULL, 10);
    long lb = strtol(*(char *const *)b, NULL, 10);
    return (la > lb) - (la < lb);
}
static int sort_cmp_int_desc(const void *a, const void *b) {
    return -sort_cmp_int_asc(a, b);
}
static int sort_cmp_double_asc_comma(const void *a, const void *b) {
    /* Treat comma as decimal separator. */
    char A[64], B[64];
    g_strlcpy(A, *(char *const *)a, sizeof(A));
    g_strlcpy(B, *(char *const *)b, sizeof(B));
    for (char *p = A; *p; p++) if (*p == ',') *p = '.';
    for (char *p = B; *p; p++) if (*p == ',') *p = '.';
    double da = g_ascii_strtod(A, NULL);
    double db = g_ascii_strtod(B, NULL);
    return (da > db) - (da < db);
}
static int sort_cmp_double_desc_comma(const void *a, const void *b) {
    return -sort_cmp_double_asc_comma(a, b);
}
static int sort_cmp_double_asc_dot(const void *a, const void *b) {
    double da = g_ascii_strtod(*(char *const *)a, NULL);
    double db = g_ascii_strtod(*(char *const *)b, NULL);
    return (da > db) - (da < db);
}
static int sort_cmp_double_desc_dot(const void *a, const void *b) {
    return -sort_cmp_double_asc_dot(a, b);
}
static void action_sort_int_asc(GSimpleAction *a, GVariant *p, gpointer u)        { (void)a;(void)p;(void)u; sort_with(sort_cmp_int_asc); }
static void action_sort_int_desc(GSimpleAction *a, GVariant *p, gpointer u)       { (void)a;(void)p;(void)u; sort_with(sort_cmp_int_desc); }
static void action_sort_dec_comma_asc(GSimpleAction *a, GVariant *p, gpointer u)  { (void)a;(void)p;(void)u; sort_with(sort_cmp_double_asc_comma); }
static void action_sort_dec_comma_desc(GSimpleAction *a, GVariant *p, gpointer u) { (void)a;(void)p;(void)u; sort_with(sort_cmp_double_desc_comma); }
static void action_sort_dec_dot_asc(GSimpleAction *a, GVariant *p, gpointer u)    { (void)a;(void)p;(void)u; sort_with(sort_cmp_double_asc_dot); }
static void action_sort_dec_dot_desc(GSimpleAction *a, GVariant *p, gpointer u)   { (void)a;(void)p;(void)u; sort_with(sort_cmp_double_desc_dot); }

/* Q-fix Remove Consecutive Duplicate Lines. */
static void action_remove_consec_dups(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    GString *out = g_string_new(NULL);
    const char *prev = NULL;
    gboolean first = TRUE;
    for (int i = 0; lines[i]; i++) {
        if (prev && strcmp(prev, lines[i]) == 0) continue;
        if (!first) g_string_append_c(out, '\n');
        g_string_append(out, lines[i]); first = FALSE;
        prev = lines[i];
    }
    put_back(out->str, wd);
    g_string_free(out, TRUE); g_strfreev(lines); g_free(buf);
}
static void action_lines_reverse(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    int n = 0; while (lines[n]) n++;
    int sortable = (n > 0 && lines[n - 1][0] == '\0') ? n - 1 : n;
    for (int i = 0, j = sortable - 1; i < j; i++, j--) {
        char *t = lines[i]; lines[i] = lines[j]; lines[j] = t;
    }
    char *joined = g_strjoinv("\n", lines);
    put_back(joined, wd);
    g_free(joined); g_strfreev(lines); g_free(buf);
}
static void action_remove_duplicates(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    GString *out = g_string_new(NULL);
    gboolean first = TRUE;
    for (int i = 0; lines[i]; i++) {
        if (!g_hash_table_contains(seen, lines[i])) {
            g_hash_table_add(seen, lines[i]);
            if (!first) g_string_append_c(out, '\n');
            g_string_append(out, lines[i]); first = FALSE;
        }
    }
    put_back(out->str, wd);
    g_hash_table_destroy(seen); g_string_free(out, TRUE);
    g_strfreev(lines); g_free(buf);
}

static const char *current_lang_comment_prefix(void) {
    GtkWidget *sci = current_sci(); if (!sci) return "// ";
    const char *lang = g_object_get_data(G_OBJECT(sci), "npp-lang");
    if (!lang) return "// ";
    if (!strcmp(lang, "python") || !strcmp(lang, "ruby") || !strcmp(lang, "bash") ||
        !strcmp(lang, "perl")   || !strcmp(lang, "yaml") || !strcmp(lang, "toml") ||
        !strcmp(lang, "ini")    || !strcmp(lang, "props")|| !strcmp(lang, "makefile")||
        !strcmp(lang, "r"))      return "# ";
    if (!strcmp(lang, "sql")  || !strcmp(lang, "lua")) return "-- ";
    if (!strcmp(lang, "asm")  || !strcmp(lang, "lisp")|| !strcmp(lang, "scheme")) return "; ";
    return "// ";
}
static void action_toggle_line_comment(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    const char *pfx = current_lang_comment_prefix();
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t l0 = scintilla_send_message(s, SCI_LINEFROMPOSITION,
                  scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0), 0);
    sptr_t l1 = scintilla_send_message(s, SCI_LINEFROMPOSITION,
                  scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0), 0);
    if (l1 < l0) { sptr_t t = l0; l0 = l1; l1 = t; }
    scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
    char trimmed[8]; g_strlcpy(trimmed, pfx, sizeof(trimmed));
    gsize pfx_len = strlen(trimmed);
    if (pfx_len > 0 && trimmed[pfx_len - 1] == ' ') trimmed[--pfx_len] = '\0';
    int do_uncomment = -1;
    for (sptr_t ln = l0; ln <= l1; ln++) {
        sptr_t pos = scintilla_send_message(s, SCI_POSITIONFROMLINE, ln, 0);
        sptr_t end = scintilla_send_message(s, SCI_GETLINEENDPOSITION, ln, 0);
        if (end - pos == 0) continue;
        char head[8] = {0};
        for (sptr_t i = 0; i < (sptr_t)sizeof(head) - 1 && pos + i < end; i++)
            head[i] = (char)scintilla_send_message(s, SCI_GETCHARAT, pos + i, 0);
        do_uncomment = (strncmp(head, trimmed, pfx_len) == 0) ? 1 : 0;
        break;
    }
    if (do_uncomment < 0) { scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0); return; }
    for (sptr_t ln = l0; ln <= l1; ln++) {
        sptr_t pos = scintilla_send_message(s, SCI_POSITIONFROMLINE, ln, 0);
        sptr_t end = scintilla_send_message(s, SCI_GETLINEENDPOSITION, ln, 0);
        if (end - pos == 0) continue;
        if (do_uncomment) {
            char head[8] = {0};
            for (sptr_t i = 0; i < (sptr_t)sizeof(head) - 1 && pos + i < end; i++)
                head[i] = (char)scintilla_send_message(s, SCI_GETCHARAT, pos + i, 0);
            if (strncmp(head, trimmed, pfx_len) == 0) {
                sptr_t rmlen = (sptr_t)pfx_len;
                if (pos + rmlen < end &&
                    (char)scintilla_send_message(s, SCI_GETCHARAT, pos + rmlen, 0) == ' ')
                    rmlen++;
                scintilla_send_message(s, SCI_DELETERANGE, pos, rmlen);
            }
        } else {
            scintilla_send_message(s, SCI_INSERTTEXT, pos, (sptr_t)pfx);
        }
    }
    scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
}

/* Q-align comment add/remove explicit variants (macOS parity).
 * Common helper: walk selected lines and apply op = +1 (add), -1 (remove). */
static void comment_apply(int op_add) {
    const char *pfx = current_lang_comment_prefix();
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t l0 = scintilla_send_message(s, SCI_LINEFROMPOSITION,
                  scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0), 0);
    sptr_t l1 = scintilla_send_message(s, SCI_LINEFROMPOSITION,
                  scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0), 0);
    if (l1 < l0) { sptr_t t = l0; l0 = l1; l1 = t; }
    char trimmed[8]; g_strlcpy(trimmed, pfx, sizeof(trimmed));
    gsize pfx_len = strlen(trimmed);
    if (pfx_len > 0 && trimmed[pfx_len - 1] == ' ') trimmed[--pfx_len] = '\0';
    scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
    for (sptr_t ln = l0; ln <= l1; ln++) {
        sptr_t pos = scintilla_send_message(s, SCI_POSITIONFROMLINE, ln, 0);
        sptr_t end = scintilla_send_message(s, SCI_GETLINEENDPOSITION, ln, 0);
        if (end - pos == 0) continue;
        char head[8] = {0};
        for (sptr_t i = 0; i < (sptr_t)sizeof(head) - 1 && pos + i < end; i++)
            head[i] = (char)scintilla_send_message(s, SCI_GETCHARAT, pos + i, 0);
        gboolean has_prefix = (strncmp(head, trimmed, pfx_len) == 0);
        if (op_add > 0 && !has_prefix) {
            scintilla_send_message(s, SCI_INSERTTEXT, pos, (sptr_t)pfx);
        } else if (op_add < 0 && has_prefix) {
            sptr_t rmlen = (sptr_t)pfx_len;
            if (pos + rmlen < end &&
                (char)scintilla_send_message(s, SCI_GETCHARAT, pos + rmlen, 0) == ' ')
                rmlen++;
            scintilla_send_message(s, SCI_DELETERANGE, pos, rmlen);
        }
    }
    scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
}
static void action_comment_line_add(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; comment_apply(+1);
}
static void action_comment_line_remove(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; comment_apply(-1);
}
/* Block comment add/remove — use language-specific delimiters from langs.xml
 * via lexer.h; fall back to /* */
/**/
/* Per-language stream-comment delimiters — macOS _blockCommentDelimiters
 * (EditorView.mm:3404) parity, found by the c2c85ec re-scan: this
 * command previously hardcoded C-style markers for EVERY language, so
 * commenting HTML/Lua/etc. inserted wrong delimiters. langs.xml first
 * (37 languages carry commentStart/commentEnd; the user-editable copy
 * may define non-ASCII delimiters — everything below stays in byte
 * space); then macOS's hardcoded fallback; no delimiters → the command
 * is a no-op, exactly like macOS (including for Normal Text). */
static gboolean block_comment_delims(GtkWidget *sci,
                                     const char **open, const char **close)
{
    const char *lang = g_object_get_data(G_OBJECT(sci), "npp-lang");
    if (!lang || !*lang) return FALSE;
    const char *cs = langsmgr_comment_start(lang);
    const char *ce = langsmgr_comment_end(lang);
    if (cs && *cs && ce && *ce) { *open = cs; *close = ce; return TRUE; }
    static const struct { const char *lang, *open, *close; } fb[] = {
        { "c", "/*", "*/" },          { "cpp", "/*", "*/" },
        { "objc", "/*", "*/" },       { "javascript", "/*", "*/" },
        { "javascript.js", "/*", "*/" }, { "typescript", "/*", "*/" },
        { "swift", "/*", "*/" },      { "css", "/*", "*/" },
        { "sql", "/*", "*/" },        { "lua", "--[[", "]]" },
        { "html", "<!--", "-->" },    { "xml", "<!--", "-->" },
    };
    for (gsize i = 0; i < G_N_ELEMENTS(fb); i++)
        if (strcmp(lang, fb[i].lang) == 0) {
            *open = fb[i].open; *close = fb[i].close;
            return TRUE;
        }
    return FALSE;
}

static void block_comment_apply(int op_add) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    const char *open, *close;
    if (!block_comment_delims(sci, &open, &close)) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (a == b) return;
    sptr_t olen = (sptr_t)strlen(open), clen = (sptr_t)strlen(close);
    if (op_add > 0) {
        scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
        scintilla_send_message(s, SCI_INSERTTEXT, b, (sptr_t)close);
        scintilla_send_message(s, SCI_INSERTTEXT, a, (sptr_t)open);
        scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
    } else {
        /* Remove if the selection starts/ends with the markers. The
         * length guard also fixes an overlap bug found in the re-scan:
         * a selection shorter than open+close (e.g. exactly "/* *" "/")
         * could match both probes and the second DELETERANGE then ate a
         * byte of text BEYOND the original selection. */
        if (b - a < olen + clen) return;
        char head[32] = {0}, tail[32] = {0};
        if (olen >= (sptr_t)sizeof(head) || clen >= (sptr_t)sizeof(tail))
            return;
        for (sptr_t i = 0; i < olen; i++)
            head[i] = (char)scintilla_send_message(s, SCI_GETCHARAT, a + i, 0);
        for (sptr_t i = 0; i < clen; i++)
            tail[i] = (char)scintilla_send_message(s, SCI_GETCHARAT, b - clen + i, 0);
        if (strncmp(head, open, (gsize)olen) == 0 &&
            strncmp(tail, close, (gsize)clen) == 0) {
            scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
            scintilla_send_message(s, SCI_DELETERANGE, b - clen, clen);
            scintilla_send_message(s, SCI_DELETERANGE, a, olen);
            scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
        }
    }
}
static void action_block_comment_add(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; block_comment_apply(+1);
}
static void action_block_comment_remove(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; block_comment_apply(-1);
}

/* Q-align Fold/Unfold Current Level — collapse/expand the fold at caret. */
static void action_fold_current_level(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos  = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t line = scintilla_send_message(s, SCI_LINEFROMPOSITION, (uptr_t)pos, 0);
    int lvl = (int)scintilla_send_message(s, SCI_GETFOLDLEVEL, (uptr_t)line, 0)
              & SC_FOLDLEVELNUMBERMASK;
    /* Walk up to the header line for this level. */
    while (line > 0) {
        int hl = (int)scintilla_send_message(s, SCI_GETFOLDLEVEL, (uptr_t)line, 0);
        if (hl & SC_FOLDLEVELHEADERFLAG && (hl & SC_FOLDLEVELNUMBERMASK) == lvl)
            break;
        line--;
    }
    scintilla_send_message(s, SCI_FOLDLINE, (uptr_t)line, SC_FOLDACTION_CONTRACT);
}
static void action_unfold_current_level(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos  = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t line = scintilla_send_message(s, SCI_LINEFROMPOSITION, (uptr_t)pos, 0);
    int lvl = (int)scintilla_send_message(s, SCI_GETFOLDLEVEL, (uptr_t)line, 0)
              & SC_FOLDLEVELNUMBERMASK;
    while (line > 0) {
        int hl = (int)scintilla_send_message(s, SCI_GETFOLDLEVEL, (uptr_t)line, 0);
        if (hl & SC_FOLDLEVELHEADERFLAG && (hl & SC_FOLDLEVELNUMBERMASK) == lvl)
            break;
        line--;
    }
    scintilla_send_message(s, SCI_FOLDLINE, (uptr_t)line, SC_FOLDACTION_EXPAND);
}

/* Q-align: Trim Trailing Space and Save (convenience macro).
 * Forward-declared as static below; this thin wrapper just fires them in
 * sequence so the menu/macro path stays one selector. */
static void action_trim_trailing(GSimpleAction *a, GVariant *p, gpointer u);
static void action_save(GSimpleAction *a, GVariant *p, gpointer u);
static void action_trim_and_save(GSimpleAction *a, GVariant *p, gpointer u) {
    action_trim_trailing(a, p, u);
    action_save(a, p, u);
}

/* Q-align: Tab Bar Wrap toggle. The pref controls multi-row tab layout;
 * GtkNotebook's scrollable=FALSE enables stacking when many tabs exist. */
static void action_toggle_tab_bar_wrap(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    g_prefs.tab_bar_wrap = !g_prefs.tab_bar_wrap;
    prefs_save();
    GtkWidget *nb = editor_get_notebook();
    if (nb)
        gtk_notebook_set_scrollable(GTK_NOTEBOOK(nb), !g_prefs.tab_bar_wrap);
}

/* Q-align: Tab sorting. 6 modes: by name asc/desc, by extension asc/desc,
 * by full path asc/desc. Reorders pages in the editor notebook. */
static int tab_cmp_name(gconstpointer a, gconstpointer b, gpointer user) {
    int desc = GPOINTER_TO_INT(user);
    NppDoc *da = *(NppDoc *const *)a;
    NppDoc *db = *(NppDoc *const *)b;
    const char *na = da->filepath ? da->filepath : "Untitled";
    const char *nb = db->filepath ? db->filepath : "Untitled";
    gchar *bn_a = g_path_get_basename(na);
    gchar *bn_b = g_path_get_basename(nb);
    int r = g_ascii_strcasecmp(bn_a, bn_b);
    g_free(bn_a); g_free(bn_b);
    return desc ? -r : r;
}
static int tab_cmp_ext(gconstpointer a, gconstpointer b, gpointer user) {
    int desc = GPOINTER_TO_INT(user);
    NppDoc *da = *(NppDoc *const *)a;
    NppDoc *db = *(NppDoc *const *)b;
    const char *ea = da->filepath ? strrchr(da->filepath, '.') : NULL;
    const char *eb = db->filepath ? strrchr(db->filepath, '.') : NULL;
    int r = g_ascii_strcasecmp(ea ? ea : "", eb ? eb : "");
    return desc ? -r : r;
}
static int tab_cmp_path(gconstpointer a, gconstpointer b, gpointer user) {
    int desc = GPOINTER_TO_INT(user);
    NppDoc *da = *(NppDoc *const *)a;
    NppDoc *db = *(NppDoc *const *)b;
    int r = g_ascii_strcasecmp(da->filepath ? da->filepath : "",
                               db->filepath ? db->filepath : "");
    return desc ? -r : r;
}
static void tabs_sort_with(GCompareDataFunc cmp, int desc) {
    GtkWidget *nb = editor_get_notebook();
    if (!nb) return;
    int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
    if (n < 2) return;
    GPtrArray *docs = g_ptr_array_new();
    for (int i = 0; i < n; i++) {
        NppDoc *d = editor_doc_at(i);
        if (d) g_ptr_array_add(docs, d);
    }
    g_ptr_array_sort_with_data(docs, cmp, GINT_TO_POINTER(desc));
    /* Reorder by moving each doc's page to its target position. */
    for (guint i = 0; i < docs->len; i++) {
        NppDoc *d = docs->pdata[i];
        for (int j = 0; j < n; j++)
            if (editor_doc_at(j) == d) {
                if (j != (int)i)
                    gtk_notebook_reorder_child(GTK_NOTEBOOK(nb),
                        gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), j), i);
                break;
            }
    }
    g_ptr_array_free(docs, TRUE);
}
static void action_sort_tabs_name_asc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_name, 0);
}
static void action_sort_tabs_name_desc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_name, 1);
}
static void action_sort_tabs_ext_asc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_ext, 0);
}
static void action_sort_tabs_ext_desc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_ext, 1);
}
static void action_sort_tabs_path_asc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_path, 0);
}
static void action_sort_tabs_path_desc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; tabs_sort_with(tab_cmp_path, 1);
}

static void action_eol_crlf(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_SETEOLMODE, SC_EOL_CRLF, 0);
    sci_send(SCI_CONVERTEOLS, SC_EOL_CRLF, 0);
}
static void action_eol_lf(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_SETEOLMODE, SC_EOL_LF, 0);
    sci_send(SCI_CONVERTEOLS, SC_EOL_LF, 0);
}
static void action_eol_cr(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_SETEOLMODE, SC_EOL_CR, 0);
    sci_send(SCI_CONVERTEOLS, SC_EOL_CR, 0);
}

static void action_trim_trailing(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        gsize ll = strlen(lines[i]);
        while (ll > 0 && (lines[i][ll - 1] == ' ' || lines[i][ll - 1] == '\t'))
            lines[i][--ll] = '\0';
    }
    char *joined = g_strjoinv("\n", lines);
    put_back(joined, wd);
    g_free(joined); g_strfreev(lines); g_free(buf);
}
static void action_trim_leading(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        const char *src = lines[i];
        while (*src == ' ' || *src == '\t') src++;
        if (src != lines[i]) memmove(lines[i], src, strlen(src) + 1);
    }
    char *joined = g_strjoinv("\n", lines);
    put_back(joined, wd);
    g_free(joined); g_strfreev(lines); g_free(buf);
}
static void action_trim_both(GSimpleAction *a, GVariant *p, gpointer u) {
    action_trim_leading(a,p,u); action_trim_trailing(a,p,u);
}
static void action_tab_to_space(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    int tw = (int)sci_send(SCI_GETTABWIDTH, 0, 0); if (tw <= 0) tw = 4;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    GString *out = g_string_sized_new(len);
    for (gsize i = 0; i < len; i++) {
        if (buf[i] == '\t') for (int k = 0; k < tw; k++) g_string_append_c(out, ' ');
        else g_string_append_c(out, buf[i]);
    }
    put_back(out->str, wd); g_string_free(out, TRUE); g_free(buf);
}
static void action_space_to_tab(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    int tw = (int)sci_send(SCI_GETTABWIDTH, 0, 0); if (tw <= 0) tw = 4;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    GString *out = g_string_sized_new(len);
    for (gsize i = 0; i < len; ) {
        if (i + (gsize)tw <= len) {
            gboolean all_space = TRUE;
            for (int k = 0; k < tw; k++) if (buf[i + k] != ' ') { all_space = FALSE; break; }
            if (all_space) { g_string_append_c(out, '\t'); i += tw; continue; }
        }
        g_string_append_c(out, buf[i++]);
    }
    put_back(out->str, wd); g_string_free(out, TRUE); g_free(buf);
}
static void action_remove_blank_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    GString *out = g_string_new(NULL);
    gboolean first = TRUE;
    for (int i = 0; lines[i]; i++) {
        const char *s = lines[i];
        while (*s == ' ' || *s == '\t') s++;
        if (*s != '\0') {
            if (!first) g_string_append_c(out, '\n');
            g_string_append(out, lines[i]); first = FALSE;
        }
    }
    put_back(out->str, wd);
    g_strfreev(lines); g_string_free(out, TRUE); g_free(buf);
}

/* Q5 — additional blank ops matching macOS MenuBuilder.mm (5 missing items). */

/* Replace every newline (\n or \r\n) inside the operating range with a
 * single space. */
static void action_eol_to_space(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    GString *out = g_string_sized_new(len);
    for (gsize i = 0; i < len; i++) {
        char c = buf[i];
        if (c == '\r' && i + 1 < len && buf[i+1] == '\n') {
            g_string_append_c(out, ' '); i++;
        } else if (c == '\n' || c == '\r') {
            g_string_append_c(out, ' ');
        } else {
            g_string_append_c(out, c);
        }
    }
    put_back(out->str, wd); g_string_free(out, TRUE); g_free(buf);
}

/* Trim leading + trailing whitespace then EOL → space (= macOS combo). */
static void action_trim_both_eol_to_space(GSimpleAction *a, GVariant *p, gpointer u) {
    action_trim_leading(a, p, u);
    action_trim_trailing(a, p, u);
    action_eol_to_space(a, p, u);
}

/* Convert leading runs of `tab_width` spaces at the start of each line to
 * a tab character. Indented lines only — leaves mid-line spaces alone. */
static void action_space_to_tab_leading(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    int tw = (int)sci_send(SCI_GETTABWIDTH, 0, 0); if (tw <= 0) tw = 4;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    GString *out = g_string_new(NULL);
    for (int i = 0; lines[i]; i++) {
        const char *p2 = lines[i];
        int leading_spaces = 0;
        while (*p2 == ' ') { leading_spaces++; p2++; }
        int tabs = leading_spaces / tw;
        int rem  = leading_spaces % tw;
        for (int t = 0; t < tabs; t++) g_string_append_c(out, '\t');
        for (int r = 0; r < rem; r++)  g_string_append_c(out, ' ');
        g_string_append(out, p2);
        if (lines[i + 1]) g_string_append_c(out, '\n');
    }
    put_back(out->str, wd);
    g_strfreev(lines); g_string_free(out, TRUE); g_free(buf);
}

/* Collapse runs of 2+ blank lines into a single blank line. */
static void action_merge_blank_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    gsize len; gboolean wd; char *buf = get_sel_or_doc(&len, &wd);
    gchar **lines = g_strsplit(buf, "\n", -1);
    GString *out = g_string_new(NULL);
    gboolean prev_blank = FALSE;
    gboolean first = TRUE;
    for (int i = 0; lines[i]; i++) {
        const char *s = lines[i];
        while (*s == ' ' || *s == '\t') s++;
        gboolean blank = (*s == '\0');
        if (blank && prev_blank) continue;
        if (!first) g_string_append_c(out, '\n');
        g_string_append(out, lines[i]);
        first = FALSE;
        prev_blank = blank;
    }
    put_back(out->str, wd);
    g_strfreev(lines); g_string_free(out, TRUE); g_free(buf);
}

/* Trim trailing spaces + remove blank lines + remove trailing newline = one
 * shot "Remove Unnecessary Blank and EOL". */
static void action_remove_unnec_blank_eol(GSimpleAction *a, GVariant *p, gpointer u) {
    action_trim_trailing(a, p, u);
    action_remove_blank_lines(a, p, u);
}

static void action_toggle_readonly(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (!doc) return;
    gboolean now = !sci_send(SCI_GETREADONLY, 0, 0);
    sci_send(SCI_SETREADONLY, now ? 1 : 0, 0);
    /* Track on the doc so the flag survives across save/restore via
     * session.xml — matches macOS userReadOnly (EditorView.h:275). */
    doc->user_readonly = now;
    /* GAP-80 — Windows NPPN_READONLYCHANGED parity. */
    plugin_notify_readonly_changed(doc);
}
static void action_column_mode(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    int cur = (int)sci_send(SCI_GETSELECTIONMODE, 0, 0);
    sci_send(SCI_SETSELECTIONMODE,
             cur == SC_SEL_RECTANGLE ? SC_SEL_STREAM : SC_SEL_RECTANGLE, 0);
}

/* ──────────────────────────────────────────────────────────────────────
 * G12.11 On Selection submenu
 * ────────────────────────────────────────────────────────────────────── */

/* Get the currently-selected text (or word under caret) into a NUL-terminated
 * heap buffer. Caller frees with g_free. */
static char *get_selection_text(void) {
    GtkWidget *sci = current_sci(); if (!sci) return NULL;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b = scintilla_send_message(s, SCI_GETSELECTIONEND, 0, 0);
    if (a == b) {
        /* No selection: grab the word under caret. */
        sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
        a = scintilla_send_message(s, SCI_WORDSTARTPOSITION, pos, 1);
        b = scintilla_send_message(s, SCI_WORDENDPOSITION,   pos, 1);
        if (a == b) return NULL;
    }
    sptr_t len = b - a;
    char *buf = g_malloc((gsize)len + 1);
    struct Sci_TextRangeFull tr = {{a, b}, buf};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    return buf;
}

static void action_sel_open_file(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    char *sel = get_selection_text(); if (!sel) return;
    if (g_file_test(sel, G_FILE_TEST_EXISTS)) editor_open_path(sel);
    g_free(sel);
}
static void action_sel_open_folder(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    char *sel = get_selection_text(); if (!sel) return;
    gchar *dir = g_path_get_dirname(sel);
    gchar *uri = g_filename_to_uri(dir, NULL, NULL);
    if (uri) { gtk_show_uri_on_window(GTK_WINDOW(g_window), uri, GDK_CURRENT_TIME, NULL); g_free(uri); }
    g_free(dir); g_free(sel);
}
static void action_sel_search_internet(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    char *sel = get_selection_text(); if (!sel) return;
    gchar *enc = g_uri_escape_string(sel, NULL, FALSE);
    /* P3 — search URL template from prefs. "%s" is the query placeholder.
     * If the template doesn't contain %s, append the query at the end. */
    const char *tmpl = g_prefs.search_engine_url[0]
                       ? g_prefs.search_engine_url
                       : "https://duckduckgo.com/?q=%s";
    gchar *url;
    if (strstr(tmpl, "%s")) url = g_strdup_printf(tmpl, enc);
    else                    url = g_strdup_printf("%s%s", tmpl, enc);
    gtk_show_uri_on_window(GTK_WINDOW(g_window), url, GDK_CURRENT_TIME, NULL);
    g_free(url); g_free(enc); g_free(sel);
}
static void action_sel_redact(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t ss = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t se = scintilla_send_message(s, SCI_GETSELECTIONEND, 0, 0);
    if (ss == se) return;
    /* Replace with the same number of black-square chars (▮ = E2 96 AE in UTF-8). */
    GString *fill = g_string_new(NULL);
    for (sptr_t i = ss; i < se; i++) g_string_append(fill, "▮");
    scintilla_send_message(s, SCI_REPLACESEL, 0, (sptr_t)fill->str);
    g_string_free(fill, TRUE);
}

/* ──────────────────────────────────────────────────────────────────────
 * G12.12 Multi-Select All / Next
 *
 * Scintilla supports multiple selections via SCI_SETMULTIPLESELECTION + the
 * SCI_ADDSELECTION / SCI_MULTIPLESELECTADDNEXT family.
 * ────────────────────────────────────────────────────────────────────── */

static void enable_multi_sel(void) {
    sci_send(SCI_SETMULTIPLESELECTION, 1, 0);
    sci_send(SCI_SETADDITIONALSELECTIONTYPING, 1, 0);
}
static void action_multisel_add_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; enable_multi_sel();
    sci_send(SCI_MULTIPLESELECTADDNEXT, 0, 0);
}
static void action_multisel_add_each(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; enable_multi_sel();
    sci_send(SCI_MULTIPLESELECTADDEACH, 0, 0);
}

/* ──────────────────────────────────────────────────────────────────────
 * View → Hide Lines / Text Direction / Monitoring
 * ────────────────────────────────────────────────────────────────────── */

static void action_hide_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* GAP-155 — clamped range + boundary markers; unhide is a margin
     * click on either marker (macOS hideLinesInSelection). */
    editor_hide_lines_selection(current_sci());
}
static void action_show_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t total = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    scintilla_send_message(s, SCI_SHOWLINES, 0, total);
    /* GAP-155 — orphaned boundary markers must go with the unhide. */
    scintilla_send_message(s, SCI_MARKERDELETEALL, SC_MARKNUM_HIDELINES_BEGIN, 0);
    scintilla_send_message(s, SCI_MARKERDELETEALL, SC_MARKNUM_HIDELINES_END, 0);
}
static void action_text_dir_ltr(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    editor_set_text_direction(current_sci(), FALSE);
}
static void action_text_dir_rtl(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    /* GAP-153 — was sending SC_BIDIRECTIONAL_L2R (1) instead of R2L
     * (2); the full routine (key mirrors + wrap force) lives in
     * editor.c now. */
    editor_set_text_direction(current_sci(), TRUE);
}
static void action_toggle_monitoring(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc();
    if (d) d->monitoring = !d->monitoring;
}

/* ──────────────────────────────────────────────────────────────────────
 * File → Move to Trash (uses GIO trash)
 * ────────────────────────────────────────────────────────────────────── */

/* ──────────────────────────────────────────────────────────────────────
 * G35 Encoding → Convert To  (different from set-encoding which only
 *      updates metadata). Convert-To: set doc->encoding then save so the
 *      bytes are rewritten through iconv into the new encoding.
 * ────────────────────────────────────────────────────────────────────── */

static void convert_to(const char *target) {
    NppDoc *d = editor_current_doc();
    if (!d || !d->filepath) return;
    g_free(d->encoding);
    d->encoding = g_strdup(target);
    /* Sync the radio in the menu + persist the change to disk. */
    main_sync_encoding_menu(target);
    editor_save();
}
static void action_convert_to_ansi(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; convert_to("Windows-1252");
}
static void action_convert_to_utf8(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; convert_to("UTF-8");
}
static void action_convert_to_utf8_bom(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; convert_to("UTF-8 BOM");
}
static void action_convert_to_utf16_le(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; convert_to("UTF-16 LE BOM");
}
static void action_convert_to_utf16_be(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; convert_to("UTF-16 BE BOM");
}

/* ──────────────────────────────────────────────────────────────────────
 * G38 Auto-completion manual triggers
 * ────────────────────────────────────────────────────────────────────── */

static void action_autocomplete_function(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    const char *lang = g_object_get_data(G_OBJECT(sci), "npp-lang");
    const char *kw = lexer_get_keywords(lang);
    if (!kw || !*kw) return;
    /* Find the word being typed under the caret. */
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t start = scintilla_send_message(s, SCI_WORDSTARTPOSITION, pos, 1);
    sptr_t len_back = pos - start;
    /* Convert space-separated keyword list to autocomplete-compatible
     * (autocomplete uses default separator = space). */
    scintilla_send_message(s, SCI_AUTOCSETSEPARATOR, ' ', 0);
    scintilla_send_message(s, SCI_AUTOCSHOW, (uptr_t)len_back, (sptr_t)kw);
}
static void action_autocomplete_word(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    /* Trigger the autocomplete.c scan-doc path with a synthetic letter event. */
    autocomplete_on_char_added(sci, ' ');
}
static void action_function_param_hint(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    /* Real API-backed parameter hint (macOS 60422d1); works regardless
     * of the auto-on-input pref since this is an explicit request. */
    autocomplete_show_calltip(sci);
}
static void action_function_param_hint_cancel(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_CALLTIPCANCEL, 0, 0);
}
static void action_autocomplete_select(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_AUTOCCOMPLETE, 0, 0);
}

/* ──────────────────────────────────────────────────────────────────────
 * G39 Spell Check UI
 * ────────────────────────────────────────────────────────────────────── */

static void action_spell_toggle(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    spell_set_enabled(!spell_is_enabled());
    GtkWidget *sci = current_sci();
    if (sci) spell_schedule_check(sci);
}
static void action_spell_check_doc(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci();
    if (sci) spell_check_document(sci);
}

/* ──────────────────────────────────────────────────────────────────────
 * G34 Find dialog extras (no dialog modification — wrapper actions)
 * ────────────────────────────────────────────────────────────────────── */

/* "Find All in Current Document": count matches of selected word, highlight
 * with smart-highlight indicator. Reuses the G16 helper. */
static void action_find_all_current(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    /* Force-update smart highlight (which marks all matches of selection). */
    main_smarthighlight_update(sci);

    /* Count matches and report. */
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a0 = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b0 = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (a0 == b0) return;
    sptr_t len = b0 - a0;
    char *needle = g_malloc((gsize)len + 1);
    struct Sci_TextRangeFull tr = {{a0, b0}, needle};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);

    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETSEARCHFLAGS, 0, 0);
    int count = 0;
    sptr_t cur = 0;
    while (cur < doc_len) {
        scintilla_send_message(s, SCI_SETTARGETRANGE, cur, doc_len);
        sptr_t hit = scintilla_send_message(s, SCI_SEARCHINTARGET,
                                            (uptr_t)len, (sptr_t)needle);
        if (hit < 0) break;
        count++;
        cur = scintilla_send_message(s, SCI_GETTARGETEND, 0, 0);
    }
    g_free(needle);

    char body[128];
    g_snprintf(body, sizeof(body), "Found %d occurrence%s in the current document.",
               count, count == 1 ? "" : "s");
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", body);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

/* "Find All in All Opened Documents": iterate all tabs, count + jump to first. */
static void action_find_all_all_docs(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t a0 = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t b0 = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (a0 == b0) return;
    sptr_t len = b0 - a0;
    char *needle = g_malloc((gsize)len + 1);
    struct Sci_TextRangeFull tr = {{a0, b0}, needle};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);

    int total = 0, files_hit = 0;
    int npages = editor_page_count();
    for (int i = 0; i < npages; i++) {
        NppDoc *d = editor_doc_at(i); if (!d) continue;
        ScintillaObject *ds = SCINTILLA(d->sci);
        sptr_t dlen = scintilla_send_message(ds, SCI_GETLENGTH, 0, 0);
        scintilla_send_message(ds, SCI_SETSEARCHFLAGS, 0, 0);
        int file_count = 0;
        sptr_t cur = 0;
        while (cur < dlen) {
            scintilla_send_message(ds, SCI_SETTARGETRANGE, cur, dlen);
            sptr_t hit = scintilla_send_message(ds, SCI_SEARCHINTARGET,
                                                (uptr_t)len, (sptr_t)needle);
            if (hit < 0) break;
            file_count++;
            cur = scintilla_send_message(ds, SCI_GETTARGETEND, 0, 0);
        }
        if (file_count > 0) files_hit++;
        total += file_count;
    }
    g_free(needle);

    char body[160];
    g_snprintf(body, sizeof(body),
        "Found %d occurrence%s in %d open file%s.",
        total, total == 1 ? "" : "s", files_hit, files_hit == 1 ? "" : "s");
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", body);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

/* "Replace in Selection": the 5-tab Replace tab with "In selection"
 * pre-checked (GAP-141 — was opening the legacy dialog, which cannot
 * scope to the selection). */
static void action_replace_in_selection(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    find_window_show_replace_in_selection(
        g_window ? GTK_WINDOW(g_window) : NULL);
}

/* ──────────────────────────────────────────────────────────────────────
 * G37 Print — basic GtkPrintOperation wrapping Scintilla SCI_FORMATRANGE
 * ────────────────────────────────────────────────────────────────────── */

/* P12 / GAP-127 — styled, coloured printing via SCI_FORMATRANGEFULL.
 *
 * The old engine rendered plain Pango monospace (no syntax colours, no
 * size control). This one hands Scintilla a GtkSnapshot as the print
 * surface (enabled by scintilla-patches/0011), lets FORMATRANGEFULL draw
 * the real styled page into it, then replays the snapshot's render node
 * onto the print cairo — the macOS NppPrintView approach, GTK4-native.
 *
 * Scintilla lays out and draws in *pixels* at the editor widget's Pango
 * resolution; the print cairo is in *points* (72/inch). render_scale
 * (px per point) bridges them: rc is built in pixels, the node is drawn
 * back at 1/render_scale so a 10 pt style prints at 10 pt. */
typedef struct {
    GtkWidget   *sci;             /* editor being printed (borrowed) */
    char        *filename;        /* header basename, owned */
    int          magnification;   /* SCI_SETPRINTMAGNIFICATION (pt delta) */
    int          n_pages;
    GArray      *page_starts;     /* Sci_Position, first char of each page */
    Sci_Position doc_len;
    double       render_scale;    /* pixels per point */
    double       header_h;        /* points reserved at top */
    double       footer_h;        /* points reserved at bottom */
} PrintCtx;

static void print_ctx_free(PrintCtx *pc) {
    if (!pc) return;
    g_free(pc->filename);
    if (pc->page_starts) g_array_free(pc->page_starts, TRUE);
    g_free(pc);
}

/* Body rectangle handed to FORMATRANGEFULL, in Scintilla PIXELS
 * (points * render_scale), with the header/footer bands reserved. */
static void print_body_rc(GtkPrintContext *ctx, PrintCtx *pc,
                          struct Sci_Rectangle *rc,
                          struct Sci_Rectangle *rcPage) {
    double w_pt = gtk_print_context_get_width(ctx);
    double h_pt = gtk_print_context_get_height(ctx);
    double sc   = pc->render_scale;
    rcPage->left = 0; rcPage->top = 0;
    rcPage->right  = (int)(w_pt * sc);
    rcPage->bottom = (int)(h_pt * sc);
    rc->left   = 0;
    rc->right  = (int)(w_pt * sc);
    rc->top    = (int)(pc->header_h * sc);
    rc->bottom = (int)((h_pt - pc->footer_h) * sc);
}

static void on_print_begin(GtkPrintOperation *op, GtkPrintContext *ctx,
                            gpointer user) {
    PrintCtx *pc = (PrintCtx *)user;
    ScintillaObject *s = SCINTILLA(pc->sci);

    /* Colours on a white page (dark themes must not ink the whole sheet);
     * size delta from the Text Size tab / editor zoom. */
    scintilla_send_message(s, SCI_SETPRINTCOLOURMODE, SC_PRINT_COLOURONWHITE, 0);
    scintilla_send_message(s, SCI_SETPRINTMAGNIFICATION,
                           (uptr_t)pc->magnification, 0);

    struct Sci_Rectangle rc, rcPage;
    print_body_rc(ctx, pc, &rc, &rcPage);

    /* Pagination: repeatedly FORMATRANGEFULL with draw=0; each call
     * returns the first character that did NOT fit, i.e. the next page's
     * start. A no-progress guard prevents an infinite loop on a giant
     * unbreakable token. */
    pc->page_starts = g_array_new(FALSE, FALSE, sizeof(Sci_Position));
    Sci_Position start = 0;
    int guard = 0;
    while (start < pc->doc_len && guard < 100000) {
        g_array_append_val(pc->page_starts, start);
        GtkSnapshot *snap = gtk_snapshot_new();
        struct Sci_RangeToFormatFull frr;
        frr.hdc = (Sci_SurfaceID)snap;
        frr.hdcTarget = (Sci_SurfaceID)snap;
        frr.rc = rc; frr.rcPage = rcPage;
        frr.chrg.cpMin = start; frr.chrg.cpMax = pc->doc_len;
        Sci_Position next = (Sci_Position)scintilla_send_message(
            s, SCI_FORMATRANGEFULL, 0 /* measure only */, (sptr_t)&frr);
        g_object_unref(snap);              /* draw=0 leaves it empty */
        if (next <= start) break;          /* no progress */
        start = next; guard++;
    }
    if (pc->page_starts->len == 0) {
        Sci_Position zero = 0;
        g_array_append_val(pc->page_starts, zero);
    }
    pc->n_pages = (int)pc->page_starts->len;
    gtk_print_operation_set_n_pages(op, pc->n_pages);
}

static void print_hdr_ftr(GtkPrintContext *ctx, cairo_t *cr, PrintCtx *pc,
                          int page_nr) {
    double w_pt = gtk_print_context_get_width(ctx);
    double h_pt = gtk_print_context_get_height(ctx);
    /* Header: filename left, page X/N right. */
    PangoLayout *h = gtk_print_context_create_pango_layout(ctx);
    PangoFontDescription *fd = pango_font_description_from_string("Sans 9");
    pango_layout_set_font_description(h, fd);
    gchar *hdr = g_strdup_printf("%s    —    Page %d / %d",
        pc->filename ? pc->filename : "Untitled", page_nr + 1, pc->n_pages);
    pango_layout_set_text(h, hdr, -1);
    cairo_save(cr); cairo_move_to(cr, 0, 4);
    pango_cairo_show_layout(cr, h); cairo_restore(cr);
    g_free(hdr); g_object_unref(h);
    /* Footer: timestamp right-aligned. */
    PangoLayout *f = gtk_print_context_create_pango_layout(ctx);
    pango_layout_set_font_description(f, fd);
    time_t now = time(NULL); char ts[64];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", localtime(&now));
    pango_layout_set_text(f, ts, -1);
    pango_layout_set_alignment(f, PANGO_ALIGN_RIGHT);
    pango_layout_set_width(f, (int)(w_pt * PANGO_SCALE));
    cairo_save(cr); cairo_move_to(cr, 0, h_pt - 14);
    pango_cairo_show_layout(cr, f); cairo_restore(cr);
    g_object_unref(f);
    pango_font_description_free(fd);
}

static void on_print_draw(GtkPrintOperation *op, GtkPrintContext *ctx,
                          gint page_nr, gpointer user) {
    (void)op;
    PrintCtx *pc = (PrintCtx *)user;
    if (!pc || page_nr >= pc->n_pages) return;
    ScintillaObject *s = SCINTILLA(pc->sci);
    cairo_t *cr = gtk_print_context_get_cairo_context(ctx);

    print_hdr_ftr(ctx, cr, pc, page_nr);

    struct Sci_Rectangle rc, rcPage;
    print_body_rc(ctx, pc, &rc, &rcPage);
    Sci_Position start = g_array_index(pc->page_starts, Sci_Position, page_nr);

    /* Draw this page's styled content into a snapshot, then replay the
     * render node onto the print cairo scaled back to points. */
    GtkSnapshot *snap = gtk_snapshot_new();
    struct Sci_RangeToFormatFull frr;
    frr.hdc = (Sci_SurfaceID)snap;
    frr.hdcTarget = (Sci_SurfaceID)snap;
    frr.rc = rc; frr.rcPage = rcPage;
    frr.chrg.cpMin = start; frr.chrg.cpMax = pc->doc_len;
    scintilla_send_message(s, SCI_FORMATRANGEFULL, 1 /* draw */, (sptr_t)&frr);

    GskRenderNode *node = gtk_snapshot_to_node(snap);
    if (node) {
        cairo_save(cr);
        cairo_scale(cr, 1.0 / pc->render_scale, 1.0 / pc->render_scale);
        gsk_render_node_draw(node, cr);
        cairo_restore(cr);
        gsk_render_node_unref(node);
    }
    g_object_unref(snap);
}

static void on_print_end(GtkPrintOperation *op, GtkPrintContext *ctx, gpointer user) {
    (void)op; (void)ctx;
    print_ctx_free((PrintCtx *)user);
}
/* ──────────────────────────────────────────────────────────────────────
 * G21 Floating panels — parametric pop-out / dock-back actions
 * ────────────────────────────────────────────────────────────────────── */
static void action_panel_popout(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)u;
    floating_popout(g_variant_get_string(p, NULL));
}
static void action_panel_dockback(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)u;
    floating_dockback(g_variant_get_string(p, NULL));
}
static void action_panel_toggle(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)u;
    floating_toggle(g_variant_get_string(p, NULL));
}

/* P12 — cached page setup so Page Setup dialog choices persist within
 * the app session. */
static GtkPageSetup *g_page_setup = NULL;

/* GAP-127 — "Text Size" tab in the print dialog: a ± point spin that
 * feeds SCI_SETPRINTMAGNIFICATION, defaulting to the editor's current
 * zoom (macOS NppPrintView parity — "zoom out on screen = smaller
 * print, fit more per page"). */
static GtkWidget *g_print_size_spin = NULL;   /* lives for one dialog run */

static GtkWidget *on_print_create_size_tab(GtkPrintOperation *op, gpointer user) {
    (void)op;
    PrintCtx *pc = (PrintCtx *)user;
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_top(box, 12);   gtk_widget_set_margin_bottom(box, 12);
    gtk_widget_set_margin_start(box, 12); gtk_widget_set_margin_end(box, 12);
    GtkWidget *lbl = gtk_label_new(i18n_translate("Print text size (points, relative to the editor):"));
    g_print_size_spin = gtk_spin_button_new_with_range(-10, 20, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_print_size_spin), pc->magnification);
    npp_box_pack(GTK_BOX(box), lbl, FALSE, 0);
    npp_box_pack(GTK_BOX(box), g_print_size_spin, FALSE, 0);
    gtk_widget_set_visible(box, TRUE);
    return box;
}

static void on_print_apply_size_tab(GtkPrintOperation *op, GtkWidget *widget,
                                    gpointer user) {
    (void)op; (void)widget;
    PrintCtx *pc = (PrintCtx *)user;
    if (g_print_size_spin)
        pc->magnification =
            (int)gtk_spin_button_get_value(GTK_SPIN_BUTTON(g_print_size_spin));
    g_print_size_spin = NULL;
}

/* with_dialog FALSE = straight to the default printer (Print Now,
 * -quickPrint); TRUE = show the print dialog first. */
static void run_print_operation(gboolean with_dialog) {
    GtkWidget *sci = current_sci(); if (!sci) return;

    PrintCtx *pc = g_new0(PrintCtx, 1);
    ScintillaObject *s = SCINTILLA(sci);
    pc->sci     = sci;
    pc->doc_len = (Sci_Position)scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    pc->header_h = 18.0;   /* points */
    pc->footer_h = 18.0;
    /* Exact px-per-point: read the DPI Scintilla itself renders at (the
     * editor widget's Pango resolution), so a 10 pt style prints at 10 pt. */
    double dpi = pango_cairo_context_get_resolution(
        gtk_widget_get_pango_context(sci));
    if (dpi <= 0.0) dpi = 96.0;
    pc->render_scale = dpi / 72.0;
    /* Default magnification = current editor zoom, as on macOS. */
    pc->magnification = (int)scintilla_send_message(s, SCI_GETZOOM, 0, 0);

    NppDoc *d = editor_current_doc();
    pc->filename = d && d->filepath
        ? g_path_get_basename(d->filepath)
        : g_strdup_printf("new %d", d ? d->new_index : 1);

    GtkPrintOperation *op = gtk_print_operation_new();
    if (g_page_setup)
        gtk_print_operation_set_default_page_setup(op, g_page_setup);
    if (with_dialog) {
        gtk_print_operation_set_custom_tab_label(op, "Text Size");
        g_signal_connect(op, "create-custom-widget",
                         G_CALLBACK(on_print_create_size_tab), pc);
        g_signal_connect(op, "custom-widget-apply",
                         G_CALLBACK(on_print_apply_size_tab), pc);
    }
    g_signal_connect(op, "begin-print", G_CALLBACK(on_print_begin), pc);
    g_signal_connect(op, "draw-page",   G_CALLBACK(on_print_draw),  pc);
    g_signal_connect(op, "end-print",   G_CALLBACK(on_print_end),   pc);
    /* Test/verification hook: NPP_PRINT_TO_PDF=<path> exports instead of
     * printing, so the styled output can be inspected headlessly. */
    const char *pdf = g_getenv("NPP_PRINT_TO_PDF");
    if (pdf && *pdf) {
        gtk_print_operation_set_export_filename(op, pdf);
        gtk_print_operation_run(op, GTK_PRINT_OPERATION_ACTION_EXPORT,
                                GTK_WINDOW(g_window), NULL);
    } else {
        gtk_print_operation_run(op,
            with_dialog ? GTK_PRINT_OPERATION_ACTION_PRINT_DIALOG
                        : GTK_PRINT_OPERATION_ACTION_PRINT,
            GTK_WINDOW(g_window), NULL);
    }
    g_object_unref(op);
}

static void action_print_real(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; run_print_operation(TRUE);
}

/* P12 — Page Setup. Persist the result in g_page_setup so it's used for
 * the next print run. */
static void action_page_setup(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)p; (void)u;
    g_page_setup = gtk_print_run_page_setup_dialog(
        GTK_WINDOW(g_window), g_page_setup, NULL);
}

static void action_move_to_trash(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *d = editor_current_doc(); if (!d || !d->filepath) return;
    /* GAP-183 (macOS parity) — the message reuses the Windows
     * DoDeleteOrNot alert via the GAP-182 alias ("will be moved to your
     * Recycle Bin…" in the user's language); English keeps this wording.
     * Buttons go through the engine too — GTK's stock pair follows the
     * SYSTEM locale, not the app's chosen language. */
    char *tr_base = g_path_get_basename(d->filepath);
    gchar *tr_msg = g_strdup_printf(
        i18n_translate("Move '%s' to Trash?"), tr_base);
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(g_window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
        "%s", tr_msg);
    gtk_dialog_add_button(GTK_DIALOG(dlg),
                          i18n_misc("common-cancel",
                                    i18n_translate("Cancel")),
                          GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(dlg),
                          i18n_misc("common-ok", "OK"), GTK_RESPONSE_OK);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    if (g_getenv("NPP_I18N_DEBUG"))
        g_message("[i18n] trash msg=[%.70s]", tr_msg);
    g_free(tr_msg);
    g_free(tr_base);
    int resp = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    if (resp != GTK_RESPONSE_OK) return;
    GFile *f = g_file_new_for_path(d->filepath);
    GError *err = NULL;
    if (g_file_trash(f, NULL, &err)) {
        editor_close_page(editor_current_page());
    } else {
        if (err) g_error_free(err);
    }
    g_object_unref(f);
}

/* ──────────────────────────────────────────────────────────────────────
 * G13 Bookmarks — margin + 4 core operations
 *
 * Bookmarks live on Scintilla margin 1 with marker number 24
 * (SC_MARKNUM_BOOKMARK compat alias). Margin is set up lazily on first
 * bookmark op on a given sci widget.
 * ────────────────────────────────────────────────────────────────────── */

#define NPP_BOOKMARK_MARGIN  1
#define NPP_BOOKMARK_MARKER  SC_MARKNUM_BOOKMARK   /* = 24 via compat alias */

static void ensure_bookmark_margin(GtkWidget *sci) {
    if (!sci) return;
    /* Margin slot, marker style, and colors are configured uniformly in
     * editor.c's setup_sci(). Just make sure the margin is wide enough
     * to render the marker when the user toggles a bookmark — if the
     * show_bookmark_margin pref is off, force it on for this view so the
     * user sees the marker they just placed. */
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t w = scintilla_send_message(s, SCI_GETMARGINWIDTHN, NPP_BOOKMARK_MARGIN, 0);
    if (w < 16)
        scintilla_send_message(s, SCI_SETMARGINWIDTHN, NPP_BOOKMARK_MARGIN, 16);
}

static void action_bookmark_toggle(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ensure_bookmark_margin(sci);
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t line = scintilla_send_message(s, SCI_LINEFROMPOSITION, pos, 0);
    sptr_t mk = scintilla_send_message(s, SCI_MARKERGET, line, 0);
    if (mk & (1 << NPP_BOOKMARK_MARKER))
        scintilla_send_message(s, SCI_MARKERDELETE, line, NPP_BOOKMARK_MARKER);
    else
        scintilla_send_message(s, SCI_MARKERADD,    line, NPP_BOOKMARK_MARKER);
}
static void bookmark_jump(int dir /* +1=next, -1=prev */) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ensure_bookmark_margin(sci);
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t line = scintilla_send_message(s, SCI_LINEFROMPOSITION, pos, 0);
    sptr_t mask = 1 << NPP_BOOKMARK_MARKER;
    sptr_t total = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    sptr_t target;
    if (dir > 0) {
        target = scintilla_send_message(s, SCI_MARKERNEXT, line + 1, mask);
        if (target < 0)
            target = scintilla_send_message(s, SCI_MARKERNEXT, 0, mask);
    } else {
        target = scintilla_send_message(s, SCI_MARKERPREVIOUS, line - 1, mask);
        if (target < 0)
            target = scintilla_send_message(s, SCI_MARKERPREVIOUS, total - 1, mask);
    }
    if (target >= 0) {
        sptr_t pos2 = scintilla_send_message(s, SCI_POSITIONFROMLINE, target, 0);
        scintilla_send_message(s, SCI_GOTOPOS, pos2, 0);
    }
}
static void action_bookmark_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; bookmark_jump(+1);
}
static void action_bookmark_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; bookmark_jump(-1);
}
static void action_bookmark_clear_all(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    scintilla_send_message(SCINTILLA(sci), SCI_MARKERDELETEALL,
                            NPP_BOOKMARK_MARKER, 0);
}

/* Q4 — collect every bookmarked (or non-bookmarked) line index for the
 * current document. Caller frees with g_array_free(arr, TRUE). */
static GArray *bookmarked_lines(GtkWidget *sci, gboolean want_bookmarked) {
    GArray *out = g_array_new(FALSE, FALSE, sizeof(int));
    if (!sci) return out;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t n = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    sptr_t mask = 1 << NPP_BOOKMARK_MARKER;
    for (int line = 0; line < (int)n; line++) {
        sptr_t mk = scintilla_send_message(s, SCI_MARKERGET, line, 0);
        gboolean marked = (mk & mask) != 0;
        if (marked == want_bookmarked) g_array_append_val(out, line);
    }
    return out;
}

/* Helper: get the start-of-line and end-of-line+1 positions for a line. */
static void line_byte_range(ScintillaObject *s, int line,
                            sptr_t *out_start, sptr_t *out_end) {
    *out_start = scintilla_send_message(s, SCI_POSITIONFROMLINE,    line,     0);
    sptr_t next = scintilla_send_message(s, SCI_POSITIONFROMLINE,    line + 1, 0);
    if (next <= 0) /* last line, no trailing newline */
        next = scintilla_send_message(s, SCI_GETLINEENDPOSITION,    line,     0);
    *out_end = next;
}

/* Concatenate every bookmarked line's text (with trailing newline preserved
 * if present in the source) into a single buffer. Caller g_frees. */
static char *concat_bookmarked_text(GtkWidget *sci, GArray *lines, gsize *out_len) {
    GString *acc = g_string_new(NULL);
    ScintillaObject *s = SCINTILLA(sci);
    for (guint i = 0; i < lines->len; i++) {
        int line = g_array_index(lines, int, i);
        sptr_t a, b;
        line_byte_range(s, line, &a, &b);
        sptr_t len = b - a;
        if (len <= 0) continue;
        char *buf = g_malloc((gsize)len + 1);
        struct Sci_TextRangeFull tr = {{a, b}, buf};
        scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
        g_string_append_len(acc, buf, (gssize)len);
        g_free(buf);
    }
    if (out_len) *out_len = acc->len;
    return g_string_free(acc, FALSE);
}

static void copy_text_to_clipboard(const char *txt, gsize len) {
    if (!txt || len == 0) return;
    npp_clipboard_set_textn(txt, (int)len);
}

static void action_bookmark_copy_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    GArray *lines = bookmarked_lines(sci, TRUE);
    gsize n; char *txt = concat_bookmarked_text(sci, lines, &n);
    copy_text_to_clipboard(txt, n);
    g_free(txt);
    g_array_free(lines, TRUE);
}

/* Delete every line in `lines` from the document, working back-to-front so
 * indices stay valid. Wrapped in a single undo action. */
static void remove_lines(GtkWidget *sci, GArray *lines) {
    if (!sci || !lines || lines->len == 0) return;
    ScintillaObject *s = SCINTILLA(sci);
    scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
    for (int i = (int)lines->len - 1; i >= 0; i--) {
        int line = g_array_index(lines, int, i);
        sptr_t a, b;
        line_byte_range(s, line, &a, &b);
        scintilla_send_message(s, SCI_DELETERANGE, a, b - a);
    }
    scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
}

static void action_bookmark_cut_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    GArray *lines = bookmarked_lines(sci, TRUE);
    gsize n; char *txt = concat_bookmarked_text(sci, lines, &n);
    copy_text_to_clipboard(txt, n);
    g_free(txt);
    remove_lines(sci, lines);
    g_array_free(lines, TRUE);
}

static void action_bookmark_remove_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    GArray *lines = bookmarked_lines(sci, TRUE);
    remove_lines(sci, lines);
    g_array_free(lines, TRUE);
}

static void action_bookmark_remove_unmarked(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    GArray *lines = bookmarked_lines(sci, FALSE);  /* non-bookmarked */
    remove_lines(sci, lines);
    g_array_free(lines, TRUE);
}

/* Paste the clipboard (split on newlines) over every bookmarked line in
 * the document, one clipboard line per bookmarked line, in order. */
static void on_bookmark_paste_ready(GObject *src, GAsyncResult *res, gpointer u) {
    (void)u;
    gchar *clip = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);
    if (!clip) return;
    GtkWidget *sci = current_sci();
    if (!sci) { g_free(clip); return; }
    gchar **clip_lines = g_strsplit(clip, "\n", -1);
    int clip_count = 0; while (clip_lines[clip_count]) clip_count++;

    GArray *lines = bookmarked_lines(sci, TRUE);
    ScintillaObject *s = SCINTILLA(sci);
    scintilla_send_message(s, SCI_BEGINUNDOACTION, 0, 0);
    /* Walk back-to-front so byte offsets stay valid. */
    for (int i = (int)lines->len - 1; i >= 0; i--) {
        int line = g_array_index(lines, int, i);
        sptr_t a, b;
        line_byte_range(s, line, &a, &b);
        /* Keep the trailing newline (if any) so the line structure stays intact. */
        sptr_t eol = scintilla_send_message(s, SCI_GETLINEENDPOSITION, line, 0);
        scintilla_send_message(s, SCI_DELETERANGE, a, eol - a);
        const char *repl = (i < clip_count && clip_lines[i]) ? clip_lines[i] : "";
        scintilla_send_message(s, SCI_INSERTTEXT, a, (sptr_t)repl);
    }
    scintilla_send_message(s, SCI_ENDUNDOACTION, 0, 0);
    g_array_free(lines, TRUE);
    g_strfreev(clip_lines);
    g_free(clip);
}
static void action_bookmark_paste_lines(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
    gdk_clipboard_read_text_async(cb, NULL, on_bookmark_paste_ready, NULL);
}

/* Invert: every bookmarked line becomes un-bookmarked, every un-bookmarked
 * line becomes bookmarked. */
static void action_bookmark_inverse(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    ensure_bookmark_margin(sci);
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t n = scintilla_send_message(s, SCI_GETLINECOUNT, 0, 0);
    sptr_t mask = 1 << NPP_BOOKMARK_MARKER;
    for (int line = 0; line < (int)n; line++) {
        sptr_t mk = scintilla_send_message(s, SCI_MARKERGET, line, 0);
        if (mk & mask)
            scintilla_send_message(s, SCI_MARKERDELETE, line, NPP_BOOKMARK_MARKER);
        else
            scintilla_send_message(s, SCI_MARKERADD,    line, NPP_BOOKMARK_MARKER);
    }
}

/* ──────────────────────────────────────────────────────────────────────
 * G13 Mark / Style system (5 colour-coded indicators)
 *
 * Indicators 21–25 with fixed colours. Mark All highlights every
 * occurrence of the current selection across the doc.
 * ────────────────────────────────────────────────────────────────────── */

/* npplnx-8pu.12 — style k (0..4) maps DESCENDING to 25..21 (Windows
 * EXT1..5); the old ascending base-21 order was reversed vs Windows/macOS. */
#define NPP_MARK_INDIC(k) NPP_INDIC_MARK_STYLE(k)
/* Yellow, green, blue, red-orange, purple — match macOS palette. */
static const int kMarkColours[5] = {
    0x00DFFF,  /* yellow (BGR) */
    0x00A050,  /* green */
    0xFF8060,  /* blue */
    0x4040C0,  /* red */
    0xA060A0,  /* purple */
};
static void ensure_mark_indicators(GtkWidget *sci) {
    if (!sci) return;
    if (g_object_get_data(G_OBJECT(sci), "npp-mk-init")) return;
    ScintillaObject *s = SCINTILLA(sci);
    for (int k = 0; k < 5; k++) {
        int ind = NPP_MARK_INDIC(k);
        scintilla_send_message(s, SCI_INDICSETSTYLE, ind, INDIC_ROUNDBOX);
        scintilla_send_message(s, SCI_INDICSETFORE,  ind, kMarkColours[k]);
        scintilla_send_message(s, SCI_INDICSETALPHA, ind, 100);
        scintilla_send_message(s, SCI_INDICSETUNDER, ind, 1);
    }
    g_object_set_data(G_OBJECT(sci), "npp-mk-init", GINT_TO_POINTER(1));
}
static void mark_all_with(int slot) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ensure_mark_indicators(sci);
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t ss = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t se = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (ss == se) return;
    sptr_t need = se - ss;
    if (need < 1 || need > 500) return;
    char *needle = g_malloc((gsize)need + 1);
    struct Sci_TextRangeFull tr = {{ss, se}, needle};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);

    int ind = NPP_MARK_INDIC(slot);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, ind, 0);
    scintilla_send_message(s, SCI_INDICATORCLEARRANGE, 0, doc_len);
    scintilla_send_message(s, SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE, 0);
    sptr_t cur = 0;
    while (cur < doc_len) {
        scintilla_send_message(s, SCI_SETTARGETRANGE, cur, doc_len);
        sptr_t hit = scintilla_send_message(s, SCI_SEARCHINTARGET, (uptr_t)need, (sptr_t)needle);
        if (hit < 0) break;
        sptr_t end = scintilla_send_message(s, SCI_GETTARGETEND, 0, 0);
        scintilla_send_message(s, SCI_INDICATORFILLRANGE, hit, end - hit);
        cur = end;
    }
    g_free(needle);
}
static void clear_mark_slot(int slot) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    int ind = NPP_MARK_INDIC(slot);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, ind, 0);
    scintilla_send_message(s, SCI_INDICATORCLEARRANGE, 0, doc_len);
}

#define MARK_ACTIONS(SLOT) \
    static void action_mark_all_##SLOT(GSimpleAction *a, GVariant *p, gpointer u){\
        (void)a;(void)p;(void)u; mark_all_with(SLOT); } \
    static void action_clear_mark_##SLOT(GSimpleAction *a, GVariant *p, gpointer u){\
        (void)a;(void)p;(void)u; clear_mark_slot(SLOT); }
MARK_ACTIONS(0) MARK_ACTIONS(1) MARK_ACTIONS(2) MARK_ACTIONS(3) MARK_ACTIONS(4)
#undef MARK_ACTIONS

static void action_clear_all_marks(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    for (int k = 0; k < 5; k++) clear_mark_slot(k);
}

/* Q-fix Search → Style One Token (5 colours).
 * Like mark_all_with but adds the indicator ONLY at the selected range,
 * leaving other matches alone — matches macOS styleOneToken: behaviour. */
static void style_one_with(int slot) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ensure_mark_indicators(sci);
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t ss = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t se = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (ss == se) return;
    int ind = NPP_MARK_INDIC(slot);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, ind, 0);
    scintilla_send_message(s, SCI_INDICATORFILLRANGE, ss, se - ss);
}
#define STYLE_ONE(SLOT) \
    static void action_style_one_##SLOT(GSimpleAction *a, GVariant *p, gpointer u){\
        (void)a;(void)p;(void)u; style_one_with(SLOT); }
STYLE_ONE(0) STYLE_ONE(1) STYLE_ONE(2) STYLE_ONE(3) STYLE_ONE(4)
#undef STYLE_ONE

/* Q-fix Search → Copy Styled Text (5 colours).
 * Walks the document collecting every range covered by indicator <slot>
 * and concatenates them onto the clipboard, newline-separated. */
static void copy_styled_with(int slot) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    int ind = NPP_MARK_INDIC(slot);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    GString *out = g_string_new(NULL);
    sptr_t pos = 0;
    while (pos < doc_len) {
        sptr_t start = scintilla_send_message(s, SCI_INDICATORSTART, ind, pos);
        sptr_t end   = scintilla_send_message(s, SCI_INDICATOREND,   ind, pos);
        int on = (int)scintilla_send_message(s, SCI_INDICATORVALUEAT, ind, pos);
        if (on && end > start) {
            sptr_t n = end - start;
            char *buf = g_malloc(n + 1);
            struct Sci_TextRangeFull tr = {{start, end}, buf};
            scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
            if (out->len > 0) g_string_append_c(out, '\n');
            g_string_append_len(out, buf, n);
            g_free(buf);
        }
        if (end <= pos) pos++; else pos = end;
    }
    if (out->len > 0)
        npp_clipboard_set_text(out->str);
    g_string_free(out, TRUE);
}
#define COPY_STYLED(SLOT) \
    static void action_copy_styled_##SLOT(GSimpleAction *a, GVariant *p, gpointer u){\
        (void)a;(void)p;(void)u; copy_styled_with(SLOT); }
COPY_STYLED(0) COPY_STYLED(1) COPY_STYLED(2) COPY_STYLED(3) COPY_STYLED(4)
#undef COPY_STYLED

/* Q-fix Search → Jump to Next/Previous Styled Token (across all 5 slots). */
static int any_mark_indicator_at(GtkWidget *sci, sptr_t pos) {
    ScintillaObject *s = SCINTILLA(sci);
    for (int k = 0; k < 5; k++) {
        int ind = NPP_MARK_INDIC(k);
        if (scintilla_send_message(s, SCI_INDICATORVALUEAT, ind, pos))
            return ind;
    }
    return -1;
}
static void jump_styled(int direction) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t pos     = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    sptr_t cursor  = pos + direction;
    while (cursor >= 0 && cursor < doc_len) {
        if (any_mark_indicator_at(sci, cursor) >= 0) {
            scintilla_send_message(s, SCI_GOTOPOS, (uptr_t)cursor, 0);
            scintilla_send_message(s, SCI_SCROLLCARET, 0, 0);
            return;
        }
        cursor += direction;
    }
}
static void action_jump_styled_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; jump_styled(+1);
}
static void action_jump_styled_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; jump_styled(-1);
}
/* GAP-55 — Search ▸ Next/Previous Search Result (F4 / Shift+F4). */
static void action_search_result_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!searchresults_nav(+1)) npp_beep();
}
static void action_search_result_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!searchresults_nav(-1)) npp_beep();
}

/* Q-fix Search → Find (Volatile) Next/Previous.
 * Macros equivalent: take the word at caret as the needle without opening
 * the Find dialog, then move to the next/previous match. */
/* GAP-163d — macOS selectAndFindNext/Previous (EditorView.mm:6548):
 * search the SELECTION (falling back to the word at the caret, which
 * gets selected first), match-case, wrap around, and reveal the hit
 * CENTERED. The shared find-dialog state is never touched. */
static void volatile_find(int direction) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t ss = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t se = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    if (ss == se) {
        sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
        ss = scintilla_send_message(s, SCI_WORDSTARTPOSITION, (uptr_t)pos, TRUE);
        se = scintilla_send_message(s, SCI_WORDENDPOSITION,   (uptr_t)pos, TRUE);
        if (ss == se) return;
        scintilla_send_message(s, SCI_SETSEL, (uptr_t)ss, se);
    }
    sptr_t n = se - ss;
    char *word = g_malloc(n + 1);
    struct Sci_TextRangeFull tr = {{ss, se}, word};
    scintilla_send_message(s, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE, 0);
    sptr_t hit = -1;
    if (direction > 0) {
        scintilla_send_message(s, SCI_SETTARGETRANGE, se, doc_len);
        hit = scintilla_send_message(s, SCI_SEARCHINTARGET, (uptr_t)n, (sptr_t)word);
        if (hit < 0) {   /* wrap */
            scintilla_send_message(s, SCI_SETTARGETRANGE, 0, se);
            hit = scintilla_send_message(s, SCI_SEARCHINTARGET, (uptr_t)n, (sptr_t)word);
        }
    } else {
        scintilla_send_message(s, SCI_SETTARGETRANGE, ss, 0);
        hit = scintilla_send_message(s, SCI_SEARCHINTARGET, (uptr_t)n, (sptr_t)word);
        if (hit < 0) {   /* wrap */
            scintilla_send_message(s, SCI_SETTARGETRANGE, doc_len, ss);
            hit = scintilla_send_message(s, SCI_SEARCHINTARGET, (uptr_t)n, (sptr_t)word);
        }
    }
    if (hit >= 0) {
        sptr_t end = scintilla_send_message(s, SCI_GETTARGETEND, 0, 0);
        scintilla_send_message(s, SCI_SETSEL, (uptr_t)hit, end);
        /* Centered reveal. */
        sptr_t line = scintilla_send_message(s, SCI_LINEFROMPOSITION, (uptr_t)hit, 0);
        sptr_t vis  = scintilla_send_message(s, SCI_VISIBLEFROMDOCLINE, (uptr_t)line, 0);
        sptr_t page = scintilla_send_message(s, SCI_LINESONSCREEN, 0, 0);
        sptr_t first = vis - page / 2;
        if (first < 0) first = 0;
        scintilla_send_message(s, SCI_SETFIRSTVISIBLELINE, (uptr_t)first, 0);
        scintilla_send_message(s, SCI_SCROLLCARET, 0, 0);
    } else {
        npp_beep();
    }
    g_free(word);
}
static void action_find_volatile_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; volatile_find(+1);
}
static void action_find_volatile_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; volatile_find(-1);
}

/* ──────────────────────────────────────────────────────────────────────
 * G22 Incremental search bar (Ctrl+I) — GAP-142: full macOS
 * IncrementalSearchBar.mm parity. Find: label + entry + ◀/▶ + Match
 * Case + red "Not found" status + ✕. Typing highlights EVERY match
 * (indicator 28, green ROUNDBOX — EditorView highlightAllMatches) and
 * selects the next one; Enter/Shift+Enter and the arrows step; Esc/✕
 * clears the highlights and dismisses.
 * ────────────────────────────────────────────────────────────────────── */

#define ISEARCH_INDICATOR NPP_INDIC_INC_SEARCH /* npp_scintilla_ids.h */

static GtkWidget *g_isearch_revealer = NULL;
static GtkWidget *g_isearch_entry    = NULL;
static GtkWidget *g_isearch_case     = NULL;
static GtkWidget *g_isearch_status   = NULL;

static void isearch_clear_highlights(void) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, ISEARCH_INDICATOR, 0);
    scintilla_send_message(s, SCI_INDICATORCLEARRANGE, 0,
        scintilla_send_message(s, SCI_GETLENGTH, 0, 0));
}

/* EditorView.mm highlightAllMatches: green semi-transparent round box
 * on every occurrence (colour value passed to Scintilla verbatim). */
static void isearch_highlight_all(const char *needle, gboolean mc) {
    GtkWidget *sci = current_sci(); if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    sptr_t doc_len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    scintilla_send_message(s, SCI_SETINDICATORCURRENT, ISEARCH_INDICATOR, 0);
    scintilla_send_message(s, SCI_INDICATORCLEARRANGE, 0, doc_len);
    if (!needle || !*needle) return;

    scintilla_send_message(s, SCI_INDICSETSTYLE, ISEARCH_INDICATOR,
                           INDIC_ROUNDBOX);
    scintilla_send_message(s, SCI_INDICSETFORE,  ISEARCH_INDICATOR, 0x00AA44);
    scintilla_send_message(s, SCI_INDICSETALPHA, ISEARCH_INDICATOR, 80);
    scintilla_send_message(s, SCI_SETSEARCHFLAGS,
                           mc ? SCFIND_MATCHCASE : 0, 0);
    sptr_t pos = 0;
    size_t n = strlen(needle);
    while (pos < doc_len) {
        scintilla_send_message(s, SCI_SETTARGETRANGE, (uptr_t)pos, doc_len);
        sptr_t found = scintilla_send_message(s, SCI_SEARCHINTARGET,
                                              (uptr_t)n, (sptr_t)needle);
        if (found < 0) break;
        sptr_t end = scintilla_send_message(s, SCI_GETTARGETEND, 0, 0);
        scintilla_send_message(s, SCI_INDICATORFILLRANGE, (uptr_t)found,
                               end - found);
        pos = (end > found) ? end : found + 1;
    }
}

/* Cocoa ScintillaView findAndHighlightText: anchor a forward search at
 * the selection END (incremental typing keeps matching in place), wrap
 * from the top, restore the old selection on a miss. One deliberate
 * divergence: the Cocoa original wraps a BACKWARD search with
 * SCI_SEARCHNEXT from the doc end (an upstream bug — backward wrap
 * never matches there); we use SCI_SEARCHPREV so it works. */
static gboolean isearch_find(const char *needle, gboolean mc, int direction) {
    GtkWidget *sci = current_sci(); if (!sci) return FALSE;
    ScintillaObject *s = SCINTILLA(sci);
    guint flags = mc ? SCFIND_MATCHCASE : 0;
    sptr_t sel_a = scintilla_send_message(s, SCI_GETSELECTIONSTART, 0, 0);
    sptr_t sel_b = scintilla_send_message(s, SCI_GETSELECTIONEND,   0, 0);
    sptr_t hit;
    if (direction > 0) {
        scintilla_send_message(s, SCI_SETSELECTIONSTART, (uptr_t)sel_b, 0);
        scintilla_send_message(s, SCI_SEARCHANCHOR, 0, 0);
        hit = scintilla_send_message(s, SCI_SEARCHNEXT, flags,
                                     (sptr_t)needle);
        if (hit < 0) {
            scintilla_send_message(s, SCI_SETSELECTIONSTART, 0, 0);
            scintilla_send_message(s, SCI_SEARCHANCHOR, 0, 0);
            hit = scintilla_send_message(s, SCI_SEARCHNEXT, flags,
                                         (sptr_t)needle);
        }
    } else {
        scintilla_send_message(s, SCI_SEARCHANCHOR, 0, 0);
        hit = scintilla_send_message(s, SCI_SEARCHPREV, flags,
                                     (sptr_t)needle);
        if (hit < 0) {
            scintilla_send_message(s, SCI_SETSELECTIONSTART,
                (uptr_t)scintilla_send_message(s, SCI_GETLENGTH, 0, 0), 0);
            scintilla_send_message(s, SCI_SEARCHANCHOR, 0, 0);
            hit = scintilla_send_message(s, SCI_SEARCHPREV, flags,
                                         (sptr_t)needle);
        }
    }
    if (hit >= 0) {
        scintilla_send_message(s, SCI_SCROLLCARET, 0, 0);
        return TRUE;
    }
    scintilla_send_message(s, SCI_SETSELECTIONSTART, (uptr_t)sel_a, 0);
    scintilla_send_message(s, SCI_SETSELECTIONEND,   (uptr_t)sel_b, 0);
    return FALSE;
}

static void isearch_set_status(gboolean found) {
    if (!g_isearch_status) return;
    if (found)
        gtk_label_set_text(GTK_LABEL(g_isearch_status), "");
    else  /* macOS red (0.9, 0, 0) */
        gtk_label_set_markup(GTK_LABEL(g_isearch_status),
            "<span foreground=\"#E60000\">Not found</span>");
}

/* MWC incrementalSearchBar:findText:matchCase:forward: — highlight all,
 * step to the next/prev one, post "Not found" in red on a miss. */
static void isearch_run(int direction) {
    if (!g_isearch_entry) return;
    /* GtkSearchEntry is NOT a GtkEntry in GTK4 — go through GtkEditable
     * (the old GTK_ENTRY cast made the stub bar a silent no-op). */
    const char *needle =
        gtk_editable_get_text(GTK_EDITABLE(g_isearch_entry));
    gboolean mc = gtk_toggle_button_get_active(
        GTK_TOGGLE_BUTTON(g_isearch_case));
    if (!needle || !*needle) {
        isearch_clear_highlights();
        isearch_set_status(TRUE);
        return;
    }
    isearch_highlight_all(needle, mc);
    isearch_set_status(isearch_find(needle, mc, direction));
}

static void isearch_close(void) {
    isearch_clear_highlights();
    isearch_set_status(TRUE);
    gtk_revealer_set_reveal_child(GTK_REVEALER(g_isearch_revealer), FALSE);
    GtkWidget *sci = current_sci(); if (sci) gtk_widget_grab_focus(sci);
}

static void on_isearch_changed(GtkEntry *e, gpointer u) {
    (void)e; (void)u;
    isearch_run(+1);
}
static void on_isearch_case_toggled(GtkToggleButton *b, gpointer u) {
    (void)b; (void)u;
    isearch_run(+1);   /* macOS optionChanged: re-runs the live search */
}
static void on_isearch_next(GtkButton *b, gpointer u) {
    (void)b; (void)u;
    isearch_run(+1);
}
static void on_isearch_prev(GtkButton *b, gpointer u) {
    (void)b; (void)u;
    isearch_run(-1);
}
static void on_isearch_close_clicked(GtkButton *b, gpointer u) {
    (void)b; (void)u;
    isearch_close();
}
static gboolean on_isearch_keypress(GtkEventControllerKey *ctl, guint keyval,
                                    guint keycode, GdkModifierType state,
                                    gpointer u) {
    (void)ctl; (void)keycode; (void)u;
    if (keyval == GDK_KEY_Escape) {
        isearch_close();
        return TRUE;
    }
    if (keyval == GDK_KEY_Return) {
        isearch_run((state & GDK_SHIFT_MASK) ? -1 : +1);
        return TRUE;
    }
    return FALSE;
}
/* Esc anywhere inside the bar (Match Case, arrows…) closes it — macOS
 * cancelOperation: reaches the bar from any first responder in it. */
static gboolean on_isearch_bar_escape(GtkEventControllerKey *ctl,
                                      guint keyval, guint keycode,
                                      GdkModifierType state, gpointer u) {
    (void)ctl; (void)keycode; (void)state; (void)u;
    if (keyval == GDK_KEY_Escape) {
        isearch_close();
        return TRUE;
    }
    return FALSE;
}
static void action_incremental_search(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_isearch_revealer) return;
    gtk_revealer_set_reveal_child(GTK_REVEALER(g_isearch_revealer), TRUE);
    gtk_widget_grab_focus(g_isearch_entry);
    /* macOS: an NSTextField selects its text on becoming first
     * responder — retyping replaces the previous needle. */
    gtk_editable_select_region(GTK_EDITABLE(g_isearch_entry), 0, -1);
}

/* ──────────────────────────────────────────────────────────────────────
 * G15 Command Palette (Ctrl+Shift+P)
 *
 * Floating dialog enumerating all GActions; fuzzy filter + arrow nav.
 * ────────────────────────────────────────────────────────────────────── */

/* GAP-63 — the palette indexes the MENU TREE (like macOS
 * CommandPalettePanel): every leaf menu item becomes an entry carrying
 * its localized label, a "File ▸ Open Recent" breadcrumb path, the
 * detailed action name (for accel lookup + target-aware activation),
 * and its shortcut label. Matching is typo-tolerant fuzzy (the shared
 * rapidfuzz engine), ranked by score. */
#include "fuzzy_bridge.h"

typedef struct {
    char  *detailed;    /* "app.tab-goto(3)" — activation + accel lookup */
    char  *label;       /* localized item title                          */
    char  *path;        /* breadcrumb "Edit ▸ Line Operations" (or "")   */
    char  *accel;       /* "Ctrl+S" or NULL                              */
    char  *haystack;    /* casefolded "path label" for matching          */
    double score;       /* fuzzy score of the current query              */
} CmdEntry;
static GArray *g_cmd_entries = NULL;
static GtkWidget *g_cmd_dialog = NULL;
static GtkWidget *g_cmd_search = NULL;
static GtkWidget *g_cmd_list   = NULL;

/* Defined in the menu-construction section below (tentative decl). */
static GMenuModel *g_menu_english;

static void cmd_entry_clear(CmdEntry *e) {
    g_free(e->detailed); g_free(e->label); g_free(e->path);
    g_free(e->accel); g_free(e->haystack);
}

/* Strip the "_" mnemonic markers menu labels carry. */
static char *cmd_strip_mnemonic(const char *label) {
    GString *s = g_string_sized_new(strlen(label));
    for (const char *p = label; *p; p++)
        if (*p != '_') g_string_append_c(s, *p);
    return g_string_free(s, FALSE);
}

static void cmd_index_menu(GMenuModel *model, const char *path) {
    int n = g_menu_model_get_n_items(model);
    for (int i = 0; i < n; i++) {
        gchar *raw = NULL;
        g_menu_model_get_item_attribute(model, i, "label", "s", &raw);
        gchar *label = raw ? cmd_strip_mnemonic(i18n_translate(raw)) : NULL;

        GMenuModel *section = g_menu_model_get_item_link(model, i,
                                                         G_MENU_LINK_SECTION);
        GMenuModel *submenu = g_menu_model_get_item_link(model, i,
                                                         G_MENU_LINK_SUBMENU);
        if (section) {
            cmd_index_menu(section, path);          /* same breadcrumb */
            g_object_unref(section);
        } else if (submenu) {
            gchar *sub_path = (label && *label)
                ? (*path ? g_strdup_printf("%s \342\226\270 %s", path, label)
                         : g_strdup(label))
                : g_strdup(path);
            cmd_index_menu(submenu, sub_path);
            g_free(sub_path);
            g_object_unref(submenu);
        } else if (label && *label) {
            gchar *action = NULL;
            g_menu_model_get_item_attribute(model, i, "action", "s", &action);
            if (action) {
                GVariant *target = g_menu_model_get_item_attribute_value(
                    model, i, "target", NULL);
                gchar *detailed;
                if (target) {
                    gchar *tstr = g_variant_print(target, FALSE);
                    detailed = g_strdup_printf("%s(%s)", action, tstr);
                    g_free(tstr);
                    g_variant_unref(target);
                } else {
                    detailed = g_strdup(action);
                }

                gchar *accel = NULL;
                gchar **accels = gtk_application_get_accels_for_action(
                    GTK_APPLICATION(g_app), detailed);
                if (accels && accels[0] && *accels[0]) {
                    guint kv = 0;
                    GdkModifierType mods = 0;
                    gtk_accelerator_parse(accels[0], &kv, &mods);
                    if (kv) accel = gtk_accelerator_get_label(kv, mods);
                }
                if (accels) g_strfreev(accels);

                gchar *hay_src = *path
                    ? g_strdup_printf("%s %s", path, label)
                    : g_strdup(label);
                CmdEntry e = {
                    .detailed = detailed,
                    .label    = g_strdup(label),
                    .path     = g_strdup(path),
                    .accel    = accel,
                    .haystack = g_utf8_casefold(hay_src, -1),
                    .score    = 0.0,
                };
                g_free(hay_src);
                g_array_append_val(g_cmd_entries, e);
                g_free(action);
            }
        }
        g_free(label);
        g_free(raw);
    }
}

static void cmd_populate(void) {
    if (!g_app || !g_menu_english) return;
    if (g_cmd_entries) {
        for (guint i = 0; i < g_cmd_entries->len; i++)
            cmd_entry_clear(&g_array_index(g_cmd_entries, CmdEntry, i));
        g_array_set_size(g_cmd_entries, 0);
    } else {
        g_cmd_entries = g_array_new(FALSE, FALSE, sizeof(CmdEntry));
    }
    cmd_index_menu(g_menu_english, "");
}

static gint cmd_score_cmp(gconstpointer a, gconstpointer b) {
    const CmdEntry *ea = a, *eb = b;
    if (ea->score != eb->score) return (ea->score > eb->score) ? -1 : 1;
    return 0;   /* stable sort keeps menu order for ties */
}

static void cmd_refresh_list(const char *query) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(g_cmd_list));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);

    /* Score every entry; empty query shows everything in menu order. */
    gboolean filtering = (query && *query);
    if (filtering) {
        NppFuzzyQuery *q = npp_fuzzy_query_new(query, FALSE);
        for (guint i = 0; i < g_cmd_entries->len; i++) {
            CmdEntry *e = &g_array_index(g_cmd_entries, CmdEntry, i);
            int b0, b1; double sc = 0.0;
            e->score = (q && npp_fuzzy_query_score(q, e->haystack,
                            (int)strlen(e->haystack), &b0, &b1, &sc))
                       ? sc : 0.0;
        }
        if (q) npp_fuzzy_query_free(q);
        g_array_sort(g_cmd_entries, cmd_score_cmp);
    }

    int shown = 0;
    for (guint i = 0; i < g_cmd_entries->len && shown < 50; i++) {
        CmdEntry *e = &g_array_index(g_cmd_entries, CmdEntry, i);
        if (filtering && e->score <= 0.0) continue;

        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_margin_start(h, 8);
        gtk_widget_set_margin_end(h, 8);
        gtk_widget_set_margin_top(h, 4);
        gtk_widget_set_margin_bottom(h, 4);

        GtkWidget *lbl = gtk_label_new(e->label);
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        npp_box_pack(GTK_BOX(h), lbl, FALSE, 0);

        if (e->path && *e->path) {
            GtkWidget *crumb = gtk_label_new(NULL);
            gchar *esc = g_markup_escape_text(e->path, -1);
            gchar *m = g_strdup_printf("<span size='small' alpha='55%%'>%s</span>", esc);
            gtk_label_set_markup(GTK_LABEL(crumb), m);
            g_free(m); g_free(esc);
            gtk_widget_set_halign(crumb, GTK_ALIGN_START);
            npp_box_pack(GTK_BOX(h), crumb, FALSE, 0);
        }

        if (e->accel) {
            GtkWidget *acc = gtk_label_new(NULL);
            gchar *esc = g_markup_escape_text(e->accel, -1);
            gchar *m = g_strdup_printf("<span size='small' alpha='70%%'>%s</span>", esc);
            gtk_label_set_markup(GTK_LABEL(acc), m);
            g_free(m); g_free(esc);
            gtk_widget_set_halign(acc, GTK_ALIGN_END);
            gtk_widget_set_hexpand(acc, TRUE);
            npp_box_pack(GTK_BOX(h), acc, TRUE, 0);
        }

        gtk_container_add(GTK_CONTAINER(row), h);
        g_object_set_data_full(G_OBJECT(row), "action-name",
                               g_strdup(e->detailed), g_free);
        gtk_list_box_insert(GTK_LIST_BOX(g_cmd_list), row, -1);
        shown++;
    }
    gtk_widget_show_all(g_cmd_list);
    GtkListBoxRow *first = gtk_list_box_get_row_at_index(GTK_LIST_BOX(g_cmd_list), 0);
    if (first) gtk_list_box_select_row(GTK_LIST_BOX(g_cmd_list), first);
}
static void cmd_on_search_changed(GtkEntry *e, gpointer u) {
    (void)u;
    cmd_refresh_list(gtk_entry_get_text(e));
}
static void cmd_activate_selected(void) {
    GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(g_cmd_list));
    if (!row) return;
    const char *detailed = g_object_get_data(G_OBJECT(row), "action-name");
    if (!detailed) return;
    gtk_widget_hide(g_cmd_dialog);
    /* The dialog steals focus; restore to editor first, then activate so
     * focus-aware actions (incremental search, etc.) target the editor. */
    GtkWidget *sci = current_sci(); if (sci) gtk_widget_grab_focus(sci);
    /* GAP-63 — entries come from the menu tree, so they may carry a
     * target ("tab-goto(3)", "macro-play-named(0)"). */
    gchar *name = NULL;
    GVariant *target = NULL;
    const char *plain = g_str_has_prefix(detailed, "app.") ? detailed + 4
                                                           : detailed;
    if (g_action_parse_detailed_name(plain, &name, &target, NULL)) {
        g_action_group_activate_action(G_ACTION_GROUP(g_app), name, target);
        if (target) g_variant_unref(target);
        g_free(name);
    }
}
static void cmd_on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer u) {
    (void)box; (void)row; (void)u;
    cmd_activate_selected();
}
static gboolean cmd_on_entry_keypress(GtkEventControllerKey *ctl, guint keyval,
                                      guint keycode, GdkModifierType state,
                                      gpointer u) {
    (void)ctl; (void)keycode; (void)state; (void)u;
    if (keyval == GDK_KEY_Escape) { gtk_widget_set_visible(g_cmd_dialog, FALSE); return TRUE; }
    if (keyval == GDK_KEY_Return) { cmd_activate_selected(); return TRUE; }
    if (keyval == GDK_KEY_Down) {
        GtkListBoxRow *cur = gtk_list_box_get_selected_row(GTK_LIST_BOX(g_cmd_list));
        int idx = cur ? gtk_list_box_row_get_index(cur) : -1;
        GtkListBoxRow *nxt = gtk_list_box_get_row_at_index(GTK_LIST_BOX(g_cmd_list), idx + 1);
        if (nxt) gtk_list_box_select_row(GTK_LIST_BOX(g_cmd_list), nxt);
        return TRUE;
    }
    if (keyval == GDK_KEY_Up) {
        GtkListBoxRow *cur = gtk_list_box_get_selected_row(GTK_LIST_BOX(g_cmd_list));
        int idx = cur ? gtk_list_box_row_get_index(cur) : 0;
        if (idx > 0) {
            GtkListBoxRow *prv = gtk_list_box_get_row_at_index(GTK_LIST_BOX(g_cmd_list), idx - 1);
            if (prv) gtk_list_box_select_row(GTK_LIST_BOX(g_cmd_list), prv);
        }
        return TRUE;
    }
    return FALSE;
}
/* ──────────────────────────────────────────────────────────────────────
 * G17 Large File Restriction (macOS Phases 1–2.6)
 *
 * For files above the threshold, prompt the user before loading. Loaded
 * docs get an "is_large" flag (via g_object_set_data on sci) so features
 * like wrap / autocomplete / smart-highlight can short-circuit.
 * ────────────────────────────────────────────────────────────────────── */

/* GAP-148 — the large-file guard dialog, marking, no-wrap, lexer and
 * undo gating all moved into editor_open_path (the choke point every
 * open path funnels through). main_large_file_allows below reads the
 * per-widget flags it stamps. */

/* Public helper for other modules to check large-file allow flags. */
gboolean main_large_file_allows(GtkWidget *sci, const char *feature) {
    if (!sci) return TRUE;
    if (!g_object_get_data(G_OBJECT(sci), "npp-is-large")) return TRUE;
    if (!feature) return FALSE;
    const char *key = NULL;
    if      (!strcmp(feature, "autocomplete")) key = "npp-lf-allow-ac";
    else if (!strcmp(feature, "smarthilite"))  key = "npp-lf-allow-sh";
    else if (!strcmp(feature, "bracematch"))   key = "npp-lf-allow-bm";
    else if (!strcmp(feature, "urlclick"))     key = "npp-lf-allow-url";
    if (!key) return FALSE;
    return g_object_get_data(G_OBJECT(sci), key) != NULL;
}

/* ──────────────────────────────────────────────────────────────────────
 * G20 Tab pinning + color coding
 *
 * State lives on the Scintilla widget via g_object_set_data so we don't
 * have to modify the grafted NppDoc struct in editor.h.
 * ────────────────────────────────────────────────────────────────────── */

/* Pinning is owned by editor.c (NppDoc.pinned) — the macOS pin icon, the
 * hidden ×, the close block, and the Document List all read that one
 * field. These thin wrappers keep the rest of main.c unchanged. */
static gboolean tab_is_pinned(GtkWidget *sci) {
    return editor_tab_pinned(sci);
}
static void tab_set_pinned(GtkWidget *sci, gboolean pin) {
    editor_set_tab_pinned(sci, pin);
}
static void action_tab_pin_toggle(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *sci = current_sci(); if (!sci) return;
    tab_set_pinned(sci, !tab_is_pinned(sci));
}

static void action_tab_set_color(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a; (void)u;
    int slot = g_variant_get_int32(p);   /* 0 = clear, 1..5 = colour */
    GtkWidget *sci = current_sci(); if (!sci) return;
    editor_set_tab_color(sci, slot);     /* NppDoc.color_tag is the truth */
}

/* #3 split views — move/clone the focused editor to a secondary view. */
static void action_move_vview(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_to_view(TRUE); }
static void action_move_hview(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_move_to_view(FALSE); }
static void action_clone_vview(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_clone_to_view(TRUE); }
static void action_clone_hview(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_clone_to_view(FALSE); }
static void action_reset_view(GSimpleAction *a, GVariant *p, gpointer u)
{ (void)a;(void)p;(void)u; editor_reset_view(); }

/* Install CSS for tab colours once. */
static void install_tab_color_css(void) {
    /* Reusable provider — re-running on a light/dark switch restyles the
     * editor tab strip in place (a fresh provider each call would stack). */
    static GtkCssProvider *p = NULL;
    gboolean first_install = (p == NULL);
    if (first_install) p = gtk_css_provider_new();
    GString *css = g_string_new(
        /* Per-tab colour: a 3px stripe along the top of the tab, matching
         * macOS NppTabBar (tabColorForId). The .tab-color-N class is set
         * by editor_apply_tab_color() on the GtkNotebook `tab` node; an
         * inset box-shadow paints the stripe without disturbing layout.
         * Colours are the exact macOS palette (yellow/green/blue/orange/
         * pink). */
        /* Each colour is given for both the inactive tab and (with an
         * extra :checked, so it out-specifies the active-tab orange
         * `tab:checked` rule further down) the active tab — a coloured
         * tab keeps its colour whether active or not, like macOS. */
        /* GAP-32 — multi-row strip (flowbox) tabs: same stripe palette;
         * the .tab-color-N class lands on the flowboxchild (the parent
         * of the shared tab-box, mirroring the notebook `tab` node). */
        /* GH #16 — the wrapped strip must look IDENTICAL to the native
         * notebook tabs in BOTH light and dark. Its background, border,
         * radius, hover, active state and label colour are therefore driven
         * by the SAME rules as the native tabs, emitted in the if(!dark)/else
         * branches below via shared selector lists. Only the theme-independent
         * geometry stays here. (The old hardcoded light backgrounds looked
         * nothing like the real tabs and were white-on-white in dark mode.) */
        ".npp-tabstrip { padding: 2px; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab {\n"
        "  padding: 2px 6px; margin: 0; }\n"
        /* The close button must be de-themed here exactly as it is on the
         * notebook `tab` node below — without this the theme's 24px
         * button min-height drove the row and wrapped tabs rendered
         * TALLER than docked ones (user report 2026-08-13). macOS lays
         * wrap rows out with the same activeH/inactiveH as single-row
         * (NppTabBar _layoutWrapTabs, rowStep = activeH + 1), so the two
         * modes must be pixel-identical. */
        ".npp-tabstrip flowboxchild.npp-strip-tab button {\n"
        "  min-height: 0; min-width: 0; padding: 0; margin: 0; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab button,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab button:hover,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab button:active {\n"
        "  background-color: transparent; background-image: none;\n"
        "  box-shadow: none; border: none; }\n"
        /* Colour stripe: present whether the tab is active or not, and it
         * must out-specify the active-tab orange rule in the branches below
         * (mirrors the native `tab.tab-color-N:checked`), so the extra
         * .active-tab selector carries the same stripe for the active case. */
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-1,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-1.active-tab { box-shadow: inset 0 3px 0 0 #FCE386; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-2,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-2.active-tab { box-shadow: inset 0 3px 0 0 #A9F08C; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-3,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-3.active-tab { box-shadow: inset 0 3px 0 0 #7AC9F5; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-4,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-4.active-tab { box-shadow: inset 0 3px 0 0 #F5B67A; }\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-5,\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.tab-color-5.active-tab { box-shadow: inset 0 3px 0 0 #F08CF0; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-1,\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-1:checked { box-shadow: inset 0 3px 0 0 #FCE386; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-2,\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-2:checked { box-shadow: inset 0 3px 0 0 #A9F08C; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-3,\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-3:checked { box-shadow: inset 0 3px 0 0 #7AC9F5; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-4,\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-4:checked { box-shadow: inset 0 3px 0 0 #F5B67A; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-5,\n"
        "notebook.npp-editor-tabs > header > tabs > tab.tab-color-5:checked { box-shadow: inset 0 3px 0 0 #F08CF0; }\n"
        "notebook.npp-editor-tabs > header > tabs > tab button {"
        "  min-height: 0;"
        "  min-width: 0;"
        "  padding: 0;"
        "  margin: 0;"
        "}\n"
        /* The close button's hover highlight is baked into the icon
         * (closeTabButton_hoverIn.png) — suppress the theme's own button
         * background/shadow so only that tight rounded square shows. */
        "notebook.npp-editor-tabs > header > tabs > tab button,\n"
        "notebook.npp-editor-tabs > header > tabs > tab button:hover,\n"
        "notebook.npp-editor-tabs > header > tabs > tab button:active {"
        "  background-color: transparent;"
        "  background-image: none;"
        "  box-shadow: none;"
        "  border: none;"
        "}\n"
        /* GAP-102 — the trailing + ▾ ✕ controls now live in the toolbar
         * (macOS kTBTabControls), not in the notebook header, so no editor
         * tab strip carries an action widget and every view's header
         * measures identically. Keep them visually flat like the rest of
         * the toolbar. */
        ".npp-tab-controls button,\n"
        ".npp-tab-controls menubutton > button {"
        "  padding: 2px 4px;"
        "  margin: 0;"
        "}\n"
        /* GAP-106 — the editor split divider drew a 1px grey hairline the
         * full height of the split, INCLUDING straight through the tab
         * strip, where it reads as a stray mark just left of the secondary
         * view's first tab. Make it transparent: the panes stay draggable
         * (the separator keeps its width, only the paint goes) and the two
         * editors are still clearly delimited by the secondary's line-number
         * margin. Scoped to .npp-editor-split so the side-panel dock's
         * GtkPaned chain (GAP-99) keeps its own dividers. */
        "paned.npp-editor-split > separator {"
        "  background-color: transparent;"
        "  background-image: none;"
        "}\n");

    /* GAP-105 — editor tab strip geometry. Scoped to .npp-editor-tabs so
     * Preferences / Plugin Admin / Find-dialog notebooks keep their default
     * theme tabs, and applied to BOTH the primary and split notebooks (they
     * share the class) so the two views always agree.
     *
     * Inactive tabs sit 3px lower (margin-top) and are 3px shorter than the
     * active tab — the macOS NppTabBar kActiveBoost = 3.0, preserved in both
     * appearance styles. No bottom margin: every tab sits flush on the
     * header's #cccccc base line.
     *
     * Heights are per-style, because the two styles use different box
     * metrics: Classic pads 2px/2px (painted = min-height + 5), while the
     * Tahoe rules in theme.c re-pad to 1px/1px (painted = min-height + 2)
     * and carry the boost in the margin as well (6px inactive / 3px active),
     * which is what keeps the bottoms flush there.
     *
     * Classic keeps its original metrics — 18/21 → 23px/26px painted, close
     * to macOS's 19px/22px. Tahoe runs a taller strip by request — 25/28 →
     * 27px/30px painted, i.e. a 30px active tab, which also restores the
     * ~34px strip the Modern panel title bar's 36px min-height was tuned
     * against (see theme.c .nextpad-panel-frame-titlebar). */
    const int tab_min    = (g_prefs.appearance_style == 1) ? 25 : 18;
    const int tab_min_on = tab_min + 3;          /* macOS kActiveBoost */
    g_string_append_printf(css,
        "notebook.npp-editor-tabs > header > tabs > tab {"
        "  min-height: %dpx;"
        "  padding-top: 2px;"
        "  padding-bottom: 2px;"
        "  margin: 3px 0 0 0;"
        "}\n"
        "notebook.npp-editor-tabs > header > tabs > tab:checked {"
        "  min-height: %dpx;"
        "  margin-top: 0;"
        "}\n"
        /* GAP-32 — the wrapped strip reuses the notebook's tab metrics so
         * a tab is the same height docked or wrapped (macOS parity: wrap
         * rows use the same activeH/inactiveH). The flowboxchild pads
         * 2px top/bottom like the `tab` node, so the same min-height
         * lands on the same painted height. */
        ".npp-tabstrip flowboxchild.npp-strip-tab {"
        "  min-height: %dpx;"
        "}\n"
        ".npp-tabstrip flowboxchild.npp-strip-tab.active-tab {"
        "  min-height: %dpx;"
        "}\n", tab_min, tab_min_on, tab_min, tab_min_on);

    /* macOS NppTabBar styling — light mode only; dark keeps the Yaru
     * theme tabs. Values mirror NppThemeManager: #f0f0f0 strip, white
     * active tab with a 3px orange (#fda640) top stripe, grey-gradient
     * inactive tabs, #949494 border, 3px rounded top corners. */
    GtkSettings *settings = gtk_settings_get_default();
    gboolean dark = FALSE;
    if (settings)
        g_object_get(settings, "gtk-application-prefer-dark-theme", &dark, NULL);
    if (!dark)
        g_string_append(css,
            /* The #cccccc base line is a border-top on the content
             * (stack) node, NOT a border on the header. The tabs are the
             * header's children and draw on top of the header's own
             * border, so a header border-bottom is covered wherever a tab
             * sits — only the empty area showed it. The stack is a sibling
             * laid out below the header, so the tabs cannot paint over its
             * border-top: the line then runs full width under every tab
             * and the empty area. box-shadow/border:none strip the theme's
             * own header/tabs separators so only this line shows. */
            "notebook.npp-editor-tabs > header {"
            "  background-color: #f0f0f0;"
            "  box-shadow: none;"
            "  border: none;"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs {"
            "  box-shadow: none;"
            "  border: none;"
            "}\n"
            "notebook.npp-editor-tabs > stack {"
            "  border-top: 1px solid #cccccc;"
            "}\n"
            /* GH #16 — the wrapped-strip container matches the tab header. */
            ".npp-tabstrip { background: #f0f0f0; }\n"
            /* Default tab text colour (lower specificity than tab-color-N);
             * GH #16 — shared with the wrapped-strip label. */
            "notebook.npp-editor-tabs > header > tabs > tab label,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab label { color: #262626; }\n"
            /* GH #16 — the strip tabs reuse the native tab look verbatim via
             * these shared selector lists (inactive / hover / active), so a
             * wrapped tab is pixel-for-colour identical to a docked one. */
            "notebook.npp-editor-tabs > header > tabs > tab,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab {"
            "  background-image: linear-gradient(to bottom, #dbdbdb, #cccccc);"
            "  border: 1px solid #949494;"
            "  border-bottom: none;"
            "  border-top-left-radius: 3px;"
            "  border-top-right-radius: 3px;"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs > tab:hover,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab:hover {"
            "  background-image: linear-gradient(to bottom, #e6e6e6, #dedede);"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs > tab:checked,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab.active-tab {"
            "  background-image: none;"
            "  background-color: #ffffff;"
            "  box-shadow: inset 0 3px 0 0 #fda640;"
            "}\n");
    else
        /* Dark-mode tab strip — mirrors the light block with dark values
         * so the tab bar follows the appearance toggle. */
        g_string_append(css,
            "notebook.npp-editor-tabs > header {"
            "  background-color: #2d2d2d;"
            "  box-shadow: none;"
            "  border: none;"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs {"
            "  box-shadow: none;"
            "  border: none;"
            "}\n"
            "notebook.npp-editor-tabs > stack {"
            "  border-top: 1px solid #454545;"
            "}\n"
            /* GH #16 — wrapped-strip container matches the dark tab header. */
            ".npp-tabstrip { background: #2d2d2d; }\n"
            "notebook.npp-editor-tabs > header > tabs > tab label,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab label { color: #d0d0d0; }\n"
            /* GH #16 — strip tabs reuse the native dark tab look verbatim. */
            "notebook.npp-editor-tabs > header > tabs > tab,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab {"
            "  background-image: linear-gradient(to bottom, #3c3c3c, #333333);"
            "  border: 1px solid #1f1f1f;"
            "  border-bottom: none;"
            "  border-top-left-radius: 3px;"
            "  border-top-right-radius: 3px;"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs > tab:hover,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab:hover {"
            "  background-image: linear-gradient(to bottom, #484848, #404040);"
            "}\n"
            "notebook.npp-editor-tabs > header > tabs > tab:checked,\n"
            ".npp-tabstrip flowboxchild.npp-strip-tab.active-tab {"
            "  background-image: none;"
            "  background-color: #1e1e1e;"
            "  box-shadow: inset 0 3px 0 0 #fda640;"
            "}\n");

    gtk_css_provider_load_from_data(p, css->str, -1);
    g_string_free(css, TRUE);
    if (first_install)
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(),
            GTK_STYLE_PROVIDER(p),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    /* p is a static singleton kept for the app lifetime — not unref'd. */
}

/* Re-apply the editor chrome (tab strip CSS + toolbar) after a light/dark
 * appearance switch — called from prefs.c appearance_apply_live(). */
void main_refresh_theme_chrome(void)
{
    install_tab_color_css();
    toolbar_apply_theme();
    editor_refresh_tab_chrome();   /* tab floppy / pin / close icons */
}

static void action_command_palette(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    if (!g_window) return;

    if (!g_cmd_dialog) {
        g_cmd_dialog = gtk_dialog_new();
        gtk_window_set_title(GTK_WINDOW(g_cmd_dialog), i18n_translate("Command Palette…"));
        gtk_window_set_transient_for(GTK_WINDOW(g_cmd_dialog), GTK_WINDOW(g_window));
        gtk_window_set_modal(GTK_WINDOW(g_cmd_dialog), TRUE);
        gtk_window_set_decorated(GTK_WINDOW(g_cmd_dialog), TRUE);
        gtk_window_set_default_size(GTK_WINDOW(g_cmd_dialog), 540, 420);

        GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(g_cmd_dialog));
        gtk_container_set_border_width(GTK_CONTAINER(content), 8);
        gtk_box_set_spacing(GTK_BOX(content), 8);

        g_cmd_search = gtk_search_entry_new();
        npp_box_pack(GTK_BOX(content), g_cmd_search, FALSE, 0);
        g_signal_connect(g_cmd_search, "search-changed",
                         G_CALLBACK(cmd_on_search_changed), NULL);
        {
            GtkEventController *kc = gtk_event_controller_key_new();
            g_signal_connect(kc, "key-pressed",
                             G_CALLBACK(cmd_on_entry_keypress), NULL);
            gtk_widget_add_controller(g_cmd_search, kc);
        }

        GtkWidget *scrolled = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                       GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
        g_cmd_list = gtk_list_box_new();
        gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(g_cmd_list), FALSE);
        g_signal_connect(g_cmd_list, "row-activated",
                         G_CALLBACK(cmd_on_row_activated), NULL);
        gtk_container_add(GTK_CONTAINER(scrolled), g_cmd_list);
        npp_box_pack(GTK_BOX(content), scrolled, TRUE, 0);
    }
    cmd_populate();
    /* GtkSearchEntry is not a GtkEntry in GTK4 — go through GtkEditable
     * directly (the GTK_ENTRY cast fired a GObject CRITICAL on open). */
    gtk_editable_set_text(GTK_EDITABLE(g_cmd_search), "");
    cmd_refresh_list("");
    gtk_widget_show_all(g_cmd_dialog);
    gtk_widget_grab_focus(g_cmd_search);
}

/* Edit ▸ Delete (macOS parity) — clear the selection / forward-delete. */
static void action_delete(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
    sci_send(SCI_CLEAR, 0, 0);
}

/* Generic stub for macOS menu items with no Linux backend yet. These
 * actions are registered so the menu items exist (full-fidelity layout)
 * but are disabled (greyed) right after registration — see
 * disable_stub_actions(). The body never runs while disabled. */
static void action_menu_stub(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u;
}

/* ── GAP-95 — items that were menu stubs, now real (macOS parity) ─── */

/* Edit ▸ Close All But Pinned (macOS closeAllButPinned). */
static void action_close_all_but_pinned(GSimpleAction *a, GVariant *p,
                                        gpointer u) {
    (void)a;(void)p;(void)u;
    editor_close_all_but_pinned();
}

/* Edit ▸ Clear Read-Only Flag — force Scintilla read-only OFF and clear
 * the per-doc user flag (macOS EditorView clearReadOnlyFlag). */
static void action_clear_readonly(GSimpleAction *a, GVariant *p,
                                  gpointer u) {
    (void)a;(void)p;(void)u;
    NppDoc *doc = editor_current_doc();
    if (!doc || !doc->sci) return;
    sci_send(SCI_SETREADONLY, 0, 0);
    if (doc->user_readonly) {
        doc->user_readonly = FALSE;
        plugin_notify_readonly_changed(doc);
    }
}

/* Edit ▸ Change Search Engine — set the URL template used by "Search on
 * Internet" (macOS changeSearchEngine; %s = query placeholder). */
static void on_engine_response(GtkDialog *dlg, int resp, gpointer entry) {
    if (resp == GTK_RESPONSE_ACCEPT) {
        const char *t = gtk_editable_get_text(GTK_EDITABLE(entry));
        g_strlcpy(g_prefs.search_engine_url, t ? t : "",
                  sizeof g_prefs.search_engine_url);
        prefs_save();
    }
    gtk_window_destroy(GTK_WINDOW(dlg));
}
static void action_change_search_engine(GSimpleAction *a, GVariant *p,
                                        gpointer u) {
    (void)a;(void)p;(void)u;
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Change Search Engine",
        g_window ? GTK_WINDOW(g_window) : NULL,
        GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 12);
    gtk_box_set_spacing(GTK_BOX(ca), 8);
    /* npplnx-5g7 — catalog row 90307 is single-line; wrap replaces the
     * old hand-placed newline so the dialog keeps its width. */
    GtkWidget *lbl = gtk_label_new(i18n_translate(
        "Enter the search URL. Use %s as the query placeholder "
        "(or append the query at the end):"));
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(lbl), 56);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 48);
    gtk_editable_set_text(GTK_EDITABLE(entry),
        g_prefs.search_engine_url[0] ? g_prefs.search_engine_url
                                     : "https://duckduckgo.com/?q=%s");
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    npp_box_pack(GTK_BOX(ca), lbl, FALSE, 0);
    npp_box_pack(GTK_BOX(ca), entry, FALSE, 0);
    g_signal_connect(dlg, "response", G_CALLBACK(on_engine_response), entry);
    gtk_widget_show_all(dlg);
    gtk_window_present(GTK_WINDOW(dlg));
}

/* Edit ▸ Auto-Completion ▸ Function Parameters Prev/Next Hint — scan to
 * the neighbouring call's "(" and show its calltip (macOS
 * showFunctionParametersPrevious/NextHint). */
static void ac_hint_scan(gboolean forward) {
    GtkWidget *sci = current_sci();
    if (!sci) return;
    ScintillaObject *s = SCINTILLA(sci);
    if (scintilla_send_message(s, SCI_CALLTIPACTIVE, 0, 0))
        scintilla_send_message(s, SCI_CALLTIPCANCEL, 0, 0);
    sptr_t pos = scintilla_send_message(s, SCI_GETCURRENTPOS, 0, 0);
    sptr_t len = scintilla_send_message(s, SCI_GETLENGTH, 0, 0);
    if (forward) {
        for (sptr_t scan = pos; scan < len; scan++)
            if ((char)scintilla_send_message(s, SCI_GETCHARAT,
                                             (uptr_t)scan, 0) == '(') {
                scintilla_send_message(s, SCI_GOTOPOS,
                                       (uptr_t)(scan + 1), 0);
                autocomplete_show_calltip(sci);
                return;
            }
    } else {
        int depth = 0;
        for (sptr_t scan = pos - 1; scan > 0; scan--) {
            char ch = (char)scintilla_send_message(s, SCI_GETCHARAT,
                                                   (uptr_t)scan, 0);
            if (ch == ')') { depth++; continue; }
            if (ch == '(' && depth > 0) { depth--; continue; }
            if (ch == '(') {
                scintilla_send_message(s, SCI_GOTOPOS,
                                       (uptr_t)(scan + 1), 0);
                autocomplete_show_calltip(sci);
                return;
            }
        }
    }
}
static void action_ac_hint_prev(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; ac_hint_scan(FALSE);
}
static void action_ac_hint_next(GSimpleAction *a, GVariant *p, gpointer u) {
    (void)a;(void)p;(void)u; ac_hint_scan(TRUE);
}


/* macOS items with no Linux equivalent — greyed so they mirror the
 * macOS menu layout without pretending to work. GAP-94/95 wired the
 * rest (close-all-but-pinned, change-search-engine, clear-readonly,
 * ac-hint-prev/next) to real handlers; only the file immutable-attribute
 * lock stays disabled — Ubuntu's chattr +i needs root, so there is no
 * per-user equivalent (Linux uses read-only instead). */
static const char *kStubActions[] = {
    "lock-file", "unlock-file", /* Edit ▸ Locked Attribute (macOS)      */
};

static const GActionEntry kAppActions[] = {
    /* File */
    { "new",            action_new,            NULL, NULL, NULL },
    { "open",           action_open,           NULL, NULL, NULL },
    { "save",           action_save,           NULL, NULL, NULL },
    { "save-as",        action_save_as,        NULL, NULL, NULL },
    { "save-copy-as",   action_save_copy_as,   NULL, NULL, NULL },
    { "save-all",       action_save_all,       NULL, NULL, NULL },
    { "rename",         action_rename,         NULL, NULL, NULL },
    { "reload",         action_reload,         NULL, NULL, NULL },
    { "close",          action_close,          NULL, NULL, NULL },
    { "close-others",   action_close_others,   NULL, NULL, NULL },
    { "close-all",        action_close_all,        NULL, NULL, NULL },
    { "close-to-left",    action_close_to_left,    NULL, NULL, NULL },
    { "close-to-right",   action_close_to_right,   NULL, NULL, NULL },
    { "close-unchanged",  action_close_unchanged,  NULL, NULL, NULL },
    { "quit",           action_quit,           NULL, NULL, NULL },
    { "open-recent",    action_open_recent,    "s",  NULL, NULL },
    { "clear-recent",   action_clear_recent,   NULL, NULL, NULL },
    /* View */
    { "toggle-doclist",   action_toggle_doclist,   NULL, NULL, NULL },
    { "toggle-workspace", action_toggle_workspace, NULL, NULL, NULL },
    { "toggle-funclist",  action_toggle_funclist,  NULL, NULL, NULL },
    { "toggle-docmap",    action_toggle_docmap,    NULL, NULL, NULL },
    { "toggle-gitpanel",  action_toggle_gitpanel,  NULL, NULL, NULL },
    { "toggle-mdpreview", action_toggle_mdpreview, NULL, NULL, NULL },
    { "split-toggle",     action_split_toggle,     NULL, NULL, NULL },
    { "split-clone",      action_split_clone,      NULL, NULL, NULL },
    { "split-focus-other",action_split_focus_other,NULL, NULL, NULL },
    { "split-close",      action_split_close,      NULL, NULL, NULL },
    /* Edit */
    { "undo",           action_undo,           NULL, NULL, NULL },
    { "redo",           action_redo,           NULL, NULL, NULL },
    { "cut",            action_cut,            NULL, NULL, NULL },
    { "copy",           action_copy,           NULL, NULL, NULL },
    { "paste",          action_paste,          NULL, NULL, NULL },
    { "select-all",     action_select_all,     NULL, NULL, NULL },
    { "goto-line",      action_goto_line,      NULL, NULL, NULL },
    /* Search */
    { "find",             action_find,             NULL, NULL, NULL },
    { "replace",          action_replace,          NULL, NULL, NULL },
    { "find-next",        action_find_next,        NULL, NULL, NULL },
    { "find-prev",        action_find_prev,        NULL, NULL, NULL },
    { "find-in-files",    action_find_in_files,    NULL, NULL, NULL },
    /* Macro */
    { "macro-start",      action_macro_start,      NULL, NULL, NULL },
    { "macro-stop",       action_macro_stop,       NULL, NULL, NULL },
    { "macro-play",       action_macro_play,       NULL, NULL, NULL },
    { "macro-play-n",     action_macro_play_n,     NULL, NULL, NULL },
    { "macro-save-as",    action_macro_save_as,    NULL, NULL, NULL },
    { "macro-play-named", action_macro_play_named, "i",  NULL, NULL },
    { "macro-batch",      action_macro_batch,      NULL, NULL, NULL },
    /* Tools / Settings */
    { "run",              action_run,              NULL, NULL, NULL },
    { "run-saved",        action_run_saved,        "s",  NULL, NULL },
    { "preferences",      action_preferences,      NULL, NULL, NULL },
    { "shortcut-map",     action_shortcut_map,     NULL, NULL, NULL },
    { "style-editor",     action_style_editor,     NULL, NULL, NULL },
    { "theme-mode",       action_theme_mode,       "s",  NULL, NULL },
    { "column-editor",    action_column_editor,    NULL, NULL, NULL },
    { "udl-admin",          action_udl_admin,       NULL, NULL, NULL },
    { "plugins-admin",        action_plugins_admin,       NULL, NULL, NULL },
    { "open-plugins-folder",  action_open_plugins_folder, NULL, NULL, NULL },
    { "plugin-cmd",           action_plugin_cmd,          "i",  NULL, NULL },
    /* G11.3 View → Show Symbol / Zoom */
    { "show-ws",            action_show_ws,            NULL, "false", NULL },
    { "show-eol",           action_show_eol,           NULL, "false", NULL },
    { "show-all-chars",     action_show_all_chars,     NULL, "false", NULL },
    { "show-indent-guide",  action_show_indent_guide,  NULL, "false", NULL },
    { "show-line-numbers",  action_show_line_numbers,  NULL, "false", NULL },
    { "show-wrap-symbol",   action_show_wrap_symbol,   NULL, "false", NULL },
    { "zoom-in",            action_zoom_in,            NULL, NULL, NULL },
    { "zoom-out",           action_zoom_out,           NULL, NULL, NULL },
    { "zoom-reset",         action_zoom_reset,         NULL, NULL, NULL },
    /* G11.5 Fold */
    { "fold-all",           action_fold_all,           NULL, NULL, NULL },
    { "unfold-all",         action_unfold_all,         NULL, NULL, NULL },
    { "toggle-fold",        action_toggle_fold,        NULL, NULL, NULL },
    /* Q-fix Fold Level / Unfold Level (16) */
    { "fold-level-1", action_fold_level_1, NULL, NULL, NULL },
    { "fold-level-2", action_fold_level_2, NULL, NULL, NULL },
    { "fold-level-3", action_fold_level_3, NULL, NULL, NULL },
    { "fold-level-4", action_fold_level_4, NULL, NULL, NULL },
    { "fold-level-5", action_fold_level_5, NULL, NULL, NULL },
    { "fold-level-6", action_fold_level_6, NULL, NULL, NULL },
    { "fold-level-7", action_fold_level_7, NULL, NULL, NULL },
    { "fold-level-8", action_fold_level_8, NULL, NULL, NULL },
    { "unfold-level-1", action_unfold_level_1, NULL, NULL, NULL },
    { "unfold-level-2", action_unfold_level_2, NULL, NULL, NULL },
    { "unfold-level-3", action_unfold_level_3, NULL, NULL, NULL },
    { "unfold-level-4", action_unfold_level_4, NULL, NULL, NULL },
    { "unfold-level-5", action_unfold_level_5, NULL, NULL, NULL },
    { "unfold-level-6", action_unfold_level_6, NULL, NULL, NULL },
    { "unfold-level-7", action_unfold_level_7, NULL, NULL, NULL },
    { "unfold-level-8", action_unfold_level_8, NULL, NULL, NULL },
    /* Q-fix Search → Change History (3) */
    { "change-next",  action_change_next,  NULL, NULL, NULL },
    { "change-prev",  action_change_prev,  NULL, NULL, NULL },
    { "change-clear", action_change_clear, NULL, NULL, NULL },
    /* Q-fix Edit → Multi-Select (10) */
    { "msa-ignore",    action_msa_ignore,    NULL, NULL, NULL },
    { "msa-case",      action_msa_case,      NULL, NULL, NULL },
    { "msa-word",      action_msa_word,      NULL, NULL, NULL },
    { "msa-case-word", action_msa_case_word, NULL, NULL, NULL },
    { "msn-ignore",    action_msn_ignore,    NULL, NULL, NULL },
    { "msn-case",      action_msn_case,      NULL, NULL, NULL },
    { "msn-word",      action_msn_word,      NULL, NULL, NULL },
    { "msn-case-word", action_msn_case_word, NULL, NULL, NULL },
    { "ms-undo",       action_ms_undo,       NULL, NULL, NULL },
    { "ms-skip",       action_ms_skip,       NULL, NULL, NULL },
    /* G11.6 View toggles */
    { "word-wrap",          action_word_wrap,          NULL, "false", NULL },
    { "always-on-top",      action_always_on_top,      NULL, "false", NULL },
    { "fullscreen",         action_fullscreen,         NULL, NULL, NULL },
    /* G11.4 Tab nav */
    { "tab-next",           action_tab_next,           NULL, NULL, NULL },
    { "tab-prev",           action_tab_prev,           NULL, NULL, NULL },
    { "tab-first",          action_tab_first,          NULL, NULL, NULL },
    { "tab-last",           action_tab_last,           NULL, NULL, NULL },
    { "tab-goto",           action_tab_goto,           "i",  NULL, NULL },
    /* G11.7 File menu fillers */
    { "open-workspace",     action_open_workspace,     NULL, NULL, NULL },
    { "open-containing",    action_open_containing_folder, NULL, NULL, NULL },
    { "open-default-viewer",action_open_in_default_viewer, NULL, NULL, NULL },
    { "save-session",       action_save_session,       NULL, NULL, NULL },
    { "load-session",       action_load_session,       NULL, NULL, NULL },
    { "print",              action_print,              NULL, NULL, NULL },
    /* G11.8 Help */
    { "help-home",          action_help_home,          NULL, NULL, NULL },
    { "help-project",       action_help_project,       NULL, NULL, NULL },
    { "help-manual",        action_help_manual,        NULL, NULL, NULL },
    { "help-about",         action_help_about,         NULL, NULL, NULL },
    /* G11.2 Language */
    /* set-language is registered separately as a stateful action (#4). */
    /* Help / extras */
    { "help-cli-args",      action_help_cli_args,      NULL, NULL, NULL },
    { "view-summary",       action_view_summary,       NULL, NULL, NULL },
    { "reopen-closed",      action_reopen_closed,      NULL, NULL, NULL },
    /* G16 Brace matching */
    { "goto-matching-brace",   action_goto_matching_brace, NULL, NULL, NULL },
    { "select-in-brackets",    action_select_in_brackets,  NULL, NULL, NULL },
    /* G19 Hash + MIME tools */
    { "hash-md5",         action_hash_md5,         NULL, NULL, NULL },
    { "hash-md5-clip",    action_hash_md5_clip,    NULL, NULL, NULL },
    /* Q-align hash-from-files (4) + mark dialog + search-results-window + path-completion (3). */
    { "hash-md5-files",    action_hash_md5_files,    NULL, NULL, NULL },
    { "hash-sha1-files",   action_hash_sha1_files,   NULL, NULL, NULL },
    { "hash-sha256-files", action_hash_sha256_files, NULL, NULL, NULL },
    { "hash-sha512-files", action_hash_sha512_files, NULL, NULL, NULL },
    { "show-mark-dialog",  action_show_mark_dialog,  NULL, NULL, NULL },
    { "show-search-results", action_show_search_results_window, NULL, NULL, NULL },
    { "ac-path",            action_path_completion,   NULL, NULL, NULL },
    { "hash-sha1",        action_hash_sha1,        NULL, NULL, NULL },
    { "hash-sha1-clip",   action_hash_sha1_clip,   NULL, NULL, NULL },
    { "hash-sha256",      action_hash_sha256,      NULL, NULL, NULL },
    { "hash-sha256-clip", action_hash_sha256_clip, NULL, NULL, NULL },
    { "hash-sha512",      action_hash_sha512,      NULL, NULL, NULL },
    { "hash-sha512-clip", action_hash_sha512_clip, NULL, NULL, NULL },
    { "base64-encode",         action_base64_enc,          NULL, NULL, NULL },
    { "base64-decode",         action_base64_dec,          NULL, NULL, NULL },
    { "base64-encode-padded",  action_base64_enc_padded,   NULL, NULL, NULL },
    { "base64-decode-strict",  action_base64_dec_strict,   NULL, NULL, NULL },
    { "base64-encode-urlsafe", action_base64_enc_urlsafe,  NULL, NULL, NULL },
    { "base64-decode-urlsafe", action_base64_dec_urlsafe,  NULL, NULL, NULL },
    { "ascii-to-hex",          action_ascii_to_hex,        NULL, NULL, NULL },
    { "hex-to-ascii",          action_hex_to_ascii,        NULL, NULL, NULL },
    /* G25 Extra panels */
    { "toggle-charpanel",    action_toggle_charpanel,    NULL, NULL, NULL },
    { "toggle-cliphistory",  action_toggle_cliphistory,  NULL, NULL, NULL },
    { "toggle-project",      action_toggle_project,      NULL, NULL, NULL },
    /* G12.1 Insert */
    { "insert-dt-short",     action_insert_dt_short,     NULL, NULL, NULL },
    { "insert-dt-long",      action_insert_dt_long,      NULL, NULL, NULL },
    { "insert-blank-above",  action_insert_blank_above,  NULL, NULL, NULL },
    { "insert-blank-below",  action_insert_blank_below,  NULL, NULL, NULL },
    /* Q-fix: Insert custom date/time, paste-special, view-in (15 items). */
    { "insert-dt-custom",    action_insert_datetime_custom, NULL, NULL, NULL },
    { "paste-html",          action_paste_html,          NULL, NULL, NULL },
    { "paste-rtf",           action_paste_rtf,           NULL, NULL, NULL },
    { "paste-hyperlinks",    action_paste_hyperlinks,    NULL, NULL, NULL },  /* GAP-171 */
    { "copy-binary",         action_copy_binary,         NULL, NULL, NULL },
    { "paste-binary",        action_paste_binary,        NULL, NULL, NULL },
    { "find-chars-in-range", action_find_chars_in_range, NULL, NULL, NULL },
    { "view-in-firefox",     action_view_in_firefox,     NULL, NULL, NULL },
    { "view-in-chrome",      action_view_in_chrome,      NULL, NULL, NULL },
    { "view-in-chromium",    action_view_in_chromium,    NULL, NULL, NULL },
    { "view-in-default",     action_view_in_default,     NULL, NULL, NULL },
    { "view-in-custom",      action_view_in_custom,      NULL, NULL, NULL },
    /* Q-fix UDL + Settings + Help (5 items). */
    { "udl-define",          action_udl_define,          NULL, NULL, NULL },
    { "udl-open-folder",     action_udl_open_folder,     NULL, NULL, NULL },
    { "udl-collection",      action_udl_collection,      NULL, NULL, NULL },
    { "edit-popup-ctxmenu",  action_edit_popup_ctxmenu,  NULL, NULL, NULL },
    { "debug-info",          action_debug_info,          NULL, NULL, NULL },
    { "check-updates",       action_check_updates,       NULL, NULL, NULL },
    { "install-cli",         action_install_cli,         NULL, NULL, NULL },
    /* Q-align Settings → Import submenu. */
    { "import-plugin",       action_import_plugin,       NULL, NULL, NULL },
    { "import-style-theme",  action_import_style_theme,  NULL, NULL, NULL },
    /* Q-align Run / Macro / Edit / Search additions from screenshots. */
    { "get-php-help",        action_get_php_help,        NULL, NULL, NULL },
    { "wikipedia-search",    action_wikipedia_search,    NULL, NULL, NULL },
    { "open-in-new-instance",action_open_in_new_instance,NULL, NULL, NULL },
    { "windows-list",        action_windows_list,        NULL, NULL, NULL },
    { "new-window",          action_new_window,          NULL, NULL, NULL },
    { "move-to-monitor",     action_move_to_monitor,     "i",  NULL, NULL },
    { "modify-shortcut-macro",action_modify_shortcut_macro,NULL,NULL, NULL },
    { "modify-shortcut-run", action_modify_shortcut_run, NULL, NULL, NULL },
    { "begin-end-select",    action_begin_end_select,    NULL, "false", NULL },
    { "begin-end-select-column", action_begin_end_select_column, NULL, "false", NULL },
    { "select-find-next",    action_select_find_next,    NULL, NULL, NULL },
    { "select-find-prev",    action_select_find_prev,    NULL, NULL, NULL },
    { "toggle-spell-check",  action_toggle_spell_check,  NULL, NULL, NULL },
    /* Q-fix View misc + File misc (8 items). */
    { "distraction-free",    action_distraction_free,    NULL, "false", NULL },
    { "post-it",             action_post_it,             NULL, "false", NULL },
    { "hide-line-marks",     action_hide_line_marks,     NULL, "false", NULL },
    { "sync-scroll-v",       action_sync_scroll_v,       NULL, "false", NULL },
    { "sync-scroll-h",       action_sync_scroll_h,       NULL, "false", NULL },
    { "focus-other-view",    action_focus_other_view,    NULL, NULL, NULL },
    { "print-now",           action_print_now,           NULL, NULL, NULL },
    { "open-containing-files",    action_open_containing_files,    NULL, NULL, NULL },
    { "open-containing-terminal", action_open_containing_terminal, NULL, NULL, NULL },
    /* G12.2 Copy to clipboard */
    { "copy-full-path",      action_copy_full_path,      NULL, NULL, NULL },
    { "copy-file-name",      action_copy_file_name,      NULL, NULL, NULL },
    { "copy-dir-path",       action_copy_dir_path,       NULL, NULL, NULL },
    { "copy-all-names",      action_copy_all_names,      NULL, NULL, NULL },
    { "copy-all-paths",      action_copy_all_paths,      NULL, NULL, NULL },
    /* G12.3 Indent */
    { "indent",              action_indent,              NULL, NULL, NULL },
    { "unindent",            action_unindent,            NULL, NULL, NULL },
    /* G12.4 Case */
    { "case-upper",          action_case_upper,          NULL, NULL, NULL },
    { "case-lower",          action_case_lower,          NULL, NULL, NULL },
    { "case-proper-force",   action_case_proper_force,   NULL, NULL, NULL },
    { "case-proper-blend",   action_case_proper_blend,   NULL, NULL, NULL },
    { "case-sentence-force", action_case_sentence_force, NULL, NULL, NULL },
    { "case-sentence-blend", action_case_sentence_blend, NULL, NULL, NULL },
    { "case-invert",         action_case_invert,         NULL, NULL, NULL },
    { "case-random",         action_case_random,         NULL, NULL, NULL },
    /* G12.5 Line ops */
    { "line-duplicate",      action_line_duplicate,      NULL, NULL, NULL },
    { "line-delete",         action_line_delete,         NULL, NULL, NULL },
    { "line-move-up",        action_line_move_up,        NULL, NULL, NULL },
    { "line-move-down",      action_line_move_down,      NULL, NULL, NULL },
    { "line-split",          action_line_split,          NULL, NULL, NULL },
    { "line-join",           action_line_join,           NULL, NULL, NULL },
    { "sort-asc",            action_sort_asc,            NULL, NULL, NULL },
    { "sort-desc",           action_sort_desc,           NULL, NULL, NULL },
    { "sort-asc-ci",         action_sort_asc_ci,         NULL, NULL, NULL },
    { "sort-by-length",      action_sort_by_length,      NULL, NULL, NULL },
    /* Q-fix Sort + dedup variants (9 items). */
    { "sort-by-length-desc", action_sort_by_length_desc, NULL, NULL, NULL },
    { "sort-random",         action_sort_random,         NULL, NULL, NULL },
    { "sort-int-asc",        action_sort_int_asc,        NULL, NULL, NULL },
    { "sort-int-desc",       action_sort_int_desc,       NULL, NULL, NULL },
    { "sort-dec-comma-asc",  action_sort_dec_comma_asc,  NULL, NULL, NULL },
    { "sort-dec-comma-desc", action_sort_dec_comma_desc, NULL, NULL, NULL },
    { "sort-dec-dot-asc",    action_sort_dec_dot_asc,    NULL, NULL, NULL },
    { "sort-dec-dot-desc",   action_sort_dec_dot_desc,   NULL, NULL, NULL },
    { "remove-consec-dups",  action_remove_consec_dups,  NULL, NULL, NULL },
    { "lines-reverse",       action_lines_reverse,       NULL, NULL, NULL },
    { "remove-duplicates",   action_remove_duplicates,   NULL, NULL, NULL },
    /* G12.6 Comment */
    { "toggle-line-comment", action_toggle_line_comment, NULL, NULL, NULL },
    /* Q-align Comment/Tab/Fold extras (15 items). */
    { "comment-line-add",    action_comment_line_add,    NULL, NULL, NULL },
    { "comment-line-remove", action_comment_line_remove, NULL, NULL, NULL },
    { "block-comment-add",   action_block_comment_add,   NULL, NULL, NULL },
    { "block-comment-remove",action_block_comment_remove,NULL, NULL, NULL },
    { "fold-current-level",  action_fold_current_level,  NULL, NULL, NULL },
    { "unfold-current-level",action_unfold_current_level,NULL, NULL, NULL },
    { "trim-and-save",       action_trim_and_save,       NULL, NULL, NULL },
    { "toggle-tab-bar-wrap", action_toggle_tab_bar_wrap, NULL, "false", NULL },
    { "sort-tabs-name-asc",  action_sort_tabs_name_asc,  NULL, NULL, NULL },
    { "sort-tabs-name-desc", action_sort_tabs_name_desc, NULL, NULL, NULL },
    { "sort-tabs-ext-asc",   action_sort_tabs_ext_asc,   NULL, NULL, NULL },
    { "sort-tabs-ext-desc",  action_sort_tabs_ext_desc,  NULL, NULL, NULL },
    { "sort-tabs-path-asc",  action_sort_tabs_path_asc,  NULL, NULL, NULL },
    { "sort-tabs-path-desc", action_sort_tabs_path_desc, NULL, NULL, NULL },
    /* G12.8 EOL */
    { "eol-crlf",            action_eol_crlf,            NULL, "false", NULL },
    { "eol-lf",              action_eol_lf,              NULL, "false", NULL },
    { "eol-cr",              action_eol_cr,              NULL, "false", NULL },
    /* G12.9 Blank ops */
    { "trim-trailing",           action_trim_trailing,           NULL, NULL, NULL },
    { "trim-leading",            action_trim_leading,            NULL, NULL, NULL },
    { "trim-both",               action_trim_both,               NULL, NULL, NULL },
    { "tab-to-space",            action_tab_to_space,            NULL, NULL, NULL },
    { "eol-to-space",            action_eol_to_space,            NULL, NULL, NULL },
    { "trim-both-eol-to-space",  action_trim_both_eol_to_space,  NULL, NULL, NULL },
    { "space-to-tab-leading",    action_space_to_tab_leading,    NULL, NULL, NULL },
    { "merge-blank-lines",       action_merge_blank_lines,       NULL, NULL, NULL },
    { "remove-unnec-blank-eol",  action_remove_unnec_blank_eol,  NULL, NULL, NULL },
    { "space-to-tab",        action_space_to_tab,        NULL, NULL, NULL },
    { "remove-blank-lines",  action_remove_blank_lines,  NULL, NULL, NULL },
    /* G12.13/14 Modes */
    { "column-mode",         action_column_mode,         NULL, NULL, NULL },
    { "toggle-readonly",     action_toggle_readonly,     NULL, "false", NULL },
    /* G13 Bookmarks */
    { "bookmark-toggle",        action_bookmark_toggle,        NULL, NULL, NULL },
    { "bookmark-next",          action_bookmark_next,          NULL, NULL, NULL },
    { "bookmark-prev",          action_bookmark_prev,          NULL, NULL, NULL },
    { "bookmark-clear-all",     action_bookmark_clear_all,     NULL, NULL, NULL },
    { "bookmark-cut-lines",     action_bookmark_cut_lines,     NULL, NULL, NULL },
    { "bookmark-copy-lines",    action_bookmark_copy_lines,    NULL, NULL, NULL },
    { "bookmark-paste-lines",   action_bookmark_paste_lines,   NULL, NULL, NULL },
    { "bookmark-remove-lines",  action_bookmark_remove_lines,  NULL, NULL, NULL },
    { "bookmark-remove-unmarked", action_bookmark_remove_unmarked, NULL, NULL, NULL },
    { "bookmark-inverse",       action_bookmark_inverse,       NULL, NULL, NULL },
    /* G13 Mark / Style (5 slots) */
    { "mark-all-1",          action_mark_all_0,          NULL, NULL, NULL },
    { "mark-all-2",          action_mark_all_1,          NULL, NULL, NULL },
    { "mark-all-3",          action_mark_all_2,          NULL, NULL, NULL },
    { "mark-all-4",          action_mark_all_3,          NULL, NULL, NULL },
    { "mark-all-5",          action_mark_all_4,          NULL, NULL, NULL },
    { "clear-mark-1",        action_clear_mark_0,        NULL, NULL, NULL },
    { "clear-mark-2",        action_clear_mark_1,        NULL, NULL, NULL },
    { "clear-mark-3",        action_clear_mark_2,        NULL, NULL, NULL },
    { "clear-mark-4",        action_clear_mark_3,        NULL, NULL, NULL },
    { "clear-mark-5",        action_clear_mark_4,        NULL, NULL, NULL },
    /* Q-fix Style One Token (5) + Copy Styled (5) + Jump (2) + Volatile (2). */
    { "style-one-1",         action_style_one_0,         NULL, NULL, NULL },
    { "style-one-2",         action_style_one_1,         NULL, NULL, NULL },
    { "style-one-3",         action_style_one_2,         NULL, NULL, NULL },
    { "style-one-4",         action_style_one_3,         NULL, NULL, NULL },
    { "style-one-5",         action_style_one_4,         NULL, NULL, NULL },
    { "copy-styled-1",       action_copy_styled_0,       NULL, NULL, NULL },
    { "copy-styled-2",       action_copy_styled_1,       NULL, NULL, NULL },
    { "copy-styled-3",       action_copy_styled_2,       NULL, NULL, NULL },
    { "copy-styled-4",       action_copy_styled_3,       NULL, NULL, NULL },
    { "copy-styled-5",       action_copy_styled_4,       NULL, NULL, NULL },
    { "jump-styled-next",    action_jump_styled_next,    NULL, NULL, NULL },
    { "jump-styled-prev",    action_jump_styled_prev,    NULL, NULL, NULL },
    { "find-volatile-next",  action_find_volatile_next,  NULL, NULL, NULL },
    { "find-volatile-prev",  action_find_volatile_prev,  NULL, NULL, NULL },
    { "clear-all-marks",     action_clear_all_marks,     NULL, NULL, NULL },
    /* G22 Incremental search */
    { "incremental-search",  action_incremental_search,  NULL, NULL, NULL },
    /* G15 Command Palette */
    { "command-palette",     action_command_palette,     NULL, NULL, NULL },
    /* G20 Tab polish */
    { "tab-pin-toggle",      action_tab_pin_toggle,      NULL, "false", NULL },
    { "tab-set-color",       action_tab_set_color,       "i",  NULL, NULL },
    { "move-to-vview",       action_move_vview,          NULL, NULL, NULL },
    { "clone-to-vview",      action_clone_vview,         NULL, NULL, NULL },
    { "move-to-hview",       action_move_hview,          NULL, NULL, NULL },
    { "clone-to-hview",      action_clone_hview,         NULL, NULL, NULL },
    { "reset-view",          action_reset_view,          NULL, NULL, NULL },
    /* G12.11 On Selection */
    { "sel-open-file",       action_sel_open_file,       NULL, NULL, NULL },
    { "sel-open-folder",     action_sel_open_folder,     NULL, NULL, NULL },
    { "sel-search-internet", action_sel_search_internet, NULL, NULL, NULL },
    { "sel-redact",          action_sel_redact,          NULL, NULL, NULL },
    /* G12.12 Multi-Select */
    { "multisel-add-next",   action_multisel_add_next,   NULL, NULL, NULL },
    { "multisel-add-each",   action_multisel_add_each,   NULL, NULL, NULL },
    /* View extras */
    { "hide-lines",          action_hide_lines,          NULL, NULL, NULL },
    { "show-lines",          action_show_lines,          NULL, NULL, NULL },
    { "text-dir-ltr",        action_text_dir_ltr,        NULL, "false", NULL },
    { "text-dir-rtl",        action_text_dir_rtl,        NULL, "false", NULL },
    { "toggle-monitoring",   action_toggle_monitoring,   NULL, "false", NULL },
    /* File */
    { "move-to-trash",       action_move_to_trash,       NULL, NULL, NULL },
    /* Reload-with-<encoding> — parametric, takes encoding display name. */
    { "reload-as",            action_reload_as,            "s",  NULL, NULL },
    /* G35 Encoding Convert-To */
    { "convert-to-ansi",      action_convert_to_ansi,      NULL, NULL, NULL },
    { "convert-to-utf8",      action_convert_to_utf8,      NULL, NULL, NULL },
    { "convert-to-utf8-bom",  action_convert_to_utf8_bom,  NULL, NULL, NULL },
    { "convert-to-utf16-le",  action_convert_to_utf16_le,  NULL, NULL, NULL },
    { "convert-to-utf16-be",  action_convert_to_utf16_be,  NULL, NULL, NULL },
    /* G38 Auto-completion */
    { "ac-function",           action_autocomplete_function,    NULL, NULL, NULL },
    { "ac-word",               action_autocomplete_word,        NULL, NULL, NULL },
    { "ac-function-hint",      action_function_param_hint,      NULL, NULL, NULL },
    { "ac-function-hint-stop", action_function_param_hint_cancel,NULL, NULL, NULL },
    { "ac-select",             action_autocomplete_select,      NULL, NULL, NULL },
    /* G39 Spell check */
    { "spell-toggle",          action_spell_toggle,             NULL, "false", NULL },
    { "spell-check-doc",       action_spell_check_doc,          NULL, NULL, NULL },
    /* G34 Find extras */
    { "find-all-current",      action_find_all_current,         NULL, NULL, NULL },
    { "find-all-all-docs",     action_find_all_all_docs,        NULL, NULL, NULL },
    { "replace-in-selection",  action_replace_in_selection,     NULL, NULL, NULL },
    /* G37 Print (real backend, overrides the stub) */
    { "print-real",            action_print_real,               NULL, NULL, NULL },
    { "page-setup",            action_page_setup,               NULL, NULL, NULL },
    /* G21 Floating panels */
    { "panel-popout",          action_panel_popout,             "s",  NULL, NULL },
    { "panel-dockback",        action_panel_dockback,           "s",  NULL, NULL },
    { "panel-toggle-floating", action_panel_toggle,             "s",  NULL, NULL },
    /* macOS-parity menu sweep */
    { "delete",                action_delete,                   NULL, NULL, NULL },
    { "close-all-but-pinned",  action_close_all_but_pinned,     NULL, NULL, NULL },
    { "change-search-engine",  action_change_search_engine,     NULL, NULL, NULL },
    { "clear-readonly",        action_clear_readonly,           NULL, NULL, NULL },
    { "lock-file",             action_menu_stub,                NULL, NULL, NULL },
    { "unlock-file",           action_menu_stub,                NULL, NULL, NULL },
    { "ac-hint-prev",          action_ac_hint_prev,             NULL, NULL, NULL },
    { "ac-hint-next",          action_ac_hint_next,             NULL, NULL, NULL },
    { "tab-move-start",        action_tab_move_start,           NULL, NULL, NULL },
    { "tab-move-end",          action_tab_move_end,             NULL, NULL, NULL },
    { "tab-move-forward",      action_tab_move_forward,         NULL, NULL, NULL },
    { "tab-move-backward",     action_tab_move_backward,        NULL, NULL, NULL },
    { "search-result-next",    action_search_result_next,       NULL, NULL, NULL },
    { "search-result-prev",    action_search_result_prev,       NULL, NULL, NULL },
};

/* ------------------------------------------------------------------ */
/* GAP-20 — macro recording of menu commands.                          */
/*                                                                     */
/* Recordable app actions are registered through a wrapper that stops  */
/* Scintilla's low-level SCN_MACRORECORD stream while the command runs */
/* and records a single type-2 step instead (see macro_menu_wrap_*).   */
/* Mirrors the macOS sendAction: override / Windows WM_COMMAND path.   */
/* ------------------------------------------------------------------ */

/* Actions that must NOT land in a macro: dialog/picker openers, UI-only
 * view state, panel toggles, session plumbing, and the macro commands
 * themselves. Everything else that edits or navigates the document is
 * recordable (Windows semantics). */
static gboolean action_is_recordable(const char *name) {
    static const char *const prefixes[] = {
        "toggle-", "show-", "zoom-", "split-", "macro-", "help-",
        "view-in-", "sync-scroll-", "udl-", "import-", "hash-",
        "open-", "modify-shortcut-", "load-", "save-session",
        "clear-", "reopen-", "fold-", "unfold-",
    };
    static const char *const names[] = {
        /* dialogs & pickers */
        "open", "save-as", "save-copy-as", "rename", "print", "print-now",
        "preferences", "shortcut-map", "style-editor", "column-editor",
        "plugins-admin", "run", "find", "replace", "find-in-files",
        "goto-line", "find-chars-in-range", "insert-dt-custom",
        "edit-popup-ctxmenu", "debug-info", "check-updates", "install-cli",
        "view-summary", "get-php-help", "wikipedia-search",
        /* view / window state */
        "word-wrap", "always-on-top", "fullscreen", "distraction-free",
        "post-it", "hide-line-marks", "focus-other-view", "quit",
        "toggle-readonly", "column-mode",
    };
    for (size_t i = 0; i < G_N_ELEMENTS(prefixes); i++)
        if (g_str_has_prefix(name, prefixes[i])) return FALSE;
    for (size_t i = 0; i < G_N_ELEMENTS(names); i++)
        if (g_strcmp0(name, names[i]) == 0) return FALSE;
    return TRUE;
}

static GHashTable *s_recordable_orig = NULL;  /* name → original activate */

static void recordable_action_activate(GSimpleAction *a, GVariant *p,
                                       gpointer u) {
    const char *name = g_action_get_name(G_ACTION(a));
    void (*orig)(GSimpleAction *, GVariant *, gpointer) =
        g_hash_table_lookup(s_recordable_orig, name);
    if (!orig) return;
    if (macro_menu_wrap_begin()) {
        orig(a, p, u);
        macro_menu_wrap_end(name, 0);
    } else {
        orig(a, p, u);
    }
}

/* Heap copy of kAppActions with recordable entries re-pointed at the
 * wrapper. The original callbacks live in s_recordable_orig. */
static const GActionEntry *wrap_recordable_entries(void) {
    static GActionEntry entries[G_N_ELEMENTS(kAppActions)];
    memcpy(entries, kAppActions, sizeof(kAppActions));
    s_recordable_orig = g_hash_table_new(g_str_hash, g_str_equal);
    for (size_t i = 0; i < G_N_ELEMENTS(entries); i++) {
        GActionEntry *e = &entries[i];
        /* Parametric actions (open-recent, tab-goto, plugin-cmd, …) keep
         * their own handlers — plugin-cmd records itself. */
        if (!e->activate || e->parameter_type) continue;
        if (!action_is_recordable(e->name)) continue;
        g_hash_table_insert(s_recordable_orig, (gpointer)e->name,
                            (gpointer)e->activate);
        e->activate = recordable_action_activate;
    }
    return entries;
}

/* Convenience: app.<name> action + accelerator. */
static void set_accel(GtkApplication *app, const char *action_detail,
                      const char *accel) {
    const char *accels[2] = { accel, NULL };
    gtk_application_set_accels_for_action(app, action_detail, accels);
}

/* GAP-151b — two bindings for one action (Ctrl+PgDn AND Ctrl+Tab). */
static void set_accel2(GtkApplication *app, const char *action_detail,
                       const char *a1, const char *a2) {
    const char *accels[3] = { a1, a2, NULL };
    gtk_application_set_accels_for_action(app, action_detail, accels);
}

/* ------------------------------------------------------------------ */
/* Menu construction                                                   */
/* ------------------------------------------------------------------ */

/* #7 — the English menu model is kept so the menu bar can be retranslated
 * live when the UI language changes; g_menubar_widget is the on-screen
 * GtkPopoverMenuBar. */
static GMenuModel *g_menu_english;
static GtkWidget  *g_menubar_widget;

/* ── GH #10 — tall menubar menus stop wheel-scrolling once a nested
 * submenu opens. The submenu is a SEPARATE autohide popover
 * (gtkmodelbutton.c open_submenu, 80 ms hover timer) and takes the GTK
 * grab, so wheel events over the parent menu are redirected to the
 * submenu surface and dropped — worst case, scrolling slides a submenu
 * item under the pointer, the popout self-opens and freezes the very
 * scroll that summoned it. Since the submenu is the one RECEIVING the
 * redirected events, hang a capture-phase scroll controller on every
 * nested popover: pop the submenu down (the grab returns to the parent
 * menu) and forward the delta to the parent's scrolled window so the
 * gesture continues seamlessly. Events whose surface IS the submenu's
 * own (pointer genuinely over a tall submenu, e.g. Character sets)
 * pass through untouched so the submenu keeps its own scrolling. */
static GtkWidget *menu_scroll_find_sw(GtkWidget *w)
{
    if (GTK_IS_SCROLLED_WINDOW(w)) return w;
    for (GtkWidget *c = gtk_widget_get_first_child(w); c;
         c = gtk_widget_get_next_sibling(c)) {
        if (GTK_IS_POPOVER(c)) continue;      /* stay on this surface */
        GtkWidget *r = menu_scroll_find_sw(c);
        if (r) return r;
    }
    return NULL;
}

static gboolean on_submenu_redirected_scroll(GtkEventControllerScroll *ctl,
                                             double dx, double dy, gpointer d)
{
    (void)dx; (void)d;
    GtkWidget *sub = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(ctl));
    GdkEvent *ev = gtk_event_controller_get_current_event(
                       GTK_EVENT_CONTROLLER(ctl));
    GtkNative *nat = gtk_widget_get_native(sub);
    /* Same surface = the pointer is really over this submenu — let its
     * own scrolled window handle the wheel. */
    if (ev && nat && gdk_event_get_surface(ev) ==
                     gtk_native_get_surface(nat))
        return FALSE;

    GtkWidget *btn = gtk_widget_get_parent(sub);
    GtkWidget *parent_pop =
        btn ? gtk_widget_get_ancestor(btn, GTK_TYPE_POPOVER) : NULL;
    if (g_getenv("NPP_MENU_SCROLLFIX_DEBUG"))
        g_message("scrollfix: redirected dy=%.2f sub=%p parent=%p",
                  dy, (void *)sub, (void *)parent_pop);
    /* Menu popovers all carry cascade-popdown (gtkpopovermenu.c sets it
     * TRUE) and gtk_popover_popdown() SYNCHRONOUSLY hides every
     * cascading ancestor — popping the submenu down would take the
     * whole menu with it. Suspend the parent's cascade around the call;
     * the walk in gtk_popover_popdown stops at the first non-cascading
     * parent, so only the submenu closes. */
    gboolean cascade = TRUE;
    if (parent_pop) {
        cascade = gtk_popover_get_cascade_popdown(GTK_POPOVER(parent_pop));
        gtk_popover_set_cascade_popdown(GTK_POPOVER(parent_pop), FALSE);
    }
    gtk_popover_popdown(GTK_POPOVER(sub));
    if (parent_pop)
        gtk_popover_set_cascade_popdown(GTK_POPOVER(parent_pop), cascade);
    if (parent_pop) {
        GtkWidget *sw = menu_scroll_find_sw(parent_pop);
        if (sw) {
            GtkAdjustment *va = gtk_scrolled_window_get_vadjustment(
                                    GTK_SCROLLED_WINDOW(sw));
            double step = 30.0;               /* px per wheel notch */
#if GTK_CHECK_VERSION(4, 8, 0)
            if (ev && gdk_scroll_event_get_unit(ev) ==
                          GDK_SCROLL_UNIT_SURFACE)
                step = 1.0;                   /* smooth deltas are px */
#endif
            gtk_adjustment_set_value(va,
                gtk_adjustment_get_value(va) + dy * step);
        }
    }
    return TRUE;
}

static int s_menu_scrollfix_count;

static void menu_scroll_walk(GtkWidget *w, gboolean inside_popover)
{
    if (GTK_IS_POPOVER_MENU(w)) {
        if (inside_popover &&
            !g_object_get_data(G_OBJECT(w), "npp-sub-scroll-fix")) {
            s_menu_scrollfix_count++;
            GtkEventController *c = gtk_event_controller_scroll_new(
                GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
            gtk_event_controller_set_propagation_phase(c, GTK_PHASE_CAPTURE);
            g_signal_connect(c, "scroll",
                             G_CALLBACK(on_submenu_redirected_scroll), NULL);
            gtk_widget_add_controller(w, c);
            g_object_set_data(G_OBJECT(w), "npp-sub-scroll-fix",
                              GINT_TO_POINTER(1));
        }
        inside_popover = TRUE;
    }
    for (GtkWidget *c = gtk_widget_get_first_child(w); c;
         c = gtk_widget_get_next_sibling(c))
        menu_scroll_walk(c, inside_popover);
}

static GtkWidget *g_menubar_scrollfix_bar;   /* set at menubar creation */
static void menubar_fix_submenu_scroll(void)
{
    if (!g_menubar_scrollfix_bar) return;
    s_menu_scrollfix_count = 0;
    menu_scroll_walk(g_menubar_scrollfix_bar, FALSE);
    if (g_getenv("NPP_MENU_SCROLLFIX_DEBUG"))
        g_message("menu scroll fix: %d submenu controllers attached",
                  s_menu_scrollfix_count);
}

/* Rebuild the menu bar in the current UI language (called after the
 * language is switched in Preferences). */
static void menu_dump(GMenuModel *m, int depth);

/* ── Startup-click crash fix: DEFER model swaps while a menu is open ──
 * Every dynamic menu change funnels through main_retranslate_menu and
 * pushes a whole fresh model; gtk_popover_menu_bar_set_menu_model
 * destroys every bar popover — including one OPEN under the pointer
 * with the grab held. GTK's crossing machinery then touches the freed
 * surface (Gdk-CRITICAL gdk_surface_get_device_position here; a
 * segfault on GTK builds without assertion guards — the metal-distro
 * startup crash). While any bar popover is open the push is deferred,
 * COALESCED to a flag: the flush simply re-invokes
 * main_retranslate_menu, which re-derives from the LATEST
 * g_menu_english (and re-defers if another menu opened meanwhile). */
static gboolean s_menu_push_deferred;

static gboolean menu_push_flush_idle(gpointer u)
{
    (void)u;
    if (s_menu_push_deferred) {
        s_menu_push_deferred = FALSE;
        main_retranslate_menu();
    }
    return G_SOURCE_REMOVE;
}

static void on_bar_popover_closed(GtkPopover *p, gpointer u)
{
    (void)u;
    g_signal_handlers_disconnect_by_func(p, on_bar_popover_closed, NULL);
    /* Idle, never inline: pushing from inside the "closed" emission
     * would run set_menu_model during GTK's own popover teardown. */
    if (s_menu_push_deferred) g_idle_add(menu_push_flush_idle, NULL);
}

static GtkWidget *menubar_open_popover(GtkWidget *w)
{
    if (GTK_IS_POPOVER(w) && gtk_widget_get_mapped(w)) return w;
    for (GtkWidget *c = gtk_widget_get_first_child(w); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *r = menubar_open_popover(c);
        if (r) return r;
    }
    return NULL;
}

void main_retranslate_menu(void)
{
    if (!g_menu_english) return;

    /* Badge items live in the SHARED section skipped by the translate
     * walk — re-label them first so a language switch reaches them
     * (in-place mutation, safe even while the menu is open). */
    rebuild_updates_section();

    GtkWidget *open_pop = g_menubar_widget
        ? menubar_open_popover(g_menubar_widget) : NULL;
    if (open_pop) {
        s_menu_push_deferred = TRUE;
        g_signal_handlers_disconnect_by_func(open_pop,
                                             on_bar_popover_closed, NULL);
        g_signal_connect(open_pop, "closed",
                         G_CALLBACK(on_bar_popover_closed), NULL);
        if (g_getenv("NPP_MENU_SCROLLFIX_DEBUG"))
            g_message("menubar push DEFERRED (popover %p open)",
                      (void *)open_pop);
        return;
    }

    GMenuModel *t = i18n_translate_menu(g_menu_english);
    if (g_getenv("NPP_MENU_DUMP")) {
        fputs("== translated ==\n", stderr);
        menu_dump(t, 0);
    }
    if (g_menubar_widget && GTK_IS_POPOVER_MENU_BAR(g_menubar_widget)) {
        gtk_popover_menu_bar_set_menu_model(
            GTK_POPOVER_MENU_BAR(g_menubar_widget), t);
        /* GH #10 — the model swap rebuilt every popover; re-attach the
         * submenu scroll controllers to the new widgets. */
        menubar_fix_submenu_scroll();
    }
    GApplication *app = g_application_get_default();
    if (app) gtk_application_set_menubar(GTK_APPLICATION(app), t);
    g_object_unref(t);
}

static GMenuModel *build_menu_model(void);

/* NPP_MENU_DUMP=1 — print the built menu tree to stderr (debug aid). */
static void menu_dump(GMenuModel *m, int depth)
{
    if (!m) return;
    int n = g_menu_model_get_n_items(m);
    for (int i = 0; i < n; i++) {
        gchar *label = NULL;
        g_menu_model_get_item_attribute(m, i, "label", "s", &label);
        if (label)
            fprintf(stderr, "%*s%s\n", depth * 2, "", label);
        GMenuModel *sec = g_menu_model_get_item_link(m, i, G_MENU_LINK_SECTION);
        if (sec) { menu_dump(sec, depth); g_object_unref(sec); }
        GMenuModel *sub = g_menu_model_get_item_link(m, i, G_MENU_LINK_SUBMENU);
        if (sub) { menu_dump(sub, depth + 1); g_object_unref(sub); }
        g_free(label);
    }
}

/* Rebuild the whole menubar from scratch — needed when its dynamic
 * content changes at runtime (UDL install/remove: the Language menu
 * lists loaded UDLs). Re-runs build_menu_model, then re-applies the
 * active UI translation. */
void main_rebuild_menubar(void)
{
    GMenuModel *fresh = build_menu_model();
    if (!fresh) return;
    if (g_menu_english) g_object_unref(g_menu_english);
    g_menu_english = fresh;
    if (g_getenv("NPP_MENU_DUMP")) menu_dump(g_menu_english, 0);
    main_retranslate_menu();
}

/* The Language submenu's model, shared with the status bar's
 * double-click popup (macOS #174). Set by build_menu_model. */

static GMenuModel *build_menu_model(void)
{
    GMenu *bar = g_menu_new();

    /* File — sequence + dividers mirror macOS MenuBuilder.mm:235-277. */
    GMenu *file = g_menu_new();
    {
        GMenu *top = g_menu_new();
        g_menu_append(top, "New",   "app.new");
        g_menu_append(top, "Open…", "app.open");
        /* Open Recent — global so main_recent_file_add can rebuild it. */
        g_recent_menu = g_menu_new();
        g_menu_append_submenu(top, "Open Recent", G_MENU_MODEL(g_recent_menu));
        rebuild_recent_menu();
        /* Open Containing Folder ▸ (macOS "Finder" → "Files" on Linux). */
        GMenu *ocf = g_menu_new();
        g_menu_append(ocf, "Files",    "app.open-containing-files");
        g_menu_append(ocf, "Terminal", "app.open-containing-terminal");
        g_menu_append_submenu(top, "Open Containing Folder", G_MENU_MODEL(ocf));
        g_object_unref(ocf);
        g_menu_append(top, "Open in Default Viewer",    "app.open-default-viewer");
        g_menu_append(top, "Open Folder as Workspace…", "app.open-workspace");
        g_menu_append_section(file, NULL, G_MENU_MODEL(top));
        g_object_unref(top);
    }
    {
        GMenu *reload = g_menu_new();
        g_menu_append(reload, "Reload from Disk", "app.reload");
        g_menu_append_section(file, NULL, G_MENU_MODEL(reload));
        g_object_unref(reload);
    }
    {
        GMenu *save_group = g_menu_new();
        g_menu_append(save_group, "Save",          "app.save");
        g_menu_append(save_group, "Save As…",      "app.save-as");
        g_menu_append(save_group, "Save a Copy As…","app.save-copy-as");
        g_menu_append(save_group, "Save All",      "app.save-all");
        g_menu_append(save_group, "Rename…",       "app.rename");
        g_menu_append_section(file, NULL, G_MENU_MODEL(save_group));
        g_object_unref(save_group);
    }
    {
        GMenu *close_group = g_menu_new();
        g_menu_append(close_group, "Close",     "app.close");
        g_menu_append(close_group, "Close All", "app.close-all");
        GMenu *closem = g_menu_new();
        g_menu_append(closem, "Close All But Current",  "app.close-others");
        g_menu_append(closem, "Close All to the Left",  "app.close-to-left");
        g_menu_append(closem, "Close All to the Right", "app.close-to-right");
        g_menu_append(closem, "Close All Unchanged",    "app.close-unchanged");
        g_menu_append(closem, "Close All But Pinned",   "app.close-all-but-pinned");
        g_menu_append_submenu(close_group, "Close Multiple Documents",
                              G_MENU_MODEL(closem));
        g_object_unref(closem);
        g_menu_append(close_group, "Move to Trash", "app.move-to-trash");
        g_menu_append_section(file, NULL, G_MENU_MODEL(close_group));
        g_object_unref(close_group);
    }
    {
        GMenu *session_group = g_menu_new();
        g_menu_append(session_group, "Load Session…", "app.load-session");
        g_menu_append(session_group, "Save Session…", "app.save-session");
        g_menu_append_section(file, NULL, G_MENU_MODEL(session_group));
        g_object_unref(session_group);
    }
    {
        GMenu *print_group = g_menu_new();
        g_menu_append(print_group, "Print…",    "app.print");
        g_menu_append(print_group, "Print Now", "app.print-now");
        g_menu_append_section(file, NULL, G_MENU_MODEL(print_group));
        g_object_unref(print_group);
    }
    {   /* GAP-151a — Windows N++ File menu ends with Exit. */
        GMenu *exit_group = g_menu_new();
        g_menu_append(exit_group, "Exit", "app.quit");
        g_menu_append_section(file, NULL, G_MENU_MODEL(exit_group));
        g_object_unref(exit_group);
    }
    g_menu_append_submenu(bar, "_File", G_MENU_MODEL(file));
    g_object_unref(file);

    /* Edit */
    GMenu *edit = g_menu_new();
    {
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Undo", "app.undo");
        g_menu_append(grp, "Redo", "app.redo");
        g_menu_append_section(edit, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {
        /* macOS keeps Cut…Begin/End Select in one section, incl. Delete. */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Cut",    "app.cut");
        g_menu_append(grp, "Copy",   "app.copy");
        g_menu_append(grp, "Paste",  "app.paste");
        g_menu_append(grp, "Delete", "app.delete");
        g_menu_append(grp, "Select All", "app.select-all");
        g_menu_append(grp, "Begin/End Select",                "app.begin-end-select");
        g_menu_append(grp, "Begin/End Select in Column Mode", "app.begin-end-select-column");
        g_menu_append_section(edit, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    /* Edit submenus — order matches macOS 3-edit_menu.png exactly. */
    {
        GMenu *submenus = g_menu_new();

        /* Insert */
        {
            GMenu *insert = g_menu_new();
            g_menu_append(insert, "Insert Date/Time (Short)",          "app.insert-dt-short");
            g_menu_append(insert, "Insert Date/Time (Long)",           "app.insert-dt-long");
            g_menu_append(insert, "Insert Date/Time (Custom Format…)", "app.insert-dt-custom");
            GMenu *insert_bl = g_menu_new();
            g_menu_append(insert_bl, "Insert Blank Line Above Current","app.insert-blank-above");
            g_menu_append(insert_bl, "Insert Blank Line Below Current","app.insert-blank-below");
            g_menu_append_section(insert, NULL, G_MENU_MODEL(insert_bl));
            g_object_unref(insert_bl);
            g_menu_append_submenu(submenus, "Insert", G_MENU_MODEL(insert));
            g_object_unref(insert);
        }
        /* Copy to Clipboard */
        {
            GMenu *cp = g_menu_new();
            g_menu_append(cp, "Copy Full File Path",         "app.copy-full-path");
            g_menu_append(cp, "Copy File Name",              "app.copy-file-name");
            g_menu_append(cp, "Copy Current Directory Path", "app.copy-dir-path");
            GMenu *cp_all = g_menu_new();
            g_menu_append(cp_all, "Copy All File Names",  "app.copy-all-names");
            g_menu_append(cp_all, "Copy All File Paths",  "app.copy-all-paths");
            g_menu_append_section(cp, NULL, G_MENU_MODEL(cp_all));
            g_object_unref(cp_all);
            g_menu_append_submenu(submenus, "Copy to Clipboard", G_MENU_MODEL(cp));
            g_object_unref(cp);
        }
        /* Indent */
        {
            GMenu *ind = g_menu_new();
            g_menu_append(ind, "Increase Line Indent", "app.indent");
            g_menu_append(ind, "Decrease Line Indent", "app.unindent");
            g_menu_append_submenu(submenus, "Indent", G_MENU_MODEL(ind));
            g_object_unref(ind);
        }
        /* Convert Case to */
        {
            GMenu *cc = g_menu_new();
            g_menu_append(cc, "UPPERCASE",               "app.case-upper");
            g_menu_append(cc, "lowercase",               "app.case-lower");
            g_menu_append(cc, "Proper Case (Force First Char)",     "app.case-proper-force");
            g_menu_append(cc, "Proper Case (Blend)",                "app.case-proper-blend");
            g_menu_append(cc, "Sentence case (Force First Char)",   "app.case-sentence-force");
            g_menu_append(cc, "Sentence case (Blend)",              "app.case-sentence-blend");
            g_menu_append(cc, "iNVERT cASE",             "app.case-invert");
            g_menu_append(cc, "rAnDoM cAsE",             "app.case-random");
            g_menu_append_submenu(submenus, "Convert Case to", G_MENU_MODEL(cc));
            g_object_unref(cc);
        }
        /* Line Operations */
        {
            GMenu *lo = g_menu_new();
            {
                GMenu *lo1 = g_menu_new();
                g_menu_append(lo1, "Duplicate Line", "app.line-duplicate");
                g_menu_append(lo1, "Delete Line",    "app.line-delete");
                g_menu_append(lo1, "Move Line Up",   "app.line-move-up");
                g_menu_append(lo1, "Move Line Down", "app.line-move-down");
                g_menu_append_section(lo, NULL, G_MENU_MODEL(lo1));
                g_object_unref(lo1);
            }
            {
                GMenu *lo2 = g_menu_new();
                g_menu_append(lo2, "Split Lines", "app.line-split");
                g_menu_append(lo2, "Join Lines",  "app.line-join");
                g_menu_append_section(lo, NULL, G_MENU_MODEL(lo2));
                g_object_unref(lo2);
            }
            {
                GMenu *lo3 = g_menu_new();
                GMenu *sort = g_menu_new();
                GMenu *s1 = g_menu_new();
                g_menu_append(s1, "Ascending",                   "app.sort-asc");
                g_menu_append(s1, "Descending",                  "app.sort-desc");
                g_menu_append(s1, "Ascending (case-insensitive)","app.sort-asc-ci");
                g_menu_append_section(sort, NULL, G_MENU_MODEL(s1));
                g_object_unref(s1);
                GMenu *s2 = g_menu_new();
                g_menu_append(s2, "By Length (Shortest First)", "app.sort-by-length");
                g_menu_append(s2, "By Length (Longest First)",  "app.sort-by-length-desc");
                g_menu_append_section(sort, NULL, G_MENU_MODEL(s2));
                g_object_unref(s2);
                GMenu *s3 = g_menu_new();
                g_menu_append(s3, "Randomly",      "app.sort-random");
                g_menu_append(s3, "Reverse Order", "app.lines-reverse");
                g_menu_append_section(sort, NULL, G_MENU_MODEL(s3));
                g_object_unref(s3);
                GMenu *s4 = g_menu_new();
                g_menu_append(s4, "Integer Ascending",        "app.sort-int-asc");
                g_menu_append(s4, "Integer Descending",       "app.sort-int-desc");
                g_menu_append(s4, "Decimal Comma Ascending",  "app.sort-dec-comma-asc");
                g_menu_append(s4, "Decimal Comma Descending", "app.sort-dec-comma-desc");
                g_menu_append(s4, "Decimal Dot Ascending",    "app.sort-dec-dot-asc");
                g_menu_append(s4, "Decimal Dot Descending",   "app.sort-dec-dot-desc");
                g_menu_append_section(sort, NULL, G_MENU_MODEL(s4));
                g_object_unref(s4);
                g_menu_append_submenu(lo3, "Sort Lines", G_MENU_MODEL(sort));
                g_object_unref(sort);
                g_menu_append_section(lo, NULL, G_MENU_MODEL(lo3));
                g_object_unref(lo3);
            }
            {
                GMenu *lo4 = g_menu_new();
                g_menu_append(lo4, "Remove Duplicate Lines",            "app.remove-duplicates");
                g_menu_append(lo4, "Remove Consecutive Duplicate Lines","app.remove-consec-dups");
                g_menu_append_section(lo, NULL, G_MENU_MODEL(lo4));
                g_object_unref(lo4);
            }
            g_menu_append_submenu(submenus, "Line Operations", G_MENU_MODEL(lo));
            g_object_unref(lo);
        }
        /* Comment/Uncomment */
        {
            GMenu *cmt = g_menu_new();
            g_menu_append(cmt, "Toggle Single Line Comment", "app.toggle-line-comment");
            g_menu_append(cmt, "Single Line Comment",        "app.comment-line-add");
            g_menu_append(cmt, "Single Line Uncomment",      "app.comment-line-remove");
            g_menu_append(cmt, "Block Comment",              "app.block-comment-add");
            g_menu_append(cmt, "Block Uncomment",            "app.block-comment-remove");
            g_menu_append_submenu(submenus, "Comment/Uncomment", G_MENU_MODEL(cmt));
            g_object_unref(cmt);
        }
        /* Auto-Completion */
        {
            GMenu *ac = g_menu_new();
            GMenu *ac1 = g_menu_new();
            g_menu_append(ac1, "Function Completion",             "app.ac-function");
            g_menu_append(ac1, "Word Completion",                 "app.ac-word");
            g_menu_append(ac1, "Function Parameters Hint",        "app.ac-function-hint");
            g_menu_append(ac1, "Function Parameters Previous Hint","app.ac-hint-prev");
            g_menu_append(ac1, "Function Parameters Next Hint",   "app.ac-hint-next");
            g_menu_append(ac1, "Path Completion",                 "app.ac-path");
            g_menu_append_section(ac, NULL, G_MENU_MODEL(ac1));
            g_object_unref(ac1);
            g_menu_append(ac, "Finish or Select Autocomplete Item", "app.ac-select");
            g_menu_append_submenu(submenus, "Auto-Completion", G_MENU_MODEL(ac));
            g_object_unref(ac);
        }
        /* EOL Conversion */
        {
            GMenu *eol = g_menu_new();
            g_menu_append(eol, "Windows (CR LF)", "app.eol-crlf");
            g_menu_append(eol, "Unix (LF)",       "app.eol-lf");
            g_menu_append(eol, "Old Mac (CR)",    "app.eol-cr");
            g_menu_append_submenu(submenus, "EOL Conversion", G_MENU_MODEL(eol));
            /* GAP-172 — keep a ref for the status bar's EOL token popup. */
            if (g_eol_menu) g_object_unref(g_eol_menu);
            g_eol_menu = g_object_ref(eol);
            g_object_unref(eol);
        }
        /* Blank Operations */
        {
            GMenu *blank = g_menu_new();
            g_menu_append(blank, "Trim Trailing Space",              "app.trim-trailing");
            g_menu_append(blank, "Trim Leading Space",               "app.trim-leading");
            g_menu_append(blank, "Trim Leading and Trailing Space",  "app.trim-both");
            g_menu_append(blank, "EOL to Space",                     "app.eol-to-space");
            g_menu_append(blank, "Trim Both and EOL to Space",       "app.trim-both-eol-to-space");
            GMenu *blank_tab = g_menu_new();
            g_menu_append(blank_tab, "TAB to Space",                 "app.tab-to-space");
            g_menu_append(blank_tab, "Space to TAB (All)",           "app.space-to-tab");
            g_menu_append(blank_tab, "Space to TAB (Leading)",       "app.space-to-tab-leading");
            g_menu_append_section(blank, NULL, G_MENU_MODEL(blank_tab));
            g_object_unref(blank_tab);
            GMenu *blank_rm = g_menu_new();
            g_menu_append(blank_rm, "Remove Unnecessary Blank and EOL", "app.remove-unnec-blank-eol");
            g_menu_append(blank_rm, "Remove Blank Lines",            "app.remove-blank-lines");
            g_menu_append(blank_rm, "Merge Blank Lines",             "app.merge-blank-lines");
            g_menu_append_section(blank, NULL, G_MENU_MODEL(blank_rm));
            g_object_unref(blank_rm);
            g_menu_append_submenu(submenus, "Blank Operations", G_MENU_MODEL(blank));
            g_object_unref(blank);
        }
        /* Paste Special */
        {
            GMenu *ps = g_menu_new();
            GMenu *ps1 = g_menu_new();
            g_menu_append(ps1, "Copy Binary Content",  "app.copy-binary");
            g_menu_append(ps1, "Paste Binary Content", "app.paste-binary");
            g_menu_append_section(ps, NULL, G_MENU_MODEL(ps1));
            g_object_unref(ps1);
            GMenu *ps2 = g_menu_new();
            g_menu_append(ps2, "Paste HTML Content",   "app.paste-html");
            g_menu_append(ps2, "Paste RTF Content",    "app.paste-rtf");
            g_menu_append_section(ps, NULL, G_MENU_MODEL(ps2));
            g_object_unref(ps2);
            /* GAP-171 (macOS 48335e2, issue #299) — readable paste that keeps
             * the hrefs from HTML/RTF clipboard flavours as Markdown-style
             * [text](url), so links survive in plain text. No english.xml
             * key on macOS either — untranslated by design. */
            GMenu *ps3 = g_menu_new();
            g_menu_append(ps3, "Paste with Hyperlinks", "app.paste-hyperlinks");
            g_menu_append_section(ps, NULL, G_MENU_MODEL(ps3));
            g_object_unref(ps3);
            g_menu_append_submenu(submenus, "Paste Special", G_MENU_MODEL(ps));
            g_object_unref(ps);
        }
        /* On Selection */
        {
            GMenu *onsel = g_menu_new();
            GMenu *os1 = g_menu_new();
            g_menu_append(os1, "Open File",              "app.sel-open-file");
            g_menu_append(os1, "Open Containing Folder", "app.sel-open-folder");
            g_menu_append_section(onsel, NULL, G_MENU_MODEL(os1));
            g_object_unref(os1);
            GMenu *os2 = g_menu_new();
            g_menu_append(os2, "Redact Selection", "app.sel-redact");
            g_menu_append_section(onsel, NULL, G_MENU_MODEL(os2));
            g_object_unref(os2);
            GMenu *os3 = g_menu_new();
            g_menu_append(os3, "Search on Internet",    "app.sel-search-internet");
            g_menu_append(os3, "Change Search Engine…", "app.change-search-engine");
            g_menu_append_section(onsel, NULL, G_MENU_MODEL(os3));
            g_object_unref(os3);
            g_menu_append_submenu(submenus, "On Selection", G_MENU_MODEL(onsel));
            g_object_unref(onsel);
        }

        g_menu_append_section(edit, NULL, G_MENU_MODEL(submenus));
        g_object_unref(submenus);
    }
    /* Multi-Select section */
    {
        GMenu *mssec = g_menu_new();
        GMenu *msa = g_menu_new();
        g_menu_append(msa, "Ignore Case & Whole Word", "app.msa-ignore");
        g_menu_append(msa, "Match Case Only",                  "app.msa-case");
        g_menu_append(msa, "Whole Word Only",                  "app.msa-word");
        g_menu_append(msa, "Match Case & Whole Word",          "app.msa-case-word");
        g_menu_append_submenu(mssec, "Multi-Select All", G_MENU_MODEL(msa));
        g_object_unref(msa);

        GMenu *msn = g_menu_new();
        g_menu_append(msn, "Ignore Case & Whole Word", "app.msn-ignore");
        g_menu_append(msn, "Match Case Only",                  "app.msn-case");
        g_menu_append(msn, "Whole Word Only",                  "app.msn-word");
        g_menu_append(msn, "Match Case & Whole Word",          "app.msn-case-word");
        g_menu_append_submenu(mssec, "Multi-Select Next", G_MENU_MODEL(msn));
        g_object_unref(msn);

        g_menu_append(mssec, "Undo the Latest Added Multi-Select", "app.ms-undo");
        g_menu_append(mssec, "Skip Current & Go to Next Multi-select", "app.ms-skip");
        g_menu_append_section(edit, NULL, G_MENU_MODEL(mssec));
        g_object_unref(mssec);
    }
    /* Column Mode / Editor / Character Panel / Clipboard History — one
     * section (macOS MenuBuilder.mm:469-472). */
    {
        GMenu *modes = g_menu_new();
        g_menu_append(modes, "Column Mode…",      "app.column-mode");
        g_menu_append(modes, "Column Editor…",    "app.column-editor");
        g_menu_append(modes, "Character Panel",   "app.toggle-charpanel");
        g_menu_append(modes, "Clipboard History", "app.toggle-cliphistory");
        g_menu_append_section(edit, NULL, G_MENU_MODEL(modes));
        g_object_unref(modes);
    }
    /* Read-Only ▸ + Locked Attribute (macOS) ▸ (MenuBuilder.mm:475-482). */
    {
        GMenu *rosec = g_menu_new();
        GMenu *ro = g_menu_new();
        g_menu_append(ro, "Toggle Read-Only",     "app.toggle-readonly");
        g_menu_append(ro, "Clear Read-Only Flag", "app.clear-readonly");
        g_menu_append_submenu(rosec, "Read-Only in " APP_NAME, G_MENU_MODEL(ro));
        g_object_unref(ro);
        GMenu *locked = g_menu_new();
        g_menu_append(locked, "Lock",   "app.lock-file");
        g_menu_append(locked, "Unlock", "app.unlock-file");
        g_menu_append_submenu(rosec, "Locked Attribute (macOS)", G_MENU_MODEL(locked));
        g_object_unref(locked);
        g_menu_append_section(edit, NULL, G_MENU_MODEL(rosec));
        g_object_unref(rosec);
    }

    g_menu_append_submenu(bar, "_Edit", G_MENU_MODEL(edit));
    g_object_unref(edit);

    /* Search — sequence + dividers mirror macOS MenuBuilder.mm:490-617. */
    GMenu *search = g_menu_new();
    {   /* Find / Find in Files */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Find…",          "app.find");
        g_menu_append(g, "Find in Files…", "app.find-in-files");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {   /* Find Next/Prev · Select-and-Find · Find (Volatile) */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Find Next",                "app.find-next");
        g_menu_append(g, "Find Previous",            "app.find-prev");
        g_menu_append(g, "Select and Find Next",     "app.select-find-next");
        g_menu_append(g, "Select and Find Previous", "app.select-find-prev");
        g_menu_append(g, "Find (Volatile) Next",     "app.find-volatile-next");
        g_menu_append(g, "Find (Volatile) Previous", "app.find-volatile-prev");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {   /* Replace / Incremental Search */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Replace…",           "app.replace");
        g_menu_append(g, "Incremental Search", "app.incremental-search");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {   /* Search Results window + result navigation */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Search Results Window",  "app.show-search-results");
        g_menu_append(g, "Next Search Result",     "app.search-result-next");
        g_menu_append(g, "Previous Search Result", "app.search-result-prev");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {   /* Go to · Matching Brace · brackets · Mark */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Go to…",                            "app.goto-line");
        g_menu_append(g, "Go to Matching Brace",              "app.goto-matching-brace");
        g_menu_append(g, "Select All In-between {} [] or ()", "app.select-in-brackets");
        g_menu_append(g, "Mark…",                             "app.show-mark-dialog");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {   /* Submenu group: Change History · Style/Clear/Copy · Jump · Bookmark */
        GMenu *subs = g_menu_new();
        GMenu *ch = g_menu_new();
        g_menu_append(ch, "Go to Next Change",     "app.change-next");
        g_menu_append(ch, "Go to Previous Change", "app.change-prev");
        g_menu_append(ch, "Clear All Changes",     "app.change-clear");
        g_menu_append_submenu(subs, "Change History", G_MENU_MODEL(ch));
        g_object_unref(ch);

        GMenu *sa = g_menu_new();
        g_menu_append(sa, "Using 1st Style", "app.mark-all-1");
        g_menu_append(sa, "Using 2nd Style", "app.mark-all-2");
        g_menu_append(sa, "Using 3rd Style", "app.mark-all-3");
        g_menu_append(sa, "Using 4th Style", "app.mark-all-4");
        g_menu_append(sa, "Using 5th Style", "app.mark-all-5");
        g_menu_append_submenu(subs, "Style All Occurrences of Token", G_MENU_MODEL(sa));
        g_object_unref(sa);

        GMenu *so = g_menu_new();
        g_menu_append(so, "Using 1st Style", "app.style-one-1");
        g_menu_append(so, "Using 2nd Style", "app.style-one-2");
        g_menu_append(so, "Using 3rd Style", "app.style-one-3");
        g_menu_append(so, "Using 4th Style", "app.style-one-4");
        g_menu_append(so, "Using 5th Style", "app.style-one-5");
        g_menu_append_submenu(subs, "Style One Token", G_MENU_MODEL(so));
        g_object_unref(so);

        GMenu *cl = g_menu_new();
        GMenu *cl1 = g_menu_new();
        g_menu_append(cl1, "Clear 1st Style", "app.clear-mark-1");
        g_menu_append(cl1, "Clear 2nd Style", "app.clear-mark-2");
        g_menu_append(cl1, "Clear 3rd Style", "app.clear-mark-3");
        g_menu_append(cl1, "Clear 4th Style", "app.clear-mark-4");
        g_menu_append(cl1, "Clear 5th Style", "app.clear-mark-5");
        g_menu_append_section(cl, NULL, G_MENU_MODEL(cl1));
        g_object_unref(cl1);
        g_menu_append(cl, "Clear All Styles", "app.clear-all-marks");
        g_menu_append_submenu(subs, "Clear Style", G_MENU_MODEL(cl));
        g_object_unref(cl);

        GMenu *ju = g_menu_new();
        g_menu_append(ju, "Next Styled Token Above", "app.jump-styled-prev");
        g_menu_append(ju, "Next Bookmark Above",     "app.bookmark-prev");
        g_menu_append_submenu(subs, "Jump Up", G_MENU_MODEL(ju));
        g_object_unref(ju);

        GMenu *jd = g_menu_new();
        g_menu_append(jd, "Next Styled Token Below", "app.jump-styled-next");
        g_menu_append(jd, "Next Bookmark Below",     "app.bookmark-next");
        g_menu_append_submenu(subs, "Jump Down", G_MENU_MODEL(jd));
        g_object_unref(jd);

        GMenu *cs = g_menu_new();
        g_menu_append(cs, "Copy 1st Style Text", "app.copy-styled-1");
        g_menu_append(cs, "Copy 2nd Style Text", "app.copy-styled-2");
        g_menu_append(cs, "Copy 3rd Style Text", "app.copy-styled-3");
        g_menu_append(cs, "Copy 4th Style Text", "app.copy-styled-4");
        g_menu_append(cs, "Copy 5th Style Text", "app.copy-styled-5");
        g_menu_append_submenu(subs, "Copy Styled Text", G_MENU_MODEL(cs));
        g_object_unref(cs);

        GMenu *bm = g_menu_new();
        g_menu_append(bm, "Toggle Bookmark",     "app.bookmark-toggle");
        g_menu_append(bm, "Next Bookmark",       "app.bookmark-next");
        g_menu_append(bm, "Previous Bookmark",   "app.bookmark-prev");
        g_menu_append(bm, "Clear All Bookmarks", "app.bookmark-clear-all");
        GMenu *bm2 = g_menu_new();
        g_menu_append(bm2, "Cut Bookmarked Lines",  "app.bookmark-cut-lines");
        g_menu_append(bm2, "Copy Bookmarked Lines", "app.bookmark-copy-lines");
        g_menu_append(bm2, "Paste to (Replace) Bookmarked Lines", "app.bookmark-paste-lines");
        g_menu_append(bm2, "Remove Bookmarked Lines", "app.bookmark-remove-lines");
        g_menu_append(bm2, "Remove Non-Bookmarked Lines", "app.bookmark-remove-unmarked");
        g_menu_append(bm2, "Inverse Bookmark", "app.bookmark-inverse");
        g_menu_append_section(bm, NULL, G_MENU_MODEL(bm2));
        g_object_unref(bm2);
        g_menu_append_submenu(subs, "Bookmark", G_MENU_MODEL(bm));
        g_object_unref(bm);

        g_menu_append_section(search, NULL, G_MENU_MODEL(subs));
        g_object_unref(subs);
    }
    {   /* Find Characters in Range */
        GMenu *g = g_menu_new();
        g_menu_append(g, "Find Characters in Range…", "app.find-chars-in-range");
        g_menu_append_section(search, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    g_menu_append_submenu(bar, "_Search", G_MENU_MODEL(search));
    g_object_unref(search);

    /* View — sequence + dividers mirror macOS MenuBuilder.mm:625-786. */
    GMenu *view = g_menu_new();
    {   /* Command Palette */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Command Palette…", "app.command-palette");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Always on Top / Full Screen / Post-It / Distraction Free */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Always on Top",          "app.always-on-top");
        g_menu_append(grp, "Toggle Full Screen Mode","app.fullscreen");
        g_menu_append(grp, "Post-It",                "app.post-it");
        g_menu_append(grp, "Distraction Free Mode",  "app.distraction-free");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* View Current File in */
        GMenu *grp = g_menu_new();
        GMenu *vif = g_menu_new();
        g_menu_append(vif, "Firefox",         "app.view-in-firefox");
        g_menu_append(vif, "Chrome",          "app.view-in-chrome");
        g_menu_append(vif, "Chromium",        "app.view-in-chromium");
        g_menu_append(vif, "Default Browser", "app.view-in-default");
        g_menu_append(vif, "Custom Browser…",  "app.view-in-custom");
        g_menu_append_submenu(grp, "View Current File in", G_MENU_MODEL(vif));
        g_object_unref(vif);
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Show Symbol / Zoom / Move-Clone / Tab + Word Wrap / Focus / Hide
         * Lines — all one section (macOS keeps no divider before Word Wrap). */
        GMenu *grp = g_menu_new();
        /* Show Symbol */
        GMenu *show = g_menu_new();
        g_menu_append(show, "Show White Space and TAB", "app.show-ws");
        g_menu_append(show, "Show End of Line",         "app.show-eol");
        g_menu_append(show, "Show All Characters",      "app.show-all-chars");
        g_menu_append(show, "Show Indent Guide",        "app.show-indent-guide");
        g_menu_append(show, "Show Line Numbers",        "app.show-line-numbers");
        g_menu_append(show, "Show Wrap Symbol",         "app.show-wrap-symbol");
        GMenu *show2 = g_menu_new();
        g_menu_append(show2, "Hide Line Marks (Bookmarks)", "app.hide-line-marks");
        g_menu_append_section(show, NULL, G_MENU_MODEL(show2));
        g_object_unref(show2);
        g_menu_append_submenu(grp, "Show Symbol", G_MENU_MODEL(show));
        g_object_unref(show);
        /* Zoom */
        GMenu *zoom = g_menu_new();
        g_menu_append(zoom, "Zoom In",  "app.zoom-in");
        g_menu_append(zoom, "Zoom Out", "app.zoom-out");
        g_menu_append(zoom, "Restore Default Zoom", "app.zoom-reset");
        g_menu_append_submenu(grp, "Zoom", G_MENU_MODEL(zoom));
        g_object_unref(zoom);
        /* Move/Clone Current Document — real, distinct actions + dividers. */
        GMenu *mc = g_menu_new();
        GMenu *mcv = g_menu_new();
        g_menu_append(mcv, "Move to Other Vertical View",  "app.move-to-vview");
        g_menu_append(mcv, "Clone to Other Vertical View", "app.clone-to-vview");
        g_menu_append_section(mc, NULL, G_MENU_MODEL(mcv));
        g_object_unref(mcv);
        GMenu *mch = g_menu_new();
        g_menu_append(mch, "Move to Other Horizontal View",  "app.move-to-hview");
        g_menu_append(mch, "Clone to Other Horizontal View", "app.clone-to-hview");
        g_menu_append_section(mc, NULL, G_MENU_MODEL(mch));
        g_object_unref(mch);
        GMenu *mcr = g_menu_new();
        g_menu_append(mcr, "Reset View", "app.reset-view");
        g_menu_append_section(mc, NULL, G_MENU_MODEL(mcr));
        g_object_unref(mcr);
        g_menu_append_submenu(grp, "Move/Clone Current Document", G_MENU_MODEL(mc));
        g_object_unref(mc);
        /* Tab */
        GMenu *tabs = g_menu_new();
        GMenu *tnum = g_menu_new();
        for (int i = 1; i <= 9; i++) {
            char label[16]; g_snprintf(label, sizeof(label), "%d%s Tab",
                i, i == 1 ? "st" : i == 2 ? "nd" : i == 3 ? "rd" : "th");
            GMenuItem *mi = g_menu_item_new(label, NULL);
            g_menu_item_set_action_and_target(mi, "app.tab-goto", "i", i);
            g_menu_append_item(tnum, mi);
            g_object_unref(mi);
        }
        g_menu_append_section(tabs, NULL, G_MENU_MODEL(tnum));
        g_object_unref(tnum);
        GMenu *tnav = g_menu_new();
        g_menu_append(tnav, "First Tab",    "app.tab-first");
        g_menu_append(tnav, "Last Tab",     "app.tab-last");
        g_menu_append(tnav, "Wrap tabs to multiple lines", "app.toggle-tab-bar-wrap");
        g_menu_append(tnav, "Next Tab",     "app.tab-next");
        g_menu_append(tnav, "Previous Tab", "app.tab-prev");
        g_menu_append_section(tabs, NULL, G_MENU_MODEL(tnav));
        g_object_unref(tnav);
        GMenu *tmov = g_menu_new();
        g_menu_append(tmov, "Move to Start",     "app.tab-move-start");
        g_menu_append(tmov, "Move to End",       "app.tab-move-end");
        g_menu_append(tmov, "Move Tab Forward",  "app.tab-move-forward");
        g_menu_append(tmov, "Move Tab Backward", "app.tab-move-backward");
        g_menu_append_section(tabs, NULL, G_MENU_MODEL(tmov));
        g_object_unref(tmov);
        /* GAP-94a — Sort tabs (macOS Window ▸ Sort By). The six actions
         * existed (sort-tabs-*) but were wired into no menu. */
        {
            GMenu *tsort = g_menu_new();
            GMenu *sb = g_menu_new();
            g_menu_append(sb, "File Name A → Z", "app.sort-tabs-name-asc");
            g_menu_append(sb, "File Name Z → A", "app.sort-tabs-name-desc");
            g_menu_append(sb, "File Type A → Z", "app.sort-tabs-ext-asc");
            g_menu_append(sb, "File Type Z → A", "app.sort-tabs-ext-desc");
            g_menu_append(sb, "Full Path A → Z", "app.sort-tabs-path-asc");
            g_menu_append(sb, "Full Path Z → A", "app.sort-tabs-path-desc");
            g_menu_append_submenu(tsort, "Sort Tabs By", G_MENU_MODEL(sb));
            g_object_unref(sb);
            g_menu_append_section(tabs, NULL, G_MENU_MODEL(tsort));
            g_object_unref(tsort);
        }
        GMenu *tcol = g_menu_new();
        for (int i = 1; i <= 5; i++) {
            char raw[16];
            g_snprintf(raw, sizeof(raw), "Apply Color %d", i);
            /* Pango markup with a coloured U+25A0 swatch prefix, since
             * GtkPopoverMenu's GMenuItem icon attribute is a known no-op
             * for vertical rows in GTK4 (GNOME Discourse:
             * "G_MENU_ATTRIBUTE_ICON does not work in GTK4 as expected").
             * editor_tab_color_markup_label is the single source of
             * truth for the palette + the markup format. */
            char *markup = editor_tab_color_markup_label(i, raw);
            GMenuItem *mi = g_menu_item_new(markup, NULL);
            g_menu_item_set_action_and_target(mi, "app.tab-set-color", "i", i);
            g_menu_item_set_attribute(mi, "use-markup", "s", "true");
            g_menu_append_item(tcol, mi);
            g_object_unref(mi);
            g_free(markup);
        }
        {
            GMenuItem *mi = g_menu_item_new("Remove Color", NULL);
            g_menu_item_set_action_and_target(mi, "app.tab-set-color", "i", 0);
            g_menu_append_item(tcol, mi);
            g_object_unref(mi);
        }
        g_menu_append_section(tabs, NULL, G_MENU_MODEL(tcol));
        g_object_unref(tcol);
        g_menu_append_submenu(grp, "Tab", G_MENU_MODEL(tabs));
        g_object_unref(tabs);
        /* Flat items in the same section (no divider before Word Wrap). */
        g_menu_append(grp, "Word Wrap",             "app.word-wrap");
        g_menu_append(grp, "Focus on Another View", "app.focus-other-view");
        g_menu_append(grp, "Hide Lines",            "app.hide-lines");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Fold All / Unfold All / Fold-Unfold Current / Fold-Unfold Level */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Fold All",             "app.fold-all");
        g_menu_append(grp, "Unfold All",           "app.unfold-all");
        g_menu_append(grp, "Fold Current Level",   "app.fold-current-level");
        g_menu_append(grp, "Unfold Current Level", "app.unfold-current-level");
        GMenu *fl = g_menu_new();
        for (int i = 1; i <= 8; i++) {
            char label[16], action[32];
            g_snprintf(label,  sizeof(label),  "Fold Level %d", i);
            g_snprintf(action, sizeof(action), "app.fold-level-%d", i);
            g_menu_append(fl, label, action);
        }
        g_menu_append_submenu(grp, "Fold Level", G_MENU_MODEL(fl));
        g_object_unref(fl);
        GMenu *ufl = g_menu_new();
        for (int i = 1; i <= 8; i++) {
            char label[16], action[32];
            g_snprintf(label,  sizeof(label),  "Unfold Level %d", i);
            g_snprintf(action, sizeof(action), "app.unfold-level-%d", i);
            g_menu_append(ufl, label, action);
        }
        g_menu_append_submenu(grp, "Unfold Level", G_MENU_MODEL(ufl));
        g_object_unref(ufl);
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Summary */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Summary…", "app.view-summary");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Panels — incl. Git */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Project Panels", "app.toggle-project");
        g_menu_append(grp, "Document Map",   "app.toggle-docmap");
        g_menu_append(grp, "Document List",  "app.toggle-doclist");
        g_menu_append(grp, "Function List",  "app.toggle-funclist");
        g_menu_append(grp, "Git",            "app.toggle-gitpanel");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Spell Check */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Spell Check", "app.toggle-spell-check");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Sync scrolling */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Synchronize Vertical Scrolling",   "app.sync-scroll-v");
        g_menu_append(grp, "Synchronize Horizontal Scrolling", "app.sync-scroll-h");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Text Direction */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Text Direction RTL", "app.text-dir-rtl");
        g_menu_append(grp, "Text Direction LTR", "app.text-dir-ltr");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    {   /* Monitoring */
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Monitoring (tail -f)", "app.toggle-monitoring");
        g_menu_append_section(view, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    g_menu_append_submenu(bar, "_View", G_MENU_MODEL(view));
    g_object_unref(view);

    /* Q-fix: Encoding is a TOP-LEVEL menu on macOS (MenuBuilder.mm:790),
     * NOT nested under View. Promote it here with the canonical layout:
     *  UTF group → Character sets submenu → separator → Convert To group. */
    GMenu *enc_menu = g_menu_new();
    /* Q-align macOS Encoding menu (6-encoding_menu.png): top group is
     *   ANSI / UTF-8 / UTF-8-BOM / UTF-16 BE BOM / UTF-16 LE BOM
     * (no plain UTF-16 BE / LE without BOM at the top). The other variants
     * are still reachable via Character sets / set-encoding parametric. */
    static const struct { const char *label; const char *target; } utf_rows[] = {
        { "ANSI",           "Windows-1252"  },
        { "UTF-8",          "UTF-8"         },
        { "UTF-8-BOM",      "UTF-8 BOM"     },
        { "UTF-16 BE BOM",  "UTF-16 BE BOM" },
        { "UTF-16 LE BOM",  "UTF-16 LE BOM" },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(utf_rows); i++) {
        GMenuItem *mi = g_menu_item_new(utf_rows[i].label, NULL);
        g_menu_item_set_action_and_target(mi, "app.set-encoding", "s",
                                          utf_rows[i].target);
        g_menu_append_item(enc_menu, mi);
        g_object_unref(mi);
    }
    {
        /* GAP-121 (macOS af362ea) — the Character-sets submenu derives
         * entirely from the shared table in encoding.c: 16 category
         * submenus, Windows Notepad_plus.rc order and spellings. Item
         * label = table title, action target = the canonical display
         * name (checkmarks come from the stateful set-encoding action;
         * the status bar shows the same display string). */
        GMenu *cs = g_menu_new();
        int n = 0;
        const NppCharsetRow *rows = npp_charset_table(&n);
        for (int i = 0; i < n; ) {
            const char *cat = rows[i].category;
            GMenu *sub = g_menu_new();
            for (; i < n && strcmp(rows[i].category, cat) == 0; i++) {
                GMenuItem *mi = g_menu_item_new(rows[i].title, NULL);
                g_menu_item_set_action_and_target(mi, "app.set-encoding",
                                                  "s", rows[i].display);
                g_menu_append_item(sub, mi);
                g_object_unref(mi);
            }
            g_menu_append_submenu(cs, cat, G_MENU_MODEL(sub));
            g_object_unref(sub);
        }
        g_menu_append_submenu(enc_menu, "Character sets", G_MENU_MODEL(cs));
        g_object_unref(cs);
    }
    /* Convert To group (macOS encMenu after the divider at line 816). */
    {
        GMenu *cv = g_menu_new();
        g_menu_append(cv, "Convert to ANSI",          "app.convert-to-ansi");
        g_menu_append(cv, "Convert to UTF-8",         "app.convert-to-utf8");
        g_menu_append(cv, "Convert to UTF-8-BOM",     "app.convert-to-utf8-bom");
        g_menu_append(cv, "Convert to UTF-16 BE BOM", "app.convert-to-utf16-be");
        g_menu_append(cv, "Convert to UTF-16 LE BOM", "app.convert-to-utf16-le");
        g_menu_append_section(enc_menu, NULL, G_MENU_MODEL(cv));
        g_object_unref(cv);
    }
    g_menu_append_submenu(bar, "_Encoding", G_MENU_MODEL(enc_menu));
    /* GAP-172 — keep a ref for the status bar's encoding token popup. */
    if (g_encoding_menu) g_object_unref(g_encoding_menu);
    g_encoding_menu = g_object_ref(enc_menu);
    g_object_unref(enc_menu);

    /* Language — alphabetical letter-grouped submenus; populated by
     * populate_language_menu() so the letter-mark refresh (GAP-112) can
     * rebuild it in place on every language change. */
    GMenu *lang = g_menu_new();
    {
        const char *cur = NULL;
        GVariant *st = g_lang_action
                     ? g_action_get_state(G_ACTION(g_lang_action)) : NULL;
        if (st) cur = g_variant_get_string(st, NULL);
        populate_language_menu(lang, cur);
        if (st) g_variant_unref(st);
    }
    g_menu_append_submenu(bar, "_Language", G_MENU_MODEL(lang));
    /* Keep a ref for the status bar's double-click popup (macOS #174):
     * the model is shared, so dynamic UDL entries stay in sync. */
    if (g_language_menu) g_object_unref(g_language_menu);
    g_language_menu = g_object_ref(lang);
    g_object_unref(lang);

    /* Q-fix: Settings sits between Language and Tools per macOS
     * MenuBuilder.mm (line 832). Per macOS layout the Settings submenu
     * contains ONLY Preferences, Shortcut Mapper, Edit Popup ContextMenu
     * (no separate Appearance submenu — theme switching lives in
     * Preferences > Dark Mode tab instead). */
    {
        /* macOS Settings menu (8-settings_menu.png): Preferences,
         * Style Configurator, Shortcut Mapper, separator, Import submenu,
         * separator, Edit Popup ContextMenu. */
        GMenu *settings = g_menu_new();
        {
            GMenu *g = g_menu_new();
            g_menu_append(g, "Preferences…",        "app.preferences");
            g_menu_append(g, "Style Configurator…", "app.style-editor");
            g_menu_append(g, "Shortcut Mapper…",    "app.shortcut-map");
            g_menu_append_section(settings, NULL, G_MENU_MODEL(g));
            g_object_unref(g);
        }
        {
            GMenu *imp_sec = g_menu_new();
            GMenu *import = g_menu_new();
            g_menu_append(import, "Import Plugin(s)…",      "app.import-plugin");
            g_menu_append(import, "Import Style Theme(s)…", "app.import-style-theme");
            g_menu_append_submenu(imp_sec, "Import", G_MENU_MODEL(import));
            g_object_unref(import);
            g_menu_append_section(settings, NULL, G_MENU_MODEL(imp_sec));
            g_object_unref(imp_sec);
        }
        {
            GMenu *g = g_menu_new();
            g_menu_append(g, "Edit Popup ContextMenu", "app.edit-popup-ctxmenu");
            g_menu_append_section(settings, NULL, G_MENU_MODEL(g));
            g_object_unref(g);
        }
        g_menu_append_submenu(bar, "_Settings", G_MENU_MODEL(settings));
        g_object_unref(settings);
    }

    /* Tools. Matches macOS MenuBuilder.mm:849-877 exactly — four hash
     * submenus and nothing else. The Column Editor, Style Configurator,
     * Spell Check, and Auto-Completion entries that used to sit here
     * have moved (or were duplicates):
     *   - Column Editor → Edit menu, after Toggle Column Mode (macOS parity).
     *   - Style Configurator → already in Settings menu (was duplicated).
     *   - Spell Check + Auto-Completion → wired via View menu / shortcuts
     *     only, matching macOS which does not surface them here. */
    GMenu *tools = g_menu_new();
    /* Hash submenus — one per algorithm with 3 actions each (macOS parity).
     * Q-align: added "Generate from Files…" matching macOS hashMD5FromFiles:. */
    const char *hash_names[] = { "MD5", "SHA-1", "SHA-256", "SHA-512" };
    const char *hash_actions_dlg[] = { "app.hash-md5", "app.hash-sha1",
                                       "app.hash-sha256", "app.hash-sha512" };
    const char *hash_actions_clip[] = { "app.hash-md5-clip", "app.hash-sha1-clip",
                                        "app.hash-sha256-clip", "app.hash-sha512-clip" };
    const char *hash_actions_files[] = { "app.hash-md5-files", "app.hash-sha1-files",
                                         "app.hash-sha256-files", "app.hash-sha512-files" };
    for (int i = 0; i < 4; i++) {
        GMenu *h = g_menu_new();
        g_menu_append(h, "Generate",                               hash_actions_dlg[i]);
        g_menu_append(h, "Generate from Files…",                   hash_actions_files[i]);
        g_menu_append(h, "Generate from Selection into Clipboard", hash_actions_clip[i]);
        g_menu_append_submenu(tools, hash_names[i], G_MENU_MODEL(h));
        g_object_unref(h);
    }
    g_menu_append_submenu(bar, "_Tools", G_MENU_MODEL(tools));
    g_object_unref(tools);

    /* Macro */
    GMenu *macro = g_menu_new();
    {
        GMenu *g = g_menu_new();
        g_menu_append(g, "Start Recording",             "app.macro-start");
        g_menu_append(g, "Stop Recording",              "app.macro-stop");
        g_menu_append(g, "Playback",                    "app.macro-play");
        g_menu_append(g, "Save Current Recorded Macro…","app.macro-save-as");
        g_menu_append_section(macro, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {
        GMenu *g = g_menu_new();
        g_menu_append(g, "Run a Macro Multiple Times…", "app.macro-play-n");
        g_menu_append(g, "Run Macro on Files…",         "app.macro-batch");
        g_menu_append_section(macro, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    {
        GMenu *g = g_menu_new();
        g_menu_append(g, "Trim Trailing Space and Save", "app.trim-and-save");
        g_menu_append_section(macro, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    /* Dynamic named-macro list — sits after "Trim Trailing Space and Save"
     * (macOS tag 9901); rebuilt on first build + after every save. */
    g_named_macros_menu = g_menu_new();
    g_menu_append_section(macro, NULL, G_MENU_MODEL(g_named_macros_menu));
    rebuild_macro_menu();
    {
        GMenu *g = g_menu_new();
        g_menu_append(g, "Modify Shortcut/Delete Macro…", "app.modify-shortcut-macro");
        g_menu_append_section(macro, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    g_menu_append_submenu(bar, "_Macro", G_MENU_MODEL(macro));
    g_object_unref(macro);

    /* Run */
    GMenu *run_menu = g_menu_new();
    g_menu_append(run_menu, "Run…", "app.run");
    /* Q-align macOS Run menu (11-run_menu.png): canned web-helpers +
     * "open selected path in new instance" + shortcut/delete editor. */
    {
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Get PHP help",                          "app.get-php-help");
        g_menu_append(grp, "Wikipedia Search",                      "app.wikipedia-search");
        g_menu_append(grp, "Open selected file path in new instance","app.open-in-new-instance");
        g_menu_append_section(run_menu, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    /* GAP-145 — dynamic user-command section (macOS rebuildRunMenu):
     * saved shortcuts.xml <UserDefinedCommands> entries appear here,
     * between the canned helpers and the Modify/Delete item. run.c owns
     * the refill; an empty section renders nothing. */
    {
        GMenu *user_sec = g_menu_new();
        g_menu_append_section(run_menu, NULL, G_MENU_MODEL(user_sec));
        run_menu_set_section(GTK_APPLICATION(g_application_get_default()),
                             user_sec);
        g_object_unref(user_sec);
        run_menu_rebuild();   /* GAP-145 — populate from shortcuts.xml */
    }
    g_menu_append(run_menu, "Modify Shortcut/Delete Command…", "app.modify-shortcut-run");
    g_menu_append_submenu(bar, "_Run", G_MENU_MODEL(run_menu));
    g_object_unref(run_menu);

    /* Plugins */
    GMenu *plugins = g_menu_new();
    {
        /* Q6 — MIME Tools matches macOS MenuBuilder.mm:923-931. */
        GMenu *mime = g_menu_new();
        g_menu_append(mime, "Base64 Encode",              "app.base64-encode");
        g_menu_append(mime, "Base64 Decode",              "app.base64-decode");
        g_menu_append(mime, "Base64 Encode with Padding", "app.base64-encode-padded");
        g_menu_append(mime, "Base64 Decode (Strict Mode)","app.base64-decode-strict");
        /* Separator */
        GMenu *mime_sep = g_menu_new();
        g_menu_append(mime_sep, "Base64 URL-Safe Encode", "app.base64-encode-urlsafe");
        g_menu_append(mime_sep, "Base64 URL-Safe Decode", "app.base64-decode-urlsafe");
        g_menu_append_section(mime, NULL, G_MENU_MODEL(mime_sep));
        g_object_unref(mime_sep);
        g_menu_append_submenu(plugins, "MIME Tools", G_MENU_MODEL(mime));
        g_object_unref(mime);
    }
    {
        /* Q6 — Converter matches macOS MenuBuilder.mm:933-936. */
        GMenu *conv = g_menu_new();
        g_menu_append(conv, "ASCII to Hex", "app.ascii-to-hex");
        g_menu_append(conv, "Hex to ASCII", "app.hex-to-ascii");
        g_menu_append_submenu(plugins, "Converter", G_MENU_MODEL(conv));
        g_object_unref(conv);
    }
    /* GAP-20 — loaded external plugins: one submenu per plugin, items
     * dispatch through app.plugin-cmd(cmdID) so they are recordable into
     * macros. FuncItem name "-" starts a new section (Windows semantics).
     * Empty until plugin_load_all() runs; activate() rebuilds the menubar
     * right after loading. */
    for (int pi = 0; pi < plugin_count(); pi++) {
        int nf = plugin_func_count(pi);
        if (nf <= 0) continue;
        GMenu *sub = g_menu_new();
        GMenu *sect = g_menu_new();
        for (int fi = 0; fi < nf; fi++) {
            const char *fname = plugin_func_name(pi, fi);
            if (!fname || !*fname) continue;
            if (g_strcmp0(fname, "-") == 0) {
                if (g_menu_model_get_n_items(G_MENU_MODEL(sect))) {
                    g_menu_append_section(sub, NULL, G_MENU_MODEL(sect));
                    g_object_unref(sect);
                    sect = g_menu_new();
                }
                continue;
            }
            /* npplnx-8pu.8 — items whose static cmdID was dropped
             * (range exhausted, cmdID 0) get no menu entry, like
             * Windows/macOS; separators were skipped above. */
            if (plugin_func_cmd_id(pi, fi) == 0) continue;
            GMenuItem *mi = g_menu_item_new(fname, NULL);
            /* GAP-88b — each plugin item gets its own boolean-stateful
             * action ("plugin-check-<cmdID>") so GTK renders a real
             * checkmark that NPPM_SETMENUITEMCHECK can drive. The
             * activate handler runs the command exactly like the old
             * app.plugin-cmd(i) route (macro wrap included); the STATE
             * only ever changes through the plugin's message.
             * init2Check seeds it. */
            {
                int cid = plugin_func_cmd_id(pi, fi);
                GApplication *papp = g_application_get_default();
                char act[40];
                g_snprintf(act, sizeof act, "plugin-check-%d", cid);
                if (papp && !g_action_map_lookup_action(G_ACTION_MAP(papp),
                                                        act)) {
                    GSimpleAction *sa = g_simple_action_new_stateful(
                        act, NULL,
                        g_variant_new_boolean(
                            plugin_func_init2check(pi, fi)));
                    g_signal_connect(sa, "activate",
                                     G_CALLBACK(action_plugin_check_cmd),
                                     GINT_TO_POINTER(cid));
                    g_action_map_add_action(G_ACTION_MAP(papp),
                                            G_ACTION(sa));
                    g_object_unref(sa);
                }
                char det[48];
                g_snprintf(det, sizeof det, "app.%s", act);
                g_menu_item_set_detailed_action(mi, det);
            }
            g_menu_append_item(sect, mi);
            g_object_unref(mi);
        }
        if (g_menu_model_get_n_items(G_MENU_MODEL(sect)))
            g_menu_append_section(sub, NULL, G_MENU_MODEL(sect));
        g_object_unref(sect);
        g_menu_append_submenu(plugins, plugin_name_at(pi), G_MENU_MODEL(sub));
        g_object_unref(sub);
    }
    {
        GMenu *g = g_menu_new();
        g_menu_append(g, "Plugins Admin…",       "app.plugins-admin");
        g_menu_append(g, "Open Plugins Folder…", "app.open-plugins-folder");
        g_menu_append_section(plugins, NULL, G_MENU_MODEL(g));
        g_object_unref(g);
    }
    g_menu_append_submenu(bar, "_Plugins", G_MENU_MODEL(plugins));
    g_object_unref(plugins);

    /* Help */
    /* ── Window (GAP-96 — macOS MenuBuilder.mm:946-971, Linux-sensible
     * subset: the Minimize/Zoom/Fill/tiling family belongs to the WM). */
    GMenu *winm = g_menu_new();
    {
        GMenu *grp = g_menu_new();
        GMenu *sb = g_menu_new();
        g_menu_append(sb, "File Name A to Z", "app.sort-tabs-name-asc");
        g_menu_append(sb, "File Name Z to A", "app.sort-tabs-name-desc");
        g_menu_append(sb, "File Type A to Z", "app.sort-tabs-ext-asc");
        g_menu_append(sb, "File Type Z to A", "app.sort-tabs-ext-desc");
        g_menu_append(sb, "Full Path A to Z", "app.sort-tabs-path-asc");
        g_menu_append(sb, "Full Path Z to A", "app.sort-tabs-path-desc");
        g_menu_append_submenu(grp, "Sort By", G_MENU_MODEL(sb));
        g_object_unref(sb);
        g_menu_append(grp, "Windows…",   "app.windows-list");
        g_menu_append(grp, "New Window", "app.new-window");
        g_menu_append_section(winm, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
#ifdef GDK_WINDOWING_X11
    {
        /* Only on X11 with >1 monitor (Wayland can't place toplevels). */
        GdkDisplay *disp = gdk_display_get_default();
        if (disp && GDK_IS_X11_DISPLAY(disp)) {
            GListModel *mons = gdk_display_get_monitors(disp);
            guint nmon = g_list_model_get_n_items(mons);
            if (nmon > 1) {
                GMenu *mg = g_menu_new();
                GMenu *mm = g_menu_new();
                for (guint mi = 0; mi < nmon; mi++) {
                    GdkMonitor *mon = g_list_model_get_item(mons, mi);
                    GdkRectangle geo;
                    gdk_monitor_get_geometry(mon, &geo);
                    const char *model = gdk_monitor_get_model(mon);
                    gchar *lbl = g_strdup_printf("Monitor %u — %s (%d×%d)",
                        mi + 1, model ? model : "display",
                        geo.width, geo.height);
                    gchar *det = g_strdup_printf("app.move-to-monitor(%u)", mi);
                    g_menu_append(mm, lbl, det);
                    g_free(lbl); g_free(det);
                    g_object_unref(mon);
                }
                g_menu_append_submenu(mg, "Move to Monitor",
                                      G_MENU_MODEL(mm));
                g_object_unref(mm);
                g_menu_append_section(winm, NULL, G_MENU_MODEL(mg));
                g_object_unref(mg);
            }
        }
    }
#endif
    {
        GMenu *grp = g_menu_new();
        g_menu_append(grp, "Select Next Tab",     "app.tab-next");
        g_menu_append(grp, "Select Previous Tab", "app.tab-prev");
        g_menu_append_section(winm, NULL, G_MENU_MODEL(grp));
        g_object_unref(grp);
    }
    g_menu_append_submenu(bar, "_Window", G_MENU_MODEL(winm));
    g_object_unref(winm);

    GMenu *help = g_menu_new();
    g_menu_append(help, "Command Line Arguments…", "app.help-cli-args");
    /* "Nextpad++ Home" = catalog cmd:47001 verbatim (translates in every
     * language); the Linux Project Page label translates via a kAliases
     * entry to cmd:47002 — non-English locales show their generic
     * "Nextpad++ Project Page" wording (user request 2026-09-29). */
    g_menu_append(help, "Nextpad++ Home",                "app.help-home");
    g_menu_append(help, "Nextpad++ Linux Project Page",  "app.help-project");
    g_menu_append(help, "Online User Manual",      "app.help-manual");
    /* Q-fix Help → Debug Info (macOS parity). */
    g_menu_append(help, "Debug Info…",             "app.debug-info");
    {
        /* Ported from the macOS Nextpad++ app menu. The section is kept
         * in g_updates_section so the status bullet on "Check for
         * Updates" can be refreshed after a check. */
        GMenu *upd_grp = g_menu_new();
        g_menu_append(upd_grp, "Check for Updates…", "app.check-updates");
        g_menu_append(upd_grp, "Install Command Line Tools…",
                      "app.install-cli");
        g_menu_append_section(help, NULL, G_MENU_MODEL(upd_grp));
        g_updates_section = upd_grp;   /* kept alive by the menu tree */
        /* Shared live section — see rebuild_updates_section. Re-registered
         * here so a full menubar rebuild (UDL changes) points i18n at the
         * fresh section object. */
        i18n_menu_set_live_model(G_MENU_MODEL(upd_grp));
        g_object_unref(upd_grp);
    }
    {
        GMenu *about_grp = g_menu_new();
        g_menu_append(about_grp, "About Nextpad++", "app.help-about");
        g_menu_append_section(help, NULL, G_MENU_MODEL(about_grp));
        g_object_unref(about_grp);
    }
    g_menu_append_submenu(bar, "_Help", G_MENU_MODEL(help));
    g_object_unref(help);

    return G_MENU_MODEL(bar);
}

/* ------------------------------------------------------------------ */
/* Drag-and-drop: file URI list → open in tabs                         */
/* ------------------------------------------------------------------ */

/* GTK4 file drop: GtkDropTarget delivers a GDK_TYPE_FILE_LIST GValue. */
static gboolean on_files_dropped(GtkDropTarget *dt, const GValue *value,
                                 double x, double y, gpointer user)
{
    (void)dt; (void)x; (void)y; (void)user;
    if (!G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return FALSE;
    GSList *files = g_value_get_boxed(value);
    gboolean ok = FALSE;
    for (GSList *l = files; l; l = l->next) {
        char *path = g_file_get_path(G_FILE(l->data));
        if (path) { editor_open_path(path); g_free(path); ok = TRUE; }
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* Q14 — side-panel host auto-hide/show                                */
/* ------------------------------------------------------------------ */
/* The host is a GtkBox holding every dockable panel_frame on the right
 * of hpaned1. Each frame's content widget already toggles visibility on
 * its own; panel_frame mirrors that onto the frame; we mirror frame
 * visibility onto the host so an empty right column collapses to 0 width.
 * Counter stored on the host as a GINT-tagged data key. */
/* GAP-49 — plugin panels dock into the same right-side host. Stored
 * here so plugin.c can attach frames after build time. */
static GtkWidget *g_side_panel_host;
/* GAP-184 — third dock region: the bottom strip (panels side-by-side)
 * living in a vertical paned above the editor's own bottom area. */
static GtkWidget *g_side_panel_host_bottom;
static GtkWidget *g_bottom_dock_paned;
/* GAP-123 (macOS 2ccf0d9) — second host on the LEFT edge; panels move
 * between the two via the title-bar move-dock button. */
static GtkWidget *g_side_panel_host_left;

/* GAP-123 — a frame's host is wherever it currently sits (frames move
 * between the two hosts), never the connect-time user_data. */
static GtkWidget *frame_current_host(GtkWidget *frame) {
    if (g_side_panel_host_left &&
        gtk_widget_is_ancestor(frame, g_side_panel_host_left))
        return g_side_panel_host_left;
    if (g_side_panel_host_bottom &&
        gtk_widget_is_ancestor(frame, g_side_panel_host_bottom))
        return g_side_panel_host_bottom;
    return g_side_panel_host;
}

static void on_panel_frame_show(GtkWidget *frame, gpointer user_data);
static void on_panel_frame_hide(GtkWidget *frame, gpointer user_data);
static void side_dock_register_frame(GtkWidget *frame);   /* GAP-99 */
static void panel_apply_dock_side(GtkWidget *frame);      /* GAP-123 */
static void panel_place_side(GtkWidget *frame, NppDockSide side);

GtkWidget *main_plugin_panel_attach(const char *name, const char *title,
                                    GtkWidget *content, int side_hint)
{
    if (!g_side_panel_host || !content) return NULL;
    GtkWidget *frame = panel_frame_new(name, title, content, NULL, NULL);
    /* GAP-98: born-hidden BEFORE packing/connecting — the frame inherits
     * the content's visible flag (usually TRUE), and hiding it after the
     * handlers were connected emitted a hide for a frame whose show was
     * never seen (the old counter took a phantom −1 and later collapsed
     * the dock with a panel still open). */
    gtk_widget_set_visible(frame, FALSE);
    npp_box_pack(GTK_BOX(g_side_panel_host), frame, TRUE, 0);
    g_signal_connect(frame, "show",
                     G_CALLBACK(on_panel_frame_show), g_side_panel_host);
    g_signal_connect(frame, "hide",
                     G_CALLBACK(on_panel_frame_hide), g_side_panel_host);
    side_dock_register_frame(frame);   /* GAP-99 */
    panel_apply_dock_side(frame);      /* GAP-123 — movable + saved side */
    /* GAP-185 — Windows-parity docking hint (NPPM_DMMREGASDCKDLG uMask):
     * the plugin's requested default region applies only while the user
     * has no remembered side for this panel (right = absent-default in
     * panelstate — the macOS _hasDockKey gate). Deliberately NOT
     * persisted: a hinted panel the user never moves follows its
     * plugin's mask session after session, exactly like macOS. */
    if ((side_hint == NPP_DOCK_LEFT || side_hint == NPP_DOCK_BOTTOM) &&
        panelstate_side(name) == NPP_DOCK_RIGHT)
        panel_place_side(frame, (NppDockSide)side_hint);
    return frame;
}

/* GAP-82 — TRUE while WE move the divider, so the notify::position
 * width-save handler only reacts to user drags. */
static gboolean s_paned_programmatic;
/* TRUE while the pointer is pressed ON the divider handle. GTK fires
 * notify::position during plain allocation too (window mapping, host
 * show) — saving those would record garbage widths (the macOS fix
 * gates on NSApp.currentEvent being a mouse drag; this is the GTK
 * equivalent). */
static gboolean s_paned_user_drag;

static void on_hpaned_press(GtkGestureClick *g, int n_press,
                            double x, double y, gpointer paned) {
    (void)g; (void)n_press; (void)y;
    int pos = gtk_paned_get_position(GTK_PANED(paned));
    if (x >= pos - 10 && x <= pos + 14)   /* on/near the handle */
        s_paned_user_drag = TRUE;
}

static void on_hpaned_release(GtkGestureClick *g, int n_press,
                              double x, double y, gpointer paned) {
    (void)g; (void)n_press; (void)x; (void)y; (void)paned;
    s_paned_user_drag = FALSE;
}

/* GAP-82 — a panel opened before the paned had an allocation (startup
 * restore runs during build_main_window, before the window maps): the
 * width target can't be computed yet, so apply it once the paned is
 * laid out. 50 ms poll, ~5 s give-up. */
typedef struct {
    GtkWidget *paned;
    int        width;
    int        tries;
    int        settle;  /* GAP-123 — re-assert rounds after first apply */
    gboolean   left;    /* GAP-123 — panel pane is the paned's START child */
} PendingPanedPos;

static gboolean apply_pending_paned_pos(gpointer data) {
    PendingPanedPos *pp = data;
    GtkAllocation a;
    gtk_widget_get_allocation(pp->paned, &a);
    if (a.width <= 1) {
        if (++pp->tries < 100) return G_SOURCE_CONTINUE;
        g_object_set_data(G_OBJECT(pp->paned), "npp-pending-pos", NULL);
        g_free(pp);
        return G_SOURCE_REMOVE;   /* never mapped — give up */
    }
    int target = a.width - pp->width >= 200
        ? (pp->left ? pp->width : a.width - pp->width)
        : a.width / 2;
    s_paned_programmatic = TRUE;
    gtk_paned_set_position(GTK_PANED(pp->paned), target);
    s_paned_programmatic = FALSE;
    /* GAP-123 — with two side paneds nested ([left | [editor | right]])
     * the inner paned's allocation changes when the outer one takes its
     * position, invalidating a target computed from the early
     * allocation. Re-assert from the LIVE allocation for a few more
     * ticks so both panes converge on their saved widths regardless of
     * which timer fires first. */
    if (++pp->settle < 4) return G_SOURCE_CONTINUE;
    g_object_set_data(G_OBJECT(pp->paned), "npp-pending-pos", NULL);
    g_free(pp);
    return G_SOURCE_REMOVE;
}

/* GAP-98 — the toolbar panel toggles mirror *_is_visible(), which probes
 * the CONTENT widget; on open the frame shows before the content does, so
 * sync from an idle where both have settled (coalesced). */
static guint s_tb_sync_idle;

static gboolean tb_sync_idle_cb(gpointer d) {
    (void)d;
    s_tb_sync_idle = 0;
    toolbar_sync_panels();
    return G_SOURCE_REMOVE;
}

/* GAP-98 — dock visibility is DERIVED from the children on every change,
 * never counted: the old "npp-visible-count" integer desynced (plugin
 * attach emitted a hide that was never counted as a show; float pop-out /
 * dock-back moved frames without any show/hide at all) and once it hit 0
 * with a panel still visible the whole dock vanished. macOS keeps
 * arrangedSubviews as the single source of truth (SidePanelHost.mm) —
 * this is the GTK equivalent. `opened_frame` is the frame that just
 * became visible (drives the width restore), NULL otherwise. */
static gboolean side_host_any_visible(GtkWidget *host) {
    for (GtkWidget *c = gtk_widget_get_first_child(host); c;
         c = gtk_widget_get_next_sibling(c))
        if (gtk_widget_get_visible(c)) return TRUE;
    return FALSE;
}

/* ── GAP-99 — draggable vertical dividers between stacked panels ─────────
 *
 * macOS (SidePanelHost.mm) stacks docked panels in a vertical NSSplitView:
 * thin draggable dividers, and whenever the SET of docked panels changes
 * (show / hide / pop-out / dock-back) heights snap back to 1/N each —
 * between change events the user's drag positions hold. No persistence
 * across launches (by design, macOS 3c2c4a9). GTK4 has no N-child paned,
 * so N visible frames are re-nested into a chain of N−1 vertical
 * GtkPaneds (frame₀ / (frame₁ / (… / frameₙ₋₁))) rebuilt on every set
 * change; hidden frames park in the host box exactly as before. The
 * rebuild is skipped when the set is unchanged, which is precisely what
 * preserves the user's divider drags. */
#define MAX_DOCK_FRAMES 64
static GtkWidget *s_dock_frames[MAX_DOCK_FRAMES]; /* registration = stack order */
static int        s_dock_frame_n;

/* GAP-123 — the chain state is PER HOST now that panels can dock on
 * either side; it hangs off the host box as object data. */
typedef struct {
    GtkWidget *chain_root;                 /* paned chain when N ≥ 2 */
    GtkWidget *last_set[MAX_DOCK_FRAMES];  /* set at last rebuild */
    int        last_set_n;
    guint      redist_source;
    int        redist_tries;
    gboolean   horizontal;                 /* GAP-184 — bottom strip */
} DockChain;

static DockChain *host_chain(GtkWidget *host) {
    DockChain *dc = g_object_get_data(G_OBJECT(host), "npp-dock-chain");
    if (!dc) {
        dc = g_new0(DockChain, 1);
        g_object_set_data_full(G_OBJECT(host), "npp-dock-chain", dc, g_free);
    }
    return dc;
}

static void side_dock_register_frame(GtkWidget *frame) {
    if (!frame || s_dock_frame_n >= MAX_DOCK_FRAMES) return;
    s_dock_frames[s_dock_frame_n++] = frame;
    /* macOS floor: 24 pt title bar + a content sliver — a divider drag
     * (shrink = FALSE below) can never crush a panel past this. */
    gtk_widget_set_size_request(frame, -1, 40);
}

/* Equalize: every paned's start child is exactly one 1/N slice, so the
 * SAME position value applies at every level of the chain — no need to
 * wait for the inner paneds' own allocations. Retries until the chain
 * root is allocated (startup restore runs before the window maps). */
static gboolean side_dock_redistribute_cb(gpointer d) {
    DockChain *dc = d;
    if (!dc->chain_root) { dc->redist_source = 0; return G_SOURCE_REMOVE; }
    GtkAllocation a;
    gtk_widget_get_allocation(dc->chain_root, &a);
    int extent = dc->horizontal ? a.width : a.height;   /* GAP-184 */
    if (extent <= 1) {
        if (++dc->redist_tries < 600) return G_SOURCE_CONTINUE;
        dc->redist_source = 0;
        return G_SOURCE_REMOVE;   /* never mapped — give up */
    }
    int m = 1;
    for (GtkWidget *p = dc->chain_root; GTK_IS_PANED(p);
         p = gtk_paned_get_end_child(GTK_PANED(p)))
        m++;
    int slice = extent / m;
    for (GtkWidget *p = dc->chain_root; GTK_IS_PANED(p);
         p = gtk_paned_get_end_child(GTK_PANED(p)))
        gtk_paned_set_position(GTK_PANED(p), slice);
    dc->redist_source = 0;
    return G_SOURCE_REMOVE;
}

static void side_dock_schedule_redistribute(DockChain *dc) {
    if (dc->redist_source) g_source_remove(dc->redist_source);
    dc->redist_tries  = 0;
    dc->redist_source = g_timeout_add(16, side_dock_redistribute_cb, dc);
}

static void side_dock_chain_rebuild(GtkWidget *host) {
    DockChain *dc = host_chain(host);
    /* GAP-184 — the bottom strip stacks side-by-side: horizontal paneds
     * (macOS flips the NSSplitView axis the same way). */
    dc->horizontal =
        g_object_get_data(G_OBJECT(host), "npp-dock-bottom") != NULL;
    GtkWidget *vis[MAX_DOCK_FRAMES];
    int n = 0;
    for (int i = 0; i < s_dock_frame_n; i++) {
        GtkWidget *f = s_dock_frames[i];
        GtkWidget *p = f ? gtk_widget_get_parent(f) : NULL;
        if (!p || !gtk_widget_get_visible(f)) continue;
        /* Docked = in THIS host box or inside THIS host's chain; a
         * floating frame's parent is its float window, and a frame
         * docked on the other side fails both tests — excluded. */
        if (p != host &&
            !(dc->chain_root && gtk_widget_is_ancestor(f, dc->chain_root)))
            continue;
        vis[n++] = f;
    }

    /* Unchanged set → keep the user's divider drags (the macOS rule). */
    if (n == dc->last_set_n) {
        gboolean same = TRUE;
        for (int i = 0; i < n; i++)
            if (vis[i] != dc->last_set[i]) { same = FALSE; break; }
        if (same) return;
    }
    memcpy(dc->last_set, vis, sizeof(vis[0]) * (size_t)n);
    dc->last_set_n = n;

    /* GAP-102 — the rebuild unparents frames; if the window's focused
     * widget sits inside the dock, GTK clears the focus chain across
     * the paneds mid-teardown and logs stale focus-child warnings.
     * Hand focus to the editor first (the natural post-close target). */
    {
        GtkRoot *root = gtk_widget_get_root(host);
        if (GTK_IS_WINDOW(root)) {
            GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(root));
            if (focus && gtk_widget_is_ancestor(focus, host)) {
                GtkWidget *sci = current_sci();
                if (sci) gtk_widget_grab_focus(sci);
                else     gtk_window_set_focus(GTK_WINDOW(root), NULL);
            }
        }
    }

    /* Normalize: EVERY frame still inside the old chain — visible or
     * not — back into the host box BEFORE the chain is dropped. A frame
     * that just went hidden is not in vis[] but still sits in the old
     * chain; dropping the root without rescuing it would finalize the
     * frame (and the panel content) with the paneds. */
    if (dc->chain_root) {
        for (int i = 0; i < s_dock_frame_n; i++) {
            GtkWidget *f = s_dock_frames[i];
            if (!f || !gtk_widget_is_ancestor(f, dc->chain_root)) continue;
            g_object_ref(f);
            gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(f)), f);
            npp_box_pack(GTK_BOX(host), f, TRUE, 0);
            g_object_unref(f);
        }
        gtk_box_remove(GTK_BOX(host), dc->chain_root);
        dc->chain_root = NULL;
    }
    if (n < 2) return;   /* 0/1 panels: no dividers; the box handles it */

    GtkWidget *tail = NULL;
    for (int i = 0; i < n - 1; i++) {
        GtkWidget *pd = gtk_paned_new(dc->horizontal
            ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL);
        gtk_widget_set_vexpand(pd, TRUE);
        if (dc->horizontal) gtk_widget_set_hexpand(pd, TRUE);
        gtk_paned_set_shrink_start_child(GTK_PANED(pd), FALSE);
        gtk_paned_set_shrink_end_child(GTK_PANED(pd), FALSE);
        /* Outer-height changes go to the bottom-most panel (macOS: the
         * flexible last subview absorbs window resizes). */
        gtk_paned_set_resize_start_child(GTK_PANED(pd), FALSE);
        gtk_paned_set_resize_end_child(GTK_PANED(pd), TRUE);
        if (tail) gtk_paned_set_end_child(GTK_PANED(tail), pd);
        else      dc->chain_root = pd;
        g_object_ref(vis[i]);
        gtk_box_remove(GTK_BOX(host), vis[i]);
        gtk_paned_set_start_child(GTK_PANED(pd), vis[i]);
        g_object_unref(vis[i]);
        tail = pd;
    }
    g_object_ref(vis[n - 1]);
    gtk_box_remove(GTK_BOX(host), vis[n - 1]);
    gtk_paned_set_end_child(GTK_PANED(tail), vis[n - 1]);
    g_object_unref(vis[n - 1]);
    npp_box_pack(GTK_BOX(host), dc->chain_root, TRUE, 0);
    side_dock_schedule_redistribute(dc);
    if (g_getenv("NPP_PANEL_DEBUG"))
        g_message("[panel] chain rebuilt: n=%d horizontal=%d",
                  n, dc->horizontal);
}

/* GAP-184 — deferred bottom-strip expansion (the 6455974 lesson carried
 * as design: expand from the PERSISTED height, never the live frame, and
 * defer until the paned is allocated — startup restore runs pre-map). */
typedef struct { GtkWidget *paned; int strip; int tries; } BottomPending;

static gboolean apply_bottom_pending(gpointer d)
{
    BottomPending *bp = d;
    GtkAllocation a;
    gtk_widget_get_allocation(bp->paned, &a);
    if (a.height <= 1) {
        if (++bp->tries < 600) return G_SOURCE_CONTINUE;
        g_object_set_data(G_OBJECT(bp->paned), "npp-bottom-pending", NULL);
        g_free(bp);
        return G_SOURCE_REMOVE;
    }
    int strip = bp->strip > 0 ? bp->strip : MAX(160, a.height * 3 / 10);
    if (strip > a.height - 200) strip = MAX(120, a.height - 200);
    s_paned_programmatic = TRUE;
    gtk_paned_set_position(GTK_PANED(bp->paned), a.height - strip);
    s_paned_programmatic = FALSE;
    if (g_getenv("NPP_PANEL_DEBUG"))
        g_message("[panel] bottom deferred apply: H=%d strip=%d pos=%d",
                  a.height, strip, a.height - strip);
    g_object_set_data(G_OBJECT(bp->paned), "npp-bottom-pending", NULL);
    g_free(bp);
    return G_SOURCE_REMOVE;
}

static void bottom_strip_expand(GtkWidget *frame)
{
    if (!g_bottom_dock_paned) return;
    int saved = panelstate_saved_height(frame);
    GtkAllocation a;
    gtk_widget_get_allocation(g_bottom_dock_paned, &a);
    if (a.height <= 1) {
        BottomPending *bp = g_object_get_data(G_OBJECT(g_bottom_dock_paned),
                                              "npp-bottom-pending");
        if (bp) { bp->strip = saved; return; }   /* newer open wins */
        bp = g_new0(BottomPending, 1);
        bp->paned = g_bottom_dock_paned;
        bp->strip = saved;
        g_object_set_data(G_OBJECT(g_bottom_dock_paned),
                          "npp-bottom-pending", bp);
        g_timeout_add(50, apply_bottom_pending, bp);
        return;
    }
    int strip = saved > 0 ? saved : MAX(160, a.height * 3 / 10);
    if (strip > a.height - 200) strip = MAX(120, a.height - 200);
    s_paned_programmatic = TRUE;
    gtk_paned_set_position(GTK_PANED(g_bottom_dock_paned), a.height - strip);
    s_paned_programmatic = FALSE;
}

static void side_host_recount(GtkWidget *host, GtkWidget *opened_frame) {
    GtkWidget *frame = opened_frame;
    GtkWidget *paned = GTK_WIDGET(g_object_get_data(G_OBJECT(host),
                                                    "npp-hpaned"));
    side_dock_chain_rebuild(host);   /* GAP-99 — re-nest on set change */
    /* GAP-184 — the bottom strip expands/collapses through its own
     * vertical paned; the side branches below are width logic. Collapse
     * = hide the host (GtkPaned drops the handle for a hidden child and
     * hands the space back — no divider-thickness games needed, unlike
     * the macOS NSSplitView fight in 6455974). Expand only when the
     * strip was collapsed: stacking a second panel into an open strip
     * must never jump the height the user chose (GAP-82 rule). */
    if (host == g_side_panel_host_bottom) {
        gboolean was_hidden = !gtk_widget_get_visible(host);
        if (side_host_any_visible(host)) {
            gtk_widget_show(host);
            if (was_hidden) bottom_strip_expand(opened_frame);
        } else {
            gtk_widget_hide(host);
        }
        if (g_getenv("NPP_PANEL_DEBUG"))
            g_message("[panel] bottom host: visible=%d pos=%d",
                      side_host_any_visible(host),
                      g_bottom_dock_paned
                        ? gtk_paned_get_position(GTK_PANED(g_bottom_dock_paned))
                        : -1);
        if (!s_tb_sync_idle)
            s_tb_sync_idle = g_idle_add(tb_sync_idle_cb, NULL);
        return;
    }
    if (side_host_any_visible(host)) {
        /* GAP-82 (macOS 619750a): position the divider only when the
         * pane was COLLAPSED — stacking a second panel into an open
         * pane must never jump the width the user chose. */
        gboolean was_hidden = !gtk_widget_get_visible(host);
        gtk_widget_show(host);
        if (paned && was_hidden) {
            GtkAllocation a;
            gtk_widget_get_allocation(paned, &a);
            /* The OPENING panel's remembered width (fallback: the classic
             * 300 px so the frame buttons aren't clipped on first open);
             * half the window when too narrow. Width convention: width =
             * paned.width - position, same formula the save side uses, so
             * the handle bias cancels out. */
            int w = panelstate_saved_width(frame);
            /* GAP-123 — the left host is the paned's START child, so
             * its width IS the divider position (the right host's is
             * paned.width − position). */
            gboolean left =
                g_object_get_data(G_OBJECT(host), "npp-dock-left") != NULL;
            if (a.width <= 1) {
                /* Paned not laid out yet (startup restore) — defer. */
                PendingPanedPos *pp = g_object_get_data(G_OBJECT(paned),
                                                        "npp-pending-pos");
                if (pp) {
                    pp->width = w;   /* newer open wins */
                    pp->left  = left;
                } else {
                    pp = g_new0(PendingPanedPos, 1);
                    pp->paned = paned;
                    pp->width = w;
                    pp->left  = left;
                    g_object_set_data(G_OBJECT(paned), "npp-pending-pos", pp);
                    g_timeout_add(50, apply_pending_paned_pos, pp);
                }
            } else {
                int target = a.width - w >= 200
                    ? (left ? w : a.width - w)
                    : a.width / 2;
                s_paned_programmatic = TRUE;
                gtk_paned_set_position(GTK_PANED(paned), target);
                s_paned_programmatic = FALSE;
            }
        }
    } else {
        gtk_widget_hide(host);
    }
    if (!s_tb_sync_idle)
        s_tb_sync_idle = g_idle_add(tb_sync_idle_cb, NULL);
}

static void on_panel_frame_show(GtkWidget *frame, gpointer user_data) {
    (void)user_data;   /* GAP-123 — resolve the CURRENT host, not the
                        * connect-time one; frames move between hosts. */
    side_host_recount(frame_current_host(frame), frame);
}

static void on_panel_frame_hide(GtkWidget *frame, gpointer user_data) {
    (void)user_data;
    /* A hidden frame is still parented in its host (box or chain), so
     * the ancestor walk resolves the right side. */
    side_host_recount(frame_current_host(frame), NULL);
}

/* GAP-98 — floating.c moves frames in/out of the dock without any
 * show/hide emission; it calls this hook after each transition.
 * GAP-123: recount BOTH hosts — a pop-out from the left host must
 * collapse the left pane even though dock-back targets the right. */
static void side_host_dock_changed(GtkWidget *frame_or_null) {
    if (g_side_panel_host)
        side_host_recount(g_side_panel_host, frame_or_null);
    if (g_side_panel_host_left)
        side_host_recount(g_side_panel_host_left, NULL);
    if (g_side_panel_host_bottom)                       /* GAP-184 */
        side_host_recount(g_side_panel_host_bottom, NULL);
}

/* GAP-184 — host for a dock region (macOS _hostForSide:). */
static GtkWidget *host_for_side(NppDockSide side) {
    switch (side) {
    case NPP_DOCK_LEFT:   return g_side_panel_host_left;
    case NPP_DOCK_BOTTOM: return g_side_panel_host_bottom;
    case NPP_DOCK_RIGHT:  default: return g_side_panel_host;
    }
}

/* GAP-184 — per-region frame minimums: side stacks floor the HEIGHT
 * (title bar + sliver, 40), the bottom strip floors the WIDTH (150 —
 * the macOS horizontal minimum) so side-by-side dividers can't crush a
 * panel to nothing. */
static void panel_frame_apply_min(GtkWidget *frame, NppDockSide side) {
    if (side == NPP_DOCK_BOTTOM)
        gtk_widget_set_size_request(frame, 150, 40);
    else
        gtk_widget_set_size_request(frame, -1, 40);
}

/* GAP-123/184 — the panel_frame dock-button hook: reparent the frame
 * into the host for the requested region, persist the side, refresh the
 * chrome (macOS _movePanel:toSide:). Popped frames never show the
 * buttons (chrome collapses), so the frame is always docked here. */
static void panel_move_dock_side(GtkWidget *frame, NppDockSide side) {
    if (!frame) return;
    GtkWidget *src = frame_current_host(frame);
    GtkWidget *dst = host_for_side(side);
    if (!dst || src == dst) return;

    /* Same focus rescue as the chain rebuild — the reparent unparents
     * the frame with the focus chain live. */
    GtkRoot *root = gtk_widget_get_root(frame);
    if (GTK_IS_WINDOW(root)) {
        GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(root));
        if (focus && gtk_widget_is_ancestor(focus, frame)) {
            GtkWidget *sci = current_sci();
            if (sci) gtk_widget_grab_focus(sci);
            else     gtk_window_set_focus(GTK_WINDOW(root), NULL);
        }
    }

    g_object_ref(frame);
    gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(frame)), frame);
    npp_box_pack(GTK_BOX(dst), frame, TRUE, 0);
    g_object_unref(frame);

    panel_frame_set_dock_side(frame, side);
    panel_frame_apply_min(frame, side);
    const char *nm = panel_frame_get_name(frame);
    if (nm) panelstate_note_side_v(nm, side);
    if (g_getenv("NPP_PANEL_DEBUG"))
        g_message("[panel] move %s -> %s", nm ? nm : "?",
                  side == NPP_DOCK_LEFT ? "left" :
                  side == NPP_DOCK_BOTTOM ? "bottom" : "right");

    side_host_recount(src, NULL);
    side_host_recount(dst, gtk_widget_get_visible(frame) ? frame : NULL);
}

/* GAP-123/184 — apply a persisted dock region to a (hidden, box-packed)
 * frame at build/attach time, and enable its dock buttons. */
static void panel_apply_dock_side(GtkWidget *frame) {
    panel_frame_set_movable(frame, TRUE);
    const char *nm = panel_frame_get_name(frame);
    if (!nm) return;
    panel_place_side(frame, panelstate_side(nm));
}

/* Reparent a (hidden, box-packed) frame into the host for `side` without
 * touching panelstate — shared by the persisted-side apply above and the
 * GAP-185 plugin dock hint. Right is where frames are born; no-op. */
static void panel_place_side(GtkWidget *frame, NppDockSide side) {
    GtkWidget *dst = host_for_side(side);
    if (side == NPP_DOCK_RIGHT || !dst) return;
    g_object_ref(frame);
    gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(frame)), frame);
    npp_box_pack(GTK_BOX(dst), frame, TRUE, 0);
    g_object_unref(frame);
    panel_frame_set_dock_side(frame, side);
    panel_frame_apply_min(frame, side);
}

/* GAP-82 — a user drag of the hpaned divider resized the side pane:
 * remember the new width for every panel docked in it. Programmatic
 * moves (side_host_bump) and window resizes with the host hidden are
 * filtered; panelstate ignores widths < 150 (collapse drags). */
static void on_hpaned_position(GObject *paned, GParamSpec *pspec,
                               gpointer host) {
    (void)pspec;
    if (s_paned_programmatic || !s_paned_user_drag) return;
    if (!gtk_widget_get_visible(GTK_WIDGET(host))) return;
    GtkAllocation a;
    gtk_widget_get_allocation(GTK_WIDGET(paned), &a);
    /* GAP-123 — the left host is the paned's START child: its width IS
     * the position; the right host's is width − position. Widths save
     * only to panels docked in the dragged host. */
    gboolean left =
        g_object_get_data(G_OBJECT(host), "npp-dock-left") != NULL;
    int pos = gtk_paned_get_position(GTK_PANED(paned));
    panelstate_note_width_host(left ? pos : a.width - pos,
                               GTK_WIDGET(host));
}

/* GAP-184 — a user drag of the bottom-strip divider resized the strip:
 * remember the new HEIGHT for every panel docked in it (the vertical
 * twin of on_hpaned_position; macOS _saveBottomPanelHeight). */
static void on_bottom_paned_position(GObject *paned, GParamSpec *pspec,
                                     gpointer host)
{
    (void)pspec;
    if (s_paned_programmatic || !s_paned_user_drag) return;
    if (!gtk_widget_get_visible(GTK_WIDGET(host))) return;
    GtkAllocation a;
    gtk_widget_get_allocation(GTK_WIDGET(paned), &a);
    int h = a.height - gtk_paned_get_position(GTK_PANED(paned));
    panelstate_note_height_host(h, GTK_WIDGET(host));
}

/* ------------------------------------------------------------------ */
/* Window lifecycle                                                    */
/* ------------------------------------------------------------------ */

static gboolean on_window_delete(GtkWindow *w, gpointer ud)
{
    (void)w;
    GtkApplication *app = GTK_APPLICATION(ud);
    /* Capture window geometry now — once delete-event returns, the
     * toplevel starts tearing down and size queries become unreliable. */
    if (g_window) {
        int ww = 0, wh = 0, wx = 0, wy = 0;
        gtk_window_get_size(GTK_WINDOW(g_window), &ww, &wh);
        npp_window_get_origin(GTK_WINDOW(g_window), &wx, &wy);  /* GH #7 */
        gboolean maxim = gtk_window_is_maximized(GTK_WINDOW(g_window));
        session_stash_geometry(ww, wh, wx, wy, maxim);
    }
    /* GH #19 — no session_save here: editor_close_all_quit saves ONCE,
     * after the quit snapshots (see action_quit). Geometry was stashed
     * above, so the single save still records the frame. */
    /* GAP-82/83 — final width/float capture + freeze (this quit route
     * never ran prefs_save at all before; the freeze writes config). */
    panelstate_freeze();
    /* BEFORESHUTDOWN/SHUTDOWN fire inside editor_close_all_quit at the
     * committed point (GAP-80) — a cancelled quit fires neither. */
    editor_close_all_quit(G_APPLICATION(app));
    /* If editor_close_all_quit didn't dispatch g_application_quit (user
     * cancelled), suppress the delete. */
    return TRUE;
}

/* Search Results panel-frame close (× in its title bar): route to the
 * panel's own hide so the paned divider collapses cleanly. */
static void sresults_panel_close(GtkWidget *frame, gpointer user)
{
    (void)frame; (void)user;
    searchresults_set_visible(FALSE);
}

/* macOS #174 / GAP-172 (a5959dd #313) — double-click on a status-bar
 * token pops the matching LIVE menu-bar model at the label (Language,
 * Encoding, EOL Conversion). One-shot GtkPopoverMenu; teardown is
 * deferred out of the closed emission (same pattern as npp_menu.c). */
static gboolean statusbar_popup_teardown_idle(gpointer w)
{
    gtk_widget_unparent(GTK_WIDGET(w));
    return G_SOURCE_REMOVE;
}
static void on_statusbar_popup_closed(GtkPopover *p, gpointer ud)
{
    (void)ud;
    g_idle_add_full(G_PRIORITY_HIGH, statusbar_popup_teardown_idle, p, NULL);
}
static void statusbar_open_menu(GMenu *model, GtkWidget *anchor)
{
    if (!model || !anchor) return;
    GtkWidget *pop = gtk_popover_menu_new_from_model(G_MENU_MODEL(model));
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_TOP);
    gtk_widget_set_parent(pop, anchor);
    g_signal_connect(pop, "closed", G_CALLBACK(on_statusbar_popup_closed), NULL);
    gtk_popover_popup(GTK_POPOVER(pop));
}
static void statusbar_open_language_menu(GtkWidget *anchor)
{
    statusbar_open_menu(g_language_menu, anchor);
}
static void statusbar_open_encoding_menu(GtkWidget *anchor)
{
    statusbar_open_menu(g_encoding_menu, anchor);
}
static void statusbar_open_eol_menu(GtkWidget *anchor)
{
    statusbar_open_menu(g_eol_menu, anchor);
}
/* GAP-172 — INS/OVR has no menu (Windows parity either): toggle overtype
 * on the current editor and refresh the token right away (SCN_UPDATEUI
 * would only catch it on the next caret move). */
static void statusbar_toggle_overtype(GtkWidget *anchor)
{
    (void)anchor;
    if (!current_sci()) return;
    sci_send(SCI_EDITTOGGLEOVERTYPE, 0, 0);
    statusbar_set_overtype(sci_send(SCI_GETOVERTYPE, 0, 0) != 0);
}
/* GAP-173 — the Zoom token resets through the same resetZoom: routing
 * as View ▸ Zoom (GAP-115: a focused zoomable panel wins, else the
 * editor); SCN_ZOOM then refreshes the token. */
static void statusbar_zoom_reset(GtkWidget *anchor)
{
    (void)anchor;
    action_zoom_reset(NULL, NULL, NULL);
}

#if !GLIB_CHECK_VERSION(2, 74, 0)
/* One-shot timeout shim for glib < 2.74 — see the call site in
 * build_main_window (docs/08 legacy tier). */
static gboolean npp_restore_plugins_once(gpointer d)
{
    (void)d;
    panelstate_restore_plugins();
    return G_SOURCE_REMOVE;
}
#endif

static void on_main_window_active(GObject *win, GParamSpec *ps, gpointer ud);
static void build_main_window(GtkApplication *app)
{
    g_window = GTK_APPLICATION_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(GTK_WINDOW(g_window), "Nextpad++");
    g_signal_connect(g_window, "notify::is-active", G_CALLBACK(on_main_window_active), NULL);
    /* Restore saved frame from session.xml; fall back to 1280×760 — the
     * width that fits the 32-button toolbar without overflow, similar to
     * macOS's 1100×720 minimum content size. */
    {
        int sw = 0, sh = 0, sx = 0, sy = 0;
        gboolean smax = FALSE;
        if (session_get_saved_geometry(&sw, &sh, &sx, &sy, &smax)
            && sw > 200 && sh > 200) {
            gtk_window_set_default_size(GTK_WINDOW(g_window), sw, sh);
            /* GH #7 — position restores on first map (X11 only; the
             * surface doesn't exist yet at this point). */
            if (sx > NPP_POS_UNSET && sy > NPP_POS_UNSET) {
                s_restore_x = sx; s_restore_y = sy;
                g_signal_connect(g_window, "map",
                                 G_CALLBACK(on_window_first_map), NULL);
            }
            if (smax)
                gtk_window_maximize(GTK_WINDOW(g_window));
        } else {
            gtk_window_set_default_size(GTK_WINDOW(g_window), 1280, 760);
        }
    }
    g_signal_connect(g_window, "close-request",
                     G_CALLBACK(on_window_delete), app);

    /* Layout (matches macOS port topology, all toggled via View → Panels):
     *
     *   vbox
     *     toolbar
     *     hpaned (workspace | center)
     *       workspace (left, hidden)
     *       hpaned2 (doclist | center)
     *         doclist (left, hidden)
     *         hpaned3 (notebook | docmap)
     *           vpaned (notebook / searchresults)
     *             notebook (center)
     *             searchresults (bottom, hidden)
     *           docmap (right, hidden)
     *     statusbar (bottom)
     *
     * Side panels follow the macOS port's docking convention; user toggles
     * them via View → Panels. */
    GtkWidget *vbox     = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *toolbar  = toolbar_init(GTK_WIDGET(g_window));
    g_toolbar_widget = toolbar;      /* GAP-154 — chrome-hiding handle */
    GtkWidget *primary  = editor_init(GTK_WIDGET(g_window));
    /* G14 — wrap primary in a horizontal GtkPaned with a hidden secondary
     * pane that hosts cloned Scintilla widgets sharing the document. */
    GtkWidget *notebook = split_init(primary, GTK_WIDGET(g_window));

    GtkWidget *workspace = workspace_init(GTK_WIDGET(g_window));
    GtkWidget *doclist   = doclist_init();
    GtkWidget *funclist  = funclist_init();
    GtkWidget *docmap    = docmap_init();
    GtkWidget *sresults  = searchresults_init();
    GtkWidget *gitpanel  = gitpanel_init(GTK_WIDGET(g_window));
    GtkWidget *mdpanel   = mdpreview_init(GTK_WIDGET(g_window));
    GtkWidget *statusbar = statusbar_init();
    g_statusbar_widget = statusbar;  /* GAP-154 — chrome-hiding handle */
    statusbar_set_token_dblclick(STATUSBAR_TOKEN_LANG, statusbar_open_language_menu);
    statusbar_set_token_dblclick(STATUSBAR_TOKEN_ENC,  statusbar_open_encoding_menu);
    statusbar_set_token_dblclick(STATUSBAR_TOKEN_EOL,  statusbar_open_eol_menu);
    statusbar_set_token_dblclick(STATUSBAR_TOKEN_OVR,  statusbar_toggle_overtype);
    statusbar_set_token_dblclick(STATUSBAR_TOKEN_ZOOM, statusbar_zoom_reset);

    /* Q1 — match macOS: editor on LEFT, all side panels packed to RIGHT
     * inside a single side-panel host. macOS: MainWindowController.mm:2665
     *
     *   hpaned1  (horizontal)
     *     vpaned (vertical) ─── pack1 (LEFT, the editor body)
     *       notebook         ← top
     *       searchresults    ← bottom (collapsible)
     *     side_panel_host ─── pack2 (RIGHT, collapsible)
     *       GtkBox vertical stack of every dockable panel
     *
     * The host collapses to width 0 when every panel inside is hidden. */
    /* G34 — wrap each side panel in a uniform PanelFrame (24-px title bar
     * with [pop_out] [×] buttons). Pop-out is dispatched to floating.c via
     * the name passed in here, which must match the floating_register()
     * call below. Wrapping is opt-in per panel — searchresults lives in
     * its own vpaned slot and still gets a frame so its chrome matches. */
    GtkWidget *sresults_frame  = sresults
        ? panel_frame_new("searchresults", "Search results", sresults,
                          sresults_panel_close, NULL) : NULL;
    /* The Search Results panel has no floating counterpart on macOS —
     * only the close × is wired; hide the detach button. */
    if (sresults_frame) panel_frame_set_detachable(sresults_frame, FALSE);
    GtkWidget *doclist_frame   = doclist
        ? panel_frame_new("doclist",   "Document List",  doclist,   NULL, NULL) : NULL;
    GtkWidget *workspace_frame = workspace
        ? panel_frame_new("workspace", "Folder as Workspace", workspace, NULL, NULL) : NULL;
    GtkWidget *funclist_frame  = funclist
        ? panel_frame_new("funclist",  "Function List",  funclist,  NULL, NULL) : NULL;
    GtkWidget *docmap_frame    = docmap
        ? panel_frame_new("docmap",    "Document Map",   docmap,    NULL, NULL) : NULL;
    GtkWidget *gitpanel_frame  = gitpanel
        ? panel_frame_new("gitpanel",  "Source Control", gitpanel,  NULL, NULL) : NULL;
    GtkWidget *mdpanel_frame   = mdpanel
        ? panel_frame_new("mdpreview", "Markdown Preview", mdpanel, NULL, NULL) : NULL;
    /* Q-align macOS projects_panel.png — initialise + wrap Project Panel. */
    GtkWidget *projectw = project_init(GTK_WIDGET(g_window));
    GtkWidget *project_frame = projectw
        ? panel_frame_new("project", "Project Panel", projectw, NULL, NULL) : NULL;

    /* Character Panel + Clipboard History — were previously initialised
     * but not packed; the toggle actions had no widget to address. Hook
     * them up alongside the other side panels. */
    GtkWidget *charpanelw   = charpanel_init(GTK_WIDGET(g_window));
    GtkWidget *charpanel_frame = charpanelw
        ? panel_frame_new("charpanel", "Character Panel", charpanelw, NULL, NULL) : NULL;
    GtkWidget *cliphistoryw   = cliphistory_init(GTK_WIDGET(g_window));
    GtkWidget *cliphistory_frame = cliphistoryw
        ? panel_frame_new("cliphistory", "Clipboard History", cliphistoryw, NULL, NULL) : NULL;

    /* GAP-184 (macOS 8b22e9d) — bottom dock strip: [editor / bottom
     * host] nested as the TOP pane of the search split, so Search
     * Results keeps its exact divider semantics and stays at the very
     * bottom, below the strip. Topology note: macOS's search split
     * wraps the whole editor+sides area; the Linux one spans the editor
     * column only, so the strip follows the Linux convention and spans
     * the editor column — documented divergence (docs/13 GAP-184). */
    GtkWidget *side_panel_host_bottom =
        gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    g_side_panel_host_bottom = side_panel_host_bottom;
    g_object_set_data(G_OBJECT(side_panel_host_bottom), "npp-dock-bottom",
                      GINT_TO_POINTER(1));
    GtkWidget *bottom_dock_paned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    g_bottom_dock_paned = bottom_dock_paned;
    gtk_paned_pack1(GTK_PANED(bottom_dock_paned), notebook, TRUE, FALSE);
    gtk_paned_pack2(GTK_PANED(bottom_dock_paned), side_panel_host_bottom,
                    FALSE, FALSE);
    gtk_widget_hide(side_panel_host_bottom);   /* collapsed until a panel docks */

    GtkWidget *vpaned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_paned_pack1(GTK_PANED(vpaned), bottom_dock_paned, TRUE, FALSE);
    if (sresults_frame) gtk_paned_pack2(GTK_PANED(vpaned), sresults_frame, FALSE, FALSE);

    GtkWidget *side_panel_host = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_side_panel_host = side_panel_host;   /* GAP-49 — plugin panel dock */
    if (doclist_frame)   npp_box_pack(GTK_BOX(side_panel_host), doclist_frame, TRUE, 0);
    if (workspace_frame) npp_box_pack(GTK_BOX(side_panel_host), workspace_frame, TRUE, 0);
    if (funclist_frame)  npp_box_pack(GTK_BOX(side_panel_host), funclist_frame, TRUE, 0);
    if (docmap_frame)    npp_box_pack(GTK_BOX(side_panel_host), docmap_frame, TRUE, 0);
    if (gitpanel_frame)  npp_box_pack(GTK_BOX(side_panel_host), gitpanel_frame, TRUE, 0);
    if (mdpanel_frame)   npp_box_pack(GTK_BOX(side_panel_host), mdpanel_frame, TRUE, 0);
    if (project_frame)   npp_box_pack(GTK_BOX(side_panel_host), project_frame, TRUE, 0);
    if (charpanel_frame)   npp_box_pack(GTK_BOX(side_panel_host), charpanel_frame, TRUE, 0);
    if (cliphistory_frame) npp_box_pack(GTK_BOX(side_panel_host), cliphistory_frame, TRUE, 0);
    /* Q14/GAP-98 — collapse host when every panel inside is hidden;
     * reveal it (and set a reasonable paned position) when any becomes
     * visible. Derived from the children by side_host_recount on every
     * frame show/hide — never counted.
     * Note: NO `no_show_all` here — show_all must recurse into every frame
     * so the title bar, separator and inner panel widgets get prepared.
     * We then hide the host explicitly at the bottom of build_main_window
     * after all panel contents have been hidden. */

    GtkWidget *hpaned1 = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(hpaned1), vpaned,          TRUE,  FALSE);
    gtk_paned_pack2(GTK_PANED(hpaned1), side_panel_host, FALSE, TRUE);
    g_object_set_data(G_OBJECT(side_panel_host), "npp-hpaned", hpaned1);
    /* GAP-82 — track user divider drags for per-panel width memory.
     * The capture-phase gesture flags presses that land on the handle;
     * only position changes during such a press are real drags. */
    {
        GtkGesture *g = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), GDK_BUTTON_PRIMARY);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g),
                                                   GTK_PHASE_CAPTURE);
        g_signal_connect(g, "pressed",  G_CALLBACK(on_hpaned_press),   hpaned1);
        g_signal_connect(g, "released", G_CALLBACK(on_hpaned_release), hpaned1);
        gtk_widget_add_controller(hpaned1, GTK_EVENT_CONTROLLER(g));
    }
    g_signal_connect(hpaned1, "notify::position",
                     G_CALLBACK(on_hpaned_position), side_panel_host);

    /* GAP-123 (macOS 2ccf0d9) — second host on the LEFT edge. The macOS
     * 3-subview split [left | editor | right] becomes two nested paneds:
     * hpaned0 = [left host | hpaned1] where hpaned1 = [editor | right].
     * Both edge panes collapse when empty; panels move between hosts via
     * the title-bar move-dock button. */
    GtkWidget *side_panel_host_left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_side_panel_host_left = side_panel_host_left;
    g_object_set_data(G_OBJECT(side_panel_host_left), "npp-dock-left",
                      GINT_TO_POINTER(1));
    GtkWidget *hpaned0 = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(hpaned0), side_panel_host_left, FALSE, TRUE);
    gtk_paned_pack2(GTK_PANED(hpaned0), hpaned1,              TRUE,  FALSE);
    g_object_set_data(G_OBJECT(side_panel_host_left), "npp-hpaned", hpaned0);
    {
        GtkGesture *g = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), GDK_BUTTON_PRIMARY);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g),
                                                   GTK_PHASE_CAPTURE);
        g_signal_connect(g, "pressed",  G_CALLBACK(on_hpaned_press),   hpaned0);
        g_signal_connect(g, "released", G_CALLBACK(on_hpaned_release), hpaned0);
        gtk_widget_add_controller(hpaned0, GTK_EVENT_CONTROLLER(g));
    }
    g_signal_connect(hpaned0, "notify::position",
                     G_CALLBACK(on_hpaned_position), side_panel_host_left);
    /* Starts empty — collapse until a panel moves in. */
    gtk_widget_hide(side_panel_host_left);

    /* GAP-184 — bottom-strip divider: same user-drag gating as the side
     * panes, saving the strip HEIGHT (paned height − position) to every
     * panel docked in the strip. */
    {
        GtkGesture *g = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), GDK_BUTTON_PRIMARY);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g),
                                                   GTK_PHASE_CAPTURE);
        g_signal_connect(g, "pressed",  G_CALLBACK(on_hpaned_press),   bottom_dock_paned);
        g_signal_connect(g, "released", G_CALLBACK(on_hpaned_release), bottom_dock_paned);
        gtk_widget_add_controller(bottom_dock_paned, GTK_EVENT_CONTROLLER(g));
    }
    g_signal_connect(bottom_dock_paned, "notify::position",
                     G_CALLBACK(on_bottom_paned_position),
                     side_panel_host_bottom);

    /* Q14 — wire each frame's show/hide to the host visibility counter. */
    GtkWidget *side_frames[] = {
        doclist_frame, workspace_frame, funclist_frame,
        docmap_frame,  gitpanel_frame,  mdpanel_frame, project_frame,
        charpanel_frame, cliphistory_frame,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(side_frames); i++) {
        if (!side_frames[i]) continue;
        g_signal_connect(side_frames[i], "show",
                         G_CALLBACK(on_panel_frame_show), side_panel_host);
        g_signal_connect(side_frames[i], "hide",
                         G_CALLBACK(on_panel_frame_hide), side_panel_host);
        side_dock_register_frame(side_frames[i]);   /* GAP-99 */
    }

    /* G22 incremental search bar — revealer above the status bar.
     * GAP-142: full macOS IncrementalSearchBar widget set — separator,
     * Find: label, entry, ◀/▶, Match Case, status, ✕. */
    g_isearch_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(g_isearch_revealer),
                                     GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    {
        GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        npp_box_pack(GTK_BOX(outer),
                     gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, 0);
        GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        gtk_container_set_border_width(GTK_CONTAINER(bar), 4);
        GtkWidget *lbl = gtk_label_new(i18n_translate("Find:"));
        g_isearch_entry = gtk_search_entry_new();
        gtk_widget_set_hexpand(g_isearch_entry, TRUE);
        g_object_set(g_isearch_entry, "placeholder-text",
                     "Type to search…", NULL);
        g_signal_connect(g_isearch_entry, "search-changed",
                         G_CALLBACK(on_isearch_changed), NULL);
        {
            /* CAPTURE phase: GtkSearchEntry's inner GtkText consumes
             * Return (activate) and Escape (stop-search) before a
             * bubble-phase controller would ever see them. */
            GtkEventController *kc = gtk_event_controller_key_new();
            gtk_event_controller_set_propagation_phase(kc,
                GTK_PHASE_CAPTURE);
            g_signal_connect(kc, "key-pressed",
                             G_CALLBACK(on_isearch_keypress), NULL);
            gtk_widget_add_controller(g_isearch_entry, kc);
        }
        GtkWidget *prev = gtk_button_new_with_label("◀");
        GtkWidget *next = gtk_button_new_with_label("▶");
        gtk_widget_set_tooltip_text(prev, i18n_translate("Find Previous (Shift+Enter)"));
        gtk_widget_set_tooltip_text(next, i18n_translate("Find Next (Enter)"));
        g_signal_connect(prev, "clicked", G_CALLBACK(on_isearch_prev), NULL);
        g_signal_connect(next, "clicked", G_CALLBACK(on_isearch_next), NULL);
        g_isearch_case = gtk_check_button_new_with_label(i18n_translate("Match Case"));
        g_signal_connect(g_isearch_case, "toggled",
                         G_CALLBACK(on_isearch_case_toggled), NULL);
        g_isearch_status = gtk_label_new("");
        gtk_widget_set_size_request(g_isearch_status, 80, -1);
        gtk_label_set_xalign(GTK_LABEL(g_isearch_status), 0.0f);
        GtkWidget *close = gtk_button_new_with_label("✕");
        gtk_button_set_has_frame(GTK_BUTTON(close), FALSE);
        gtk_widget_set_tooltip_text(close, i18n_translate("Close (Esc)"));
        g_signal_connect(close, "clicked",
                         G_CALLBACK(on_isearch_close_clicked), NULL);
        npp_box_pack(GTK_BOX(bar), lbl, FALSE, 0);
        npp_box_pack(GTK_BOX(bar), g_isearch_entry, TRUE, 0);
        npp_box_pack(GTK_BOX(bar), prev, FALSE, 0);
        npp_box_pack(GTK_BOX(bar), next, FALSE, 0);
        npp_box_pack(GTK_BOX(bar), g_isearch_case, FALSE, 0);
        npp_box_pack(GTK_BOX(bar), g_isearch_status, FALSE, 0);
        npp_box_pack(GTK_BOX(bar), close, FALSE, 0);
        npp_box_pack(GTK_BOX(outer), bar, FALSE, 0);
        {
            GtkEventController *bc = gtk_event_controller_key_new();
            gtk_event_controller_set_propagation_phase(bc,
                GTK_PHASE_CAPTURE);
            g_signal_connect(bc, "key-pressed",
                             G_CALLBACK(on_isearch_bar_escape), NULL);
            gtk_widget_add_controller(outer, bc);
        }
        gtk_container_add(GTK_CONTAINER(g_isearch_revealer), outer);
    }
    gtk_revealer_set_reveal_child(GTK_REVEALER(g_isearch_revealer), FALSE);

    /* Menu bar — GTK4's GtkApplicationWindow does not reliably auto-show the
     * application menubar under a plain mutter session, so build an explicit
     * GtkPopoverMenuBar from the same GMenuModel and pack it at the top. */
    gtk_application_window_set_show_menubar(g_window, FALSE);
    {
        GMenuModel *mbmodel = gtk_application_get_menubar(app);
        if (mbmodel) {
            GtkWidget *menubar = gtk_popover_menu_bar_new_from_model(mbmodel);
            g_menubar_widget = menubar;   /* #7 — for live retranslation */
            g_menubar_hide_ref = menubar; /* GAP-154 — chrome hiding */
            npp_box_pack(GTK_BOX(vbox), menubar, FALSE, 0);
            g_menubar_scrollfix_bar = menubar;   /* GH #10 */
            menubar_fix_submenu_scroll();
        }
        /* Tighten the menu-bar dropdowns 20%. GTK4's default is
         * `popover.menu modelbutton { min-height: 30px; padding: 0 12px }`
         * — the row height is set purely by min-height (vertical padding
         * is 0), so 30 -> 24px is a 20% trim. Scoped to popover.menu, so
         * context-menu popovers are untouched. */
        GtkCssProvider *menu_css = gtk_css_provider_new();
        gtk_css_provider_load_from_data(menu_css,
            "popover.menu modelbutton {"
            "  min-height: 24px;"
            "}\n", -1);
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(),
            GTK_STYLE_PROVIDER(menu_css),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(menu_css);
    }

    if (toolbar)   npp_box_pack(GTK_BOX(vbox), toolbar, FALSE, 0);
    npp_box_pack(GTK_BOX(vbox), hpaned0, TRUE, 0);   /* GAP-123 */
    npp_box_pack(GTK_BOX(vbox), g_isearch_revealer, FALSE, 0);
    if (statusbar) npp_box_pack(GTK_BOX(vbox), statusbar, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(g_window), vbox);

    gtk_widget_show_all(GTK_WIDGET(g_window));

    /* gtk_window_set_default_size is only a hint — once realized, GTK
     * grows the window to its minimum-natural size, which on multi-panel
     * layouts can blow past the saved height. After show, force the
     * actual saved dimensions with gtk_window_resize. */
    {
        int sw = 0, sh = 0, sx = 0, sy = 0;
        gboolean smax = FALSE;
        if (session_get_saved_geometry(&sw, &sh, &sx, &sy, &smax)
            && sw > 200 && sh > 200 && !smax) {
            gtk_window_resize(GTK_WINDOW(g_window), sw, sh);
        }
    }

    /* All side panels start hidden — toggled via View → Panels. We hide
     * the INNER widget only; the panel_frame wrappers stay visible but
     * their contents hide. The host visibility-counter logic depends on
     * the frame show/hide signals which fire when each panel's
     * set_visible toggles the frame (see e.g. workspace_set_visible). */
    if (workspace)   gtk_widget_hide(workspace);
    if (doclist)     gtk_widget_hide(doclist);
    if (funclist)    gtk_widget_hide(funclist);
    if (docmap)      gtk_widget_hide(docmap);
    if (sresults)    gtk_widget_hide(sresults);
    if (gitpanel)    gtk_widget_hide(gitpanel);
    if (mdpanel)     gtk_widget_hide(mdpanel);
    if (projectw)    gtk_widget_hide(projectw);
    if (charpanelw)  gtk_widget_hide(charpanelw);
    if (cliphistoryw)gtk_widget_hide(cliphistoryw);

    /* P3 — initial status bar visibility from pref. */
    if (statusbar && !g_prefs.show_status_bar)
        gtk_widget_hide(statusbar);
    /* GAP-170 — initial toolbar visibility from Preferences ▸ Toolbar ▸
     * Hide (macOS applies kPrefShowToolbar in buildToolbar). */
    if (g_toolbar_widget && !g_prefs.show_toolbar)
        gtk_widget_hide(g_toolbar_widget);

    /* P10 — apply persisted workspace roots. Reveal the panel if any
     * roots were loaded so the user can see their workspace immediately. */
    {
        /* COPY the list first: workspace_add_folder now re-syncs the
         * persisted roots on every change, which frees and replaces the
         * array prefs_workspace_roots() returned — iterating it live
         * dropped every root after the first (and read freed memory). */
        int n = 0;
        const char *const *roots = prefs_workspace_roots(&n);
        gchar **copy = g_new0(gchar *, n + 1);
        for (int i = 0; i < n; i++) copy[i] = g_strdup(roots[i]);
        for (int i = 0; i < n; i++)
            workspace_add_folder(copy[i]);
        g_strfreev(copy);
        /* With panel-state restore active (GAP-82) the remembered
         * layout owns visibility — auto-showing here would resurrect a
         * panel the user deliberately closed and pollute the saved
         * state at the restore-end normalize. */
        if (n > 0 && workspace && !g_prefs.panel_keep_state)
            gtk_widget_show(workspace);
    }

    /* G21 — register panels with the floating-panel manager (must happen
     * AFTER they're packed into their GtkPaned slots so the capture sees
     * the original parent + position). G34 wraps every panel in a
     * PanelFrame; registering the WRAPPER ensures pop-out moves the
     * entire frame (chrome + content) into the floating window and
     * dock-back returns it to the same slot. */
    if (workspace_frame) floating_register("workspace",     workspace_frame);
    if (doclist_frame)   floating_register("doclist",       doclist_frame);
    if (funclist_frame)  floating_register("funclist",      funclist_frame);
    if (docmap_frame)    floating_register("docmap",        docmap_frame);
    /* searchresults: not registered — no detach button (see above). */
    if (gitpanel_frame)  floating_register("gitpanel",      gitpanel_frame);
    if (mdpanel_frame)   floating_register("mdpreview",     mdpanel_frame);
    /* These three were never registered — their pop-out buttons silently
     * no-opped (floating_toggle on an unknown name). Fixed with GAP-83. */
    if (project_frame)     floating_register("project",     project_frame);
    if (charpanel_frame)   floating_register("charpanel",   charpanel_frame);
    if (cliphistory_frame) floating_register("cliphistory", cliphistory_frame);

    /* GAP-82/83 — panel persistence registry. Restorable = macOS
     * _restorableSidePanels whitelist (+ mdpreview, a Linux-ahead panel:
     * same principle, nothing spawned on restore). gitpanel is width-only
     * — restoring it would spawn git at launch (macOS rule). Search
     * Results is a bottom panel and stays out entirely. */
    panelstate_register("doclist",     doclist_frame,     TRUE);
    panelstate_register("workspace",   workspace_frame,   TRUE);
    panelstate_register("funclist",    funclist_frame,    TRUE);
    panelstate_register("docmap",      docmap_frame,      TRUE);
    panelstate_register("project",     project_frame,     TRUE);
    panelstate_register("charpanel",   charpanel_frame,   TRUE);
    panelstate_register("cliphistory", cliphistory_frame, TRUE);
    panelstate_register("mdpreview",   mdpanel_frame,     TRUE);
    panelstate_register("gitpanel",    gitpanel_frame,    FALSE);
    floating_set_layout_hook(panelstate_layout_changed);
    floating_set_dock_hook(side_host_dock_changed);   /* GAP-98 */
    /* GAP-123 — enable the move-dock button on every side-host frame and
     * replay each panel's persisted side BEFORE the open-state restore,
     * so a left-docked panel opens straight into the left host. Frames
     * are hidden box children at this point — the move is a plain
     * reparent. */
    panel_frame_set_move_hook(panel_move_dock_side);
    for (size_t i = 0; i < G_N_ELEMENTS(side_frames); i++)
        if (side_frames[i]) panel_apply_dock_side(side_frames[i]);
    /* Replay the saved open/popped panel layout (gated on the
     * "Remember panel visibility" pref inside). Panels are built,
     * hidden and registered by now; this also un-suspends state
     * tracking. */
    panelstate_restore();

    /* G20 — install tab-colour CSS for the lifetime of the window. */
    install_tab_color_css();

    /* GAP-70 Phase 0 — Tahoe-inspired Modern appearance (no-op unless the
     * restart-gated pref is on; Classic stays untouched). */
    theme_modern_init(GTK_WIDGET(g_window));

    /* Auto-backup timer now that the first editor is live. */
    backup_init();
    /* npplnx-8pu.14 (plan §7) — vendored-Scintilla patch self-check.
     * scintilla-patches/ is gitignored, so a packaging host or container
     * that skipped the series silently ships a lib without patch 0022
     * (indicator ceiling 63): the span allocator would then hand out
     * 44-63 as dead slots. Style indicator 63 and read it back BEFORE
     * plugins load; an unpatched lib refuses out-of-range ids. */
    {
        NppDoc *sc_doc = editor_current_doc();
        if (sc_doc) {
            sptr_t sc_prev = scintilla_send_message(SCINTILLA(sc_doc->sci), SCI_INDICGETSTYLE, 63, 0);
            scintilla_send_message(SCINTILLA(sc_doc->sci), SCI_INDICSETSTYLE, 63, INDIC_HIDDEN);
            if (scintilla_send_message(SCINTILLA(sc_doc->sci), SCI_INDICGETSTYLE, 63, 0) != INDIC_HIDDEN)
                g_warning("scintilla self-check FAILED: indicator 63 is not "
                          "writable — libscintilla.so predates patch 0022 "
                          "(did this build host apply scintilla-patches/?); "
                          "plugin indicators 44-63 will not work");
            else
                scintilla_send_message(SCINTILLA(sc_doc->sci), SCI_INDICSETSTYLE, 63, (int)sc_prev);
        }
    }

    /* Plugin system — scan + load plugins from
     *   ~/.config/nextpad-plus-plus/plugins/<Name>/<Name>.so
     *   /usr/lib/nextpad-plus-plus/plugins/<Name>/<Name>.so
     *   /usr/local/lib/nextpad-plus-plus/plugins/<Name>/<Name>.so */
    if (!g_cli_noplugin) {
        plugin_init(GTK_WIDGET(g_window));
        plugin_load_all();
    }
    /* GAP-20 — the Plugins menu lists each loaded plugin's FuncItems;
     * they only exist after plugin_load_all, so rebuild the menubar. */
    if (plugin_count() > 0)
        main_rebuild_menubar();
    /* G33 — fire NPPN_READY once plugins are loaded; GAP-88a — macOS
     * fires NPPN_TBMODIFICATION immediately after (toolbar-icon
     * registration window). */
    plugin_notify_ready();
    plugin_notify_tbmodification();
    /* GAP-81 — phase 2 of panel restore: PLUGIN panels, 500 ms after
     * READY (macOS AppDelegate timing) so plugins that self-restore in
     * READY win and the host ladder no-ops on them. */
#if GLIB_CHECK_VERSION(2, 74, 0)
    g_timeout_add_once(500, (GSourceOnceFunc)panelstate_restore_plugins,
                       NULL);
#else
    /* glib < 2.74 (Ubuntu 22.04 legacy tier — docs/08): neither
     * g_timeout_add_once nor GSourceOnceFunc exists. A plain
     * g_timeout_add with a self-removing wrapper is the same one-shot.
     * (The cast above is also UB-adjacent on the modern path; the
     * wrapper keeps the legacy path strictly typed.) */
    g_timeout_add(500, npp_restore_plugins_once, NULL);
#endif

    /* G3.7: accept file drops from Nautilus / other apps. */
    {
        GtkDropTarget *dt = gtk_drop_target_new(GDK_TYPE_FILE_LIST,
                                                GDK_ACTION_COPY);
        g_signal_connect(dt, "drop", G_CALLBACK(on_files_dropped), NULL);
        /* GAP-164 (GH #1) — CAPTURE phase: GtkDropTarget claims
         * GDK_DROP_START on the first target reached, and in the bubble
         * phase that is the innermost widget — the vendored ScintillaGTK's
         * string target, which then pasted the file's PATH. Running the
         * window target in the capture pass makes file drops ours
         * everywhere; text drags still fall through to Scintilla (the
         * GType filter here is GdkFileList only). Belt-and-braces with
         * the per-view "accept" veto in editor.c setup_sci. */
        gtk_event_controller_set_propagation_phase(
            GTK_EVENT_CONTROLLER(dt), GTK_PHASE_CAPTURE);
        gtk_widget_add_controller(GTK_WIDGET(g_window),
                                  GTK_EVENT_CONTROLLER(dt));
    }

    /* Update title once the initial doc exists. */
    main_refresh_title();

    /* Appearance — call AFTER editor_init so theme_apply can seed
     * STYLE_DEFAULT on the freshly-built editor(s) and re-run the styling
     * pipeline. The earlier P3 block in main() only flipped GtkSettings
     * before any window existed; theme_apply does the same flip plus the
     * Scintilla-side work, all behind one seam shared with prefs/menu. */
    theme_apply(theme_mode_from_prefs());
}

/* ------------------------------------------------------------------ */
/* GtkApplication signal handlers                                      */
/* ------------------------------------------------------------------ */

static void router_open(GFile **files, int n_files, const char *token);
/* The main window became (in)active: files opened from outside go to the
 * instance whose window was active last (instance_router.h). */
static void on_main_window_active(GObject *win, GParamSpec *ps, gpointer ud)
{
    (void)ps; (void)ud;
    if (gtk_window_is_active(GTK_WINDOW(win))) instrouter_note_active();
}

static void on_startup(GtkApplication *app, gpointer ud)
{
    (void)ud;
    /* Only the owner of the application id gets plain launches through
     * GApplication; every other instance is reached through the router. */
    instrouter_start(!g_cli_multi_inst &&
                     g_strcmp0(g_application_get_application_id(G_APPLICATION(app)), kAppId) == 0,
                     router_open);

    /* Resolve effective dark/light appearance and apply it to GtkSettings
     * BEFORE any widget is constructed. This runs in the startup phase,
     * which is GtkApplication's first signal after gtk_init has run —
     * earlier (in main(), before g_application_run) the GtkSettings
     * singleton doesn't yet exist, so the value never reached the theme
     * subsystem and toolbar.c:is_dark_mode() read FALSE on every launch,
     * causing icons to load from light/ even in Dark mode. The theme.c
     * helper also swaps a "-dark"-suffixed desktop gtk-theme-name for its
     * light sibling when the user forces Light — the prefer-dark flag
     * alone cannot lighten Yaru-dark (its BASE css is dark), which left
     * menu/status-bar text white on light chrome. */
    theme_apply_gtk_settings(theme_resolve_is_dark(theme_mode_from_prefs()));

    /* Actions + accelerators. Recordable menu commands go through the
     * macro-recording wrapper (GAP-20). */
    g_action_map_add_action_entries(G_ACTION_MAP(app),
                                    wrap_recordable_entries(),
                                    G_N_ELEMENTS(kAppActions), NULL);
    menu_state_hook_actions(G_ACTION_MAP(app));   /* GAP-150 */
    macro_set_changed_hook(rebuild_macro_menu);
    macro_push_accels();
    shortcutmap_apply_plugin_accels();   /* stored <PluginCommands> keys */

    /* Grey out the macOS-parity items that have no Linux backend yet. */
    for (size_t i = 0; i < G_N_ELEMENTS(kStubActions); i++) {
        GAction *act = g_action_map_lookup_action(G_ACTION_MAP(app),
                                                  kStubActions[i]);
        if (act) g_simple_action_set_enabled(G_SIMPLE_ACTION(act), FALSE);
    }

    /* Stateful set-encoding action. */
    g_enc_action = g_simple_action_new_stateful(
        "set-encoding", G_VARIANT_TYPE_STRING,
        g_variant_new_string("UTF-8"));
    g_signal_connect(g_enc_action, "change-state",
                     G_CALLBACK(action_set_encoding_change), NULL);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(g_enc_action));

    /* Stateful set-language action — drives the Language menu radio (#4). */
    g_lang_action = g_simple_action_new_stateful(
        "set-language", G_VARIANT_TYPE_STRING, g_variant_new_string(""));
    g_signal_connect(g_lang_action, "change-state",
                     G_CALLBACK(action_set_language_change), NULL);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(g_lang_action));

    set_accel(app, "app.new",        "<Primary>n");
    set_accel(app, "app.open",       "<Primary>o");
    set_accel(app, "app.save",       "<Primary>s");
    /* GAP-151c — Windows N++ layout: Save As = Ctrl+Alt+S,
     * Save All = Ctrl+Shift+S (was reversed here). */
    set_accel(app, "app.save-as",    "<Primary><Alt>s");
    set_accel(app, "app.save-all",   "<Primary><Shift>s");
    set_accel(app, "app.close",      "<Primary>w");
    set_accel(app, "app.close-all",  "<Primary><Shift>w");
    /* GAP-151 — Ctrl+Q belongs to Toggle Single Line Comment (Windows
     * N++); it was double-bound to quit AND the comment toggle. Exit
     * lives in the File menu; Alt+F4 closes via the WM. */
    set_accel(app, "app.undo",       "<Primary>z");
    set_accel(app, "app.redo",       "<Primary>y");
    set_accel(app, "app.cut",        "<Primary>x");
    set_accel(app, "app.copy",       "<Primary>c");
    set_accel(app, "app.paste",      "<Primary>v");
    set_accel(app, "app.select-all", "<Primary>a");
    set_accel(app, "app.goto-line",  "<Primary>g");
    set_accel(app, "app.reload",     "<Primary><Shift>r");
    set_accel(app, "app.find",         "<Primary>f");
    set_accel(app, "app.replace",      "<Primary>h");
    set_accel(app, "app.find-next",    "F3");
    set_accel(app, "app.find-prev",    "<Shift>F3");
    set_accel(app, "app.find-in-files","<Primary><Shift>f");
    set_accel(app, "app.preferences",  "<Primary>comma");
    set_accel(app, "app.run",          "F5");
    set_accel(app, "app.macro-start",  "<Primary>F8");
    set_accel(app, "app.macro-stop",   "<Primary>F9");
    set_accel(app, "app.macro-play",   "<Primary>F10");
    /* G11 accelerators.
     * GAP-115 — Zoom (Ctrl +/-/0) IS a global accelerator now, displayed
     * on the View ▸ Zoom items and live from any focus (panels included,
     * matching macOS ⌘+/⌘−/⌘0). The old focus problem is solved the way
     * macOS solves it: the ACTIONS route to the focused zoomable panel
     * first (zoom_focused_panel above), editor otherwise. "equal" leads
     * each list because Ctrl+= is the real unshifted keystroke on most
     * layouts ("plus" alone never matches); keypad variants keep
     * Scintilla's traditional bindings working from any focus. The
     * per-panel key controller in panel_frame.c stays as a fallback —
     * when the accelerator consumes the key it never runs. */
    {
        const char *zi[] = { "<Primary>equal", "<Primary>plus",
                             "<Primary>KP_Add", NULL };
        const char *zo[] = { "<Primary>minus", "<Primary>KP_Subtract", NULL };
        const char *zr[] = { "<Primary>0", "<Primary>KP_0", NULL };
        gtk_application_set_accels_for_action(app, "app.zoom-in",    zi);
        gtk_application_set_accels_for_action(app, "app.zoom-out",   zo);
        gtk_application_set_accels_for_action(app, "app.zoom-reset", zr);
    }
    set_accel(app, "app.word-wrap",    "<Primary><Alt>w");
    set_accel(app, "app.fullscreen",   "F11");
    set_accel2(app, "app.tab-next", "<Primary>Page_Down", "<Primary>Tab");
    set_accel2(app, "app.tab-prev", "<Primary>Page_Up",
               "<Primary><Shift>Tab");
    set_accel(app, "app.print",        "<Primary>p");
    set_accel(app, "app.help-about",   "F1");
    /* G16 brace matching shortcuts (matches macOS Cmd+M / Cmd+Shift+M) */
    set_accel(app, "app.goto-matching-brace", "<Primary>m");
    set_accel(app, "app.select-in-brackets",  "<Primary><Shift>m");
    /* G12 keyboard accelerators */
    set_accel(app, "app.line-duplicate",       "<Primary>d");
    /* Windows N++ SCI_LINEDELETE = Ctrl+Shift+L; Ctrl+Shift+K goes to
     * Single Line Uncomment below. */
    set_accel(app, "app.line-delete",          "<Primary><Shift>l");
    set_accel(app, "app.line-move-up",         "<Primary><Shift>Up");
    set_accel(app, "app.line-move-down",       "<Primary><Shift>Down");
    set_accel(app, "app.indent",               "<Primary>bracketright");
    set_accel(app, "app.unindent",             "<Primary>bracketleft");
    set_accel(app, "app.toggle-line-comment",  "<Primary>q");
    /* GAP-151b — Windows N++ comment family + selection/hint/tab-move
     * accels that had menu items but no keys. */
    set_accel(app, "app.comment-line-add",     "<Primary>k");
    set_accel(app, "app.comment-line-remove",  "<Primary><Shift>k");
    set_accel(app, "app.block-comment-add",    "<Primary><Shift>q");
    set_accel(app, "app.begin-end-select",     "<Primary><Shift>b");
    set_accel(app, "app.begin-end-select-column", "<Alt><Shift>b");
    set_accel(app, "app.ac-hint-prev",         "<Alt>Up");
    set_accel(app, "app.ac-hint-next",         "<Alt>Down");
    set_accel(app, "app.tab-move-forward",     "<Primary><Shift>Page_Down");
    set_accel(app, "app.tab-move-backward",    "<Primary><Shift>Page_Up");
    set_accel(app, "app.column-mode",          "<Primary><Alt>c");
    /* G13 + G15 + G22 keys */
    /* Q4 — bookmark accels match macOS Notepad++:
     *   Cmd+F2 → Toggle      (Linux Ctrl+F2 = <Primary>F2)
     *   F2     → Next
     *   Shift+F2 → Previous */
    set_accel(app, "app.bookmark-toggle",      "<Primary>F2");
    set_accel(app, "app.bookmark-next",        "F2");
    set_accel(app, "app.bookmark-prev",        "<Shift>F2");
    set_accel(app, "app.command-palette",      "<Primary><Shift>p");
    set_accel(app, "app.incremental-search",   "<Primary>i");
    set_accel(app, "app.reopen-closed",        "<Primary><Shift>t");
    set_accel(app, "app.multisel-add-next",    "<Primary><Alt>n");
    set_accel(app, "app.hide-lines",           "<Primary><Shift>h");
    set_accel(app, "app.ac-function",          "<Primary>space");
    set_accel(app, "app.ac-word",              "<Primary>Return");
    set_accel(app, "app.ac-function-hint",     "<Primary><Shift>space");

    /* Q-align: keyboard parity with macOS — tab nav 1-9, search result nav,
     * Post-It, parameter hints. Tab parametric: use the {action}::{detail}
     * form (a literal int target ‘1’ through ‘9’). */
    {
        GtkApplication *_app = app;
        const char *tab_accels[9][2] = {
            { "app.tab-goto(1)", "<Primary>1" }, { "app.tab-goto(2)", "<Primary>2" },
            { "app.tab-goto(3)", "<Primary>3" }, { "app.tab-goto(4)", "<Primary>4" },
            { "app.tab-goto(5)", "<Primary>5" }, { "app.tab-goto(6)", "<Primary>6" },
            { "app.tab-goto(7)", "<Primary>7" }, { "app.tab-goto(8)", "<Primary>8" },
            { "app.tab-goto(9)", "<Primary>9" },
        };
        for (int i = 0; i < 9; i++) {
            const char *accels[] = { tab_accels[i][1], NULL };
            gtk_application_set_accels_for_action(_app,
                                                  tab_accels[i][0], accels);
        }
    }
    /* F4 / Shift+F4 — Next/Previous Search Result (GAP-55, macOS parity:
     * MenuBuilder binds NSF4FunctionKey to nextSearchResult:). The
     * styled-token jump keeps its menu entries, accel-free. */
    set_accel(app, "app.search-result-next",   "F4");
    set_accel(app, "app.search-result-prev",   "<Shift>F4");
    /* F12 — Post-It Mode toggle. */
    set_accel(app, "app.post-it",              "F12");
    /* Shift+F11 — Distraction Free toggle (no macOS accel to copy: the
     * macOS system menubar hover-reveals in fullscreen, so the menu
     * stays reachable there; our in-window menubar is hidden in this
     * mode, so an accel is the escape hatch). */
    set_accel(app, "app.distraction-free",     "<Shift>F11");
    /* Q-align Run menu canned helpers (macOS Alt+F1/F3/F6). */
    set_accel(app, "app.get-php-help",         "<Alt>F1");
    set_accel(app, "app.wikipedia-search",     "<Alt>F3");
    set_accel(app, "app.open-in-new-instance", "<Alt>F6");
    set_accel(app, "app.new-window",           "<Primary><Shift>n");
    /* GAP-167 — user overrides from shortcuts.xml <InternalCommands> win
     * over the defaults above (they were pushed live by the mapper but
     * never replayed at launch). */
    shortcutmap_apply_main_accels();

    /* Menu bar — keep the English model (g_menu_english) for the context-
     * menu index and for live retranslation; the app menubar itself uses a
     * translated copy in the current UI language (#7). */
    g_menu_english = build_menu_model();
    if (g_getenv("NPP_MENU_DUMP")) menu_dump(g_menu_english, 0);
    GMenuModel *translated = i18n_translate_menu(g_menu_english);
    if (g_getenv("NPP_MENU_DUMP")) {
        fputs("== translated ==\n", stderr);
        menu_dump(translated, 0);
    }
    gtk_application_set_menubar(app, translated);

    /* P5 — build the (entry+item → action-name) lookup table for the
     * XML-driven context menus, from the ENGLISH model so the lookups
     * (tabContextMenu.xml uses English item names) keep resolving. */
    extern void ctxmenu_index_from_model(GMenuModel *);
    ctxmenu_index_from_model(g_menu_english);

    g_object_unref(translated);
}

/* Put keyboard focus in the editor at startup / on raise so the user can
 * type immediately without clicking into the view first. Deferred to an
 * idle so it runs after window present and the first layout pass. */
static gboolean focus_editor_idle(gpointer d)
{
    (void)d;
    GtkWidget *sci = current_sci();
    if (sci) gtk_widget_grab_focus(sci);
    return G_SOURCE_REMOVE;
}

/* GAP-109 — defined below, next to the folder/print CLI helpers. */
static void cli_apply_window_flags(void);
static gboolean cli_post_open_idle(gpointer d);

/* ── GH linux#19 (macOS dfabea0, #382) — unclean-exit detection ──────────
 * running.marker exists from launch until the clean-quit path removes it.
 * Finding one at launch means the previous run crashed, was killed, or
 * the machine restarted without the session manager reaching us — unless
 * the pid it names is still a live instance of this binary (a second
 * -multiInst process sharing the settings dir).
 *
 * Keys: launched (this run's start), pid, and recover_since while a
 * recovery is pending. recover_since carries the EARLIEST unclean start
 * forward until the recovery step has run, so a run that crashes during
 * launch does not hide the earlier run's backups behind its own start. */

static gboolean s_owns_run_marker;
static time_t   s_launch_time;
static time_t   s_unclean_since;     /* 0 = previous exit was clean */
static gboolean s_recovery_ran;

static gchar *run_marker_path(void)
{
    return npp_local_file("running.marker", NULL);
}

static void run_marker_write(time_t recover_since)
{
    gchar *path = run_marker_path();
    gchar *body = g_strdup_printf("launched=%ld\npid=%d\nrecover_since=%ld\n",
                                  (long)s_launch_time, (int)getpid(),
                                  (long)recover_since);
    g_file_set_contents(path, body, -1, NULL);
    g_free(body);
    g_free(path);
}

/* TRUE when `pid` is a live process running THIS executable (and is not
 * the caller): a second -multiInst instance owns the marker. */
static gboolean pid_is_other_live_instance(long pid)
{
    if (pid <= 0 || pid == (long)getpid()) return FALSE;
    if (kill((pid_t)pid, 0) != 0) return FALSE;
    gchar *self  = g_file_read_link("/proc/self/exe", NULL);
    gchar *olink = g_strdup_printf("/proc/%ld/exe", pid);
    gchar *other = g_file_read_link(olink, NULL);
    gboolean same = self && other && strcmp(self, other) == 0;
    g_free(self); g_free(olink); g_free(other);
    return same;
}

/* Record this launch; remember the start of the earliest unclean run
 * whose backups have not been recovered (0 after a clean exit, on first
 * launch, or when another live instance owns the marker). */
static void run_marker_launch(void)
{
    gchar *path = run_marker_path();
    s_launch_time = time(NULL);
    s_unclean_since = 0;

    gchar *body = NULL;
    if (g_file_get_contents(path, &body, NULL, NULL)) {
        long launched = 0, pid = 0, since = 0;
        gchar **lines = g_strsplit(body, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            if      (sscanf(lines[i], "launched=%ld", &launched) == 1) {}
            else if (sscanf(lines[i], "pid=%ld", &pid) == 1)           {}
            else if (sscanf(lines[i], "recover_since=%ld", &since) == 1) {}
        }
        g_strfreev(lines);
        g_free(body);
        if (pid_is_other_live_instance(pid)) {
            g_message("crash-recovery: another instance (pid %ld) owns the "
                      "marker; skipping", pid);
            g_free(path);
            return;                       /* not ours — leave it alone */
        }
        s_unclean_since = since    > 0 ? (time_t)since
                        : launched > 0 ? (time_t)launched
                        : (time_t)1;      /* unparsable marker: recover all */
    }
    g_free(path);
    s_owns_run_marker = TRUE;
    run_marker_write(s_unclean_since);
}

/* Runs once, after whatever the launch opened (session, CLI files, or
 * nothing): adopt the crashed run's orphaned backups as "(recovered)"
 * tabs, then clear the pending-recovery note from the marker. */
static void run_crash_recovery_once(void)
{
    if (s_recovery_ran) return;
    s_recovery_ran = TRUE;
    if (s_unclean_since > 0) {
        int n = session_recover_orphans(s_unclean_since);
        if (n > 0)
            g_message("crash-recovery: reopened %d unsaved tab(s) from the "
                      "previous run", n);
    }
    if (s_owns_run_marker)
        run_marker_write(0);              /* recovery done */
}

/* Clean exit: a marker left behind is what flags a crash next launch. */
static void run_marker_remove(GApplication *app, gpointer ud)
{
    (void)app; (void)ud;
    if (!s_owns_run_marker) return;
    gchar *path = run_marker_path();
    g_remove(path);
    g_free(path);
}

/* Logout / system restart / kill: the session manager SIGTERMs us and,
 * without this, NOTHING ran — session.xml kept the previous quit's
 * state, every unsaved note since became an orphan, and the next real
 * quit quarantined the only copies (GH #19, the reporter's primary
 * trigger). Route the signal through the normal quit path. */
static gboolean on_unix_quit_signal(gpointer sig)
{
    g_message("received %s — saving session and quitting cleanly",
              (const char *)sig);
    action_quit(NULL, NULL, NULL);
    return G_SOURCE_REMOVE;
}

static void on_activate(GtkApplication *app, gpointer ud)
{
    if (g_getenv("NPP_CLI_DEBUG")) g_message("cli: on_activate");
    (void)ud;
    if (!g_window) {
        build_main_window(app);
        /* Once the editor + split-view widgets exist, propagate their
         * pointers into NppData so the next plugin SCI_* call from
         * setInfo()-aware plugins lands on the right Scintilla. */
        plugin_refresh_handles();
        /* P3 — restore previous session only when the pref allows it.
         * session_restore() already silently skips missing files; the
         * keep_absent_session pref is honored inside session.c. */
        run_marker_launch();                         /* GH #19 */
        if (session_persistence_enabled())
            session_restore();
        cli_apply_window_flags();                    /* GAP-109 */
        run_crash_recovery_once();                   /* GH #19 */
    }
    gtk_window_present(GTK_WINDOW(g_window));
    main_menu_state_sync();   /* GAP-150 — initial checkmarks/enables */
    g_idle_add(focus_editor_idle, NULL);
    g_idle_add(cli_post_open_idle, NULL);            /* GAP-109 */
    g_timeout_add(2500, startup_update_check, NULL);
}

/* GAP-109 — window-scoped CLI flags. Previously applied only in
 * on_activate, so `-notabbar file.txt` silently did nothing: with file
 * arguments GApplication dispatches "open", not "activate". */
static void cli_apply_window_flags(void)
{
    if (g_cli_notabbar) {
        extern void editor_force_hide_tabbar(void);
        editor_force_hide_tabbar();
    }
}

/* GAP-109 — folder arguments (macOS _expandFolderArguments). A bare
 * folder opens the files directly inside it; -r recurses. Hidden
 * entries are skipped, matching macOS. Sorted for a stable tab order. */
static void cli_collect_folder(const char *dir, gboolean recurse,
                               GPtrArray *out)
{
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) return;
    GPtrArray *subdirs = g_ptr_array_new_with_free_func(g_free);
    const char *name;
    while ((name = g_dir_read_name(d))) {
        if (name[0] == '.') continue;               /* skip hidden */
        char *full = g_build_filename(dir, name, NULL);
        if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
            if (recurse) g_ptr_array_add(subdirs, full);
            else         g_free(full);
        } else {
            g_ptr_array_add(out, full);             /* out owns it */
        }
    }
    g_dir_close(d);
    for (guint i = 0; i < subdirs->len; i++)
        cli_collect_folder(g_ptr_array_index(subdirs, i), TRUE, out);
    g_ptr_array_free(subdirs, TRUE);
}

static int cmp_path(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const char * const *)a, *(const char * const *)b);
}

/* Opening a whole tree can mean hundreds of tabs — macOS asks first
 * past 20, and so do we. */
#define CLI_MANY_FILES 20

static void cli_open_folder(const char *dir)
{
    GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
    cli_collect_folder(dir, g_cli_recursive, files);
    g_ptr_array_sort(files, cmp_path);

    if (files->len > CLI_MANY_FILES) {
        GtkWidget *d = gtk_message_dialog_new(
            g_window ? GTK_WINDOW(g_window) : NULL, GTK_DIALOG_MODAL,
            GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL,
            "Open %u files from \"%s\"?", files->len, dir);
        int r = gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
        if (r != GTK_RESPONSE_OK) { g_ptr_array_free(files, TRUE); return; }
    }
    for (guint i = 0; i < files->len; i++)
        editor_open_path(g_ptr_array_index(files, i));
    g_ptr_array_free(files, TRUE);
}

/* GAP-109 — -loadingTime / -quickPrint, run once the window is up. */
static gboolean cli_post_open_idle(gpointer d)
{
    (void)d;
    if (g_cli_loading_time) {
        g_cli_loading_time = FALSE;
        double secs = (double)(g_get_monotonic_time() - g_cli_start_us) / 1e6;
        char msg[128];
        g_snprintf(msg, sizeof msg, "Loading time: %.3f seconds", secs);
        npp_info_dialog("Nextpad++", msg);
    }
    if (g_cli_quick_print) {
        g_cli_quick_print = FALSE;
        main_do_print();
        g_application_quit(G_APPLICATION(g_app));
    }
    return G_SOURCE_REMOVE;
}

static void on_open(GtkApplication *app, GFile **files, gint n_files,
                    const gchar *hint, gpointer ud)
{
    (void)hint; (void)ud;
    if (g_getenv("NPP_CLI_DEBUG"))
        g_message("cli: on_open n=%d", n_files);
    const gboolean first_launch = (g_window == NULL);
    if (!g_window) build_main_window(app);
    if (first_launch) {
        plugin_refresh_handles();
        /* GAP-176 (macOS AppDelegate: _pendingFilePaths are drained AFTER
         * restoreLastSession; Windows N++ does the same) — a launch WITH
         * file arguments restores the remembered session first and opens
         * the files into it. Only on_activate did this before, so
         * `nextpad++ file` silently dropped the session. Not when the
         * argument itself names a session (-openSession) and never for a
         * forwarded open into an already-running instance. */
        run_marker_launch();                         /* GH #19 */
        if (!g_cli_open_session && session_persistence_enabled())
            session_restore();
    }
    cli_apply_window_flags();                        /* GAP-109 */
    for (gint i = 0; i < n_files; i++) {
        const char *path = g_file_peek_path(files[i]);
        if (!path) continue;
        if (g_cli_open_session) {
            /* GAP-62 — the file argument names a session to load. */
            extern void session_restore_from(const char *path);
            session_restore_from(path);
            continue;
        }
        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            if (g_cli_folders_ws) {
                /* GAP-62 — folder args land in the Workspace panel. */
                workspace_add_folder(path);
                workspace_set_visible(TRUE);
            } else {
                cli_open_folder(path);              /* GAP-109 */
            }
            continue;
        }
        editor_open_path(path);   /* guard lives in editor_open_path */
    }
    /* G3.14: apply parsed CLI flags to whichever file is now active. */
    apply_cli_flags_to_current();
    run_crash_recovery_once();                       /* GH #19 */
    gtk_window_present(GTK_WINDOW(g_window));
    g_idle_add(focus_editor_idle, NULL);
    g_idle_add(cli_post_open_idle, NULL);            /* GAP-109 */
    g_timeout_add(2500, startup_update_check, NULL);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

/* Files handed over by another launch (instance_router.c): open them like
 * a GApplication "open", bringing the window to the front with the
 * launch's activation token. */
static void router_open(GFile **files, int n_files, const char *token)
{
    if (g_window && token && *token)
        gtk_window_set_startup_id(GTK_WINDOW(g_window), token);
    on_open(g_app, files, n_files, "", NULL);
}

/* On virtio-gpu VMs (UTM/QEMU), WebKitGTK 2.52 cannot create the WebGL2
 * context that WebKit-based panels need ("Failed to create a graphics
 * context for WebGL using GBM") — the Beads plugin's 3D dependency graph
 * dies with a stuck spinner — while llvmpipe works. WebKit pools web
 * processes and plugins load after WebKit may already be initialized (the
 * Markdown Panel plugin starts WebKit machinery at load), so a plugin-side
 * override can be too late: the env must be in place before ANY WebKit
 * init. Force software GL here, at process start, when EVERY render node
 * is virtio (a machine with a real GPU is never touched) and the user
 * hasn't chosen a GL stack. Opt-out: NPP_NO_GL_OVERRIDE=1. */
static void force_software_gl_on_virtio_only_hosts(void)
{
    if (g_getenv("LIBGL_ALWAYS_SOFTWARE") || g_getenv("NPP_NO_GL_OVERRIDE") ||
        g_getenv("NPPBEADS_NO_GL_OVERRIDE"))
        return;
    GDir *d = g_dir_open("/sys/class/drm", 0, NULL);
    if (!d) return;
    gboolean any = FALSE, all_virtio = TRUE;
    const char *name;
    while ((name = g_dir_read_name(d))) {
        if (!g_str_has_prefix(name, "renderD")) continue;
        any = TRUE;
        gchar *p = g_strdup_printf("/sys/class/drm/%s/device/uevent", name);
        gchar *txt = NULL;
        if (g_file_get_contents(p, &txt, NULL, NULL)) {
            if (!strstr(txt, "DRIVER=virtio")) all_virtio = FALSE;
            g_free(txt);
        } else {
            all_virtio = FALSE;
        }
        g_free(p);
    }
    g_dir_close(d);
    if (any && all_virtio) {
        g_setenv("LIBGL_ALWAYS_SOFTWARE", "true", FALSE);
        g_setenv("GALLIUM_DRIVER", "llvmpipe", FALSE);
        g_message("virtio-gpu-only host: forcing software GL so WebKit "
                  "panels get WebGL (NPP_NO_GL_OVERRIDE=1 to opt out)");
    }
}

int main(int argc, char **argv)
{
    /* Must precede EVERY GTK/WebKit touch — web processes inherit the
     * environment at spawn, and plugins can start WebKit at load time. */
    force_software_gl_on_virtio_only_hosts();

    /* GAP-62 — flags must parse FIRST: -settingsDir redirects every path
     * below, -nosession/-noPlugin gate the loaders, --help exits. */
    g_cli_start_us = g_get_monotonic_time();   /* GAP-109 -loadingTime */
    const int argc_given = argc;
    argc = parse_cli_flags(argc, argv);
    /* A plain launch with files goes to the instance used last, if that is
     * a -multiInst one (option flags only apply to a new instance, so a
     * launch carrying any keeps the usual route). */
    if (!g_cli_multi_inst && argc == argc_given && argc > 1 &&
        instrouter_forward(argc - 1, argv + 1))
        return 0;
    if (g_cli_nosession) session_set_disabled(TRUE);

    /* Load styles, lexers, prefs, localisation, recent files before any
     * window exists. */
    /* P1 — match macOS: create ~/.nextpad++/ and seed bundled model XMLs
     * on first run (idempotent). Must happen before any loader. */
    npp_ensure_user_dirs();

    stylestore_init(RESOURCES_DIR "/stylers.model.xml");
    /* P4 — load language definitions (ext→lang, keywords, comments) from
     * ~/.nextpad++/langs.xml (or bundled langs.model.xml). */
    extern void langsmgr_init(void);
    langsmgr_init();
    /* P6 — parse toolbarButtonsConf.xml so per-button hide is applied at
     * toolbar construction time. */
    extern void toolbarconf_init(void);
    toolbarconf_init();
    /* prefs_load() first so i18n_init() can honour the saved UI language
     * (Preferences > General > Language) before falling back to locale. */
    prefs_load();
    i18n_init();
    /* Materialise any newly-added defaults to disk so the schema in
     * config.xml stays in sync with the in-memory NppPrefs. */
    prefs_save();
    recent_load();

    /* Toolbar icon scale + theme preset. The dark/light appearance
     * resolution that used to live in this block moved into on_startup
     * (the toolbar was being built with light/ icons because gtk_init
     * hadn't yet created the GtkSettings singleton at this point). */
    {
        extern void toolbar_apply_icon_scale(int);
        toolbar_apply_icon_scale(g_prefs.toolbar_icon_scale);

        /* Theme preset: look up <theme>.xml in ~/.nextpad++/themes/ first,
         * then fall back to bundled themes. "Default" means leave as-is. */
        if (g_prefs.theme_preset[0] &&
            strcmp(g_prefs.theme_preset, "Default") != 0) {
            gchar *fname = g_strdup_printf("%s.xml", g_prefs.theme_preset);
            gchar *user_theme = npp_user_file("themes", fname);
            if (g_file_test(user_theme, G_FILE_TEST_EXISTS)) {
                stylestore_load_theme(user_theme);
            } else {
                gchar *bundle_theme = npp_bundle_file("themes", fname);
                if (g_file_test(bundle_theme, G_FILE_TEST_EXISTS))
                    stylestore_load_theme(bundle_theme);
                g_free(bundle_theme);
            }
            g_free(user_theme);
            g_free(fname);
        }
    }

    if (g_getenv("NPP_CLI_DEBUG"))
        g_message("cli: main argc=%d argv1=%s", argc,
                  argc > 1 ? argv[1] : "(none)");
    g_app = gtk_application_new(kAppId,
        G_APPLICATION_HANDLES_OPEN |
        (g_cli_multi_inst ? G_APPLICATION_NON_UNIQUE
                          : G_APPLICATION_FLAGS_NONE));
    g_signal_connect(g_app, "startup",  G_CALLBACK(on_startup),  NULL);
    g_signal_connect(g_app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(g_app, "open",     G_CALLBACK(on_open),     NULL);
    /* GH #19 — a clean exit removes running.marker; a crash leaves it. */
    g_signal_connect(g_app, "shutdown", G_CALLBACK(run_marker_remove), NULL);
    /* GH #19 — logout/system restart delivers SIGTERM (SIGHUP for a
     * closing terminal): run the normal quit path so the session and
     * snapshots are saved instead of dying like a crash. */
    g_unix_signal_add(SIGTERM, on_unix_quit_signal, (gpointer)"SIGTERM");
    g_unix_signal_add(SIGHUP,  on_unix_quit_signal, (gpointer)"SIGHUP");
    g_unix_signal_add(SIGINT,  on_unix_quit_signal, (gpointer)"SIGINT");
    int status = g_application_run(G_APPLICATION(g_app), argc, argv);
    instrouter_stop();
    g_object_unref(g_app);
    /* GAP-157d — dlclose every plugin so their destructors finally run
     * (macOS unloads right after NPPN_SHUTDOWN; here it must wait until
     * GTK teardown is over — plugin panel widgets carry signal closures
     * pointing into the .so, and unloading before the windows died
     * would leave GTK calling into unmapped code). */
    plugin_unload_all();
    return status;
}
