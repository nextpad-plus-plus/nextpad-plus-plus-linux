#include "plugin.h"
#include "floating.h"
#include "panelstate.h"
#include "paths.h"
#include "statusbar.h"
#include "gtk_compat.h"
#include "branding.h"
#include "editor.h"
#include "split.h"
#include "prefs.h"
#include "session.h"
#include "theme.h"
#include "findinfiles.h"
#include "doclist.h"
#include "udl.h"
#include <limits.h>
#include <dlfcn.h>
#include <dirent.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ------------------------------------------------------------------
 * Plugin symbol typedefs
 * ------------------------------------------------------------------ */
typedef const char *(*GetName_t)(void);
typedef FuncItem   *(*GetFuncsArray_t)(int *);
typedef void        (*BeNotified_t)(void *);
typedef long        (*MessageProc_t)(unsigned int, unsigned long, long);
typedef int         (*IsUnicode_t)(void);
typedef void        (*SetInfo_t)(NppData);

/* ------------------------------------------------------------------
 * Internal plugin record
 * ------------------------------------------------------------------ */
typedef struct {
    void          *dl_handle;
    char           name[128];
    char           dir[512];     /* GAP-157g — .so's directory (icons)  */
    FuncItem      *funcs;
    int            n_funcs;
    BeNotified_t   be_notified;
    MessageProc_t  message_proc;
    /* GAP-88c — NPPM_SETPLUGINSUBSCRIPTIONS opt-outs (default ON). */
    gboolean       wants_updateui;
    gboolean       wants_painted;
} LoadedPlugin;

#define MAX_PLUGINS   64
#define CMD_ID_BASE   10000
/* npplnx-8pu.7 — Windows/macOS allocator semantics with the LINUX bases
 * kept (macros persist plugin cmdIDs in shortcuts.xml — never renumber).
 * Static FuncItem ids stop below the dynamic base so the two ranges can
 * never collide (macOS NppScintillaIDs.h static_assert, same shape). */
#define CMD_ID_LIMIT        NPP_PLUGIN_CMDID_LIMIT
#define ALLOC_CMD_BASE      NPP_PLUGIN_DYNCMDID_FIRST
#define ALLOC_CMD_LIMIT     NPP_PLUGIN_DYNCMDID_LIMIT
#define ALLOC_MARKER_LIMIT  NPP_PLUGIN_MARKER_LIMIT /* pool 1..14       */

static LoadedPlugin  s_plugins[MAX_PLUGINS];
static int           s_n_plugins   = 0;
static GtkWidget    *s_window      = NULL;
static NppData       s_npp_data;
static int           s_next_cmd_id = CMD_ID_BASE;

/* forward declaration */
static long host_msg_cb(unsigned int msg, unsigned long wParam, long lParam);

/* GAP-51 — bufferIDs handed to plugins are NppDoc* handles. Before
 * dereferencing one that came BACK from a plugin, check it is still a
 * live document (macOS 56b5eff: bogus bufferID must not crash). */
static NppDoc *validate_buffer_id(void *candidate)
{
    if (!candidate) return NULL;
    NppDoc *found = NULL;
    GPtrArray *docs = editor_all_docs();
    for (guint i = 0; i < docs->len && !found; i++)
        if (g_ptr_array_index(docs, i) == candidate)
            found = candidate;
    g_ptr_array_free(docs, TRUE);
    return found;
}

/* ------------------------------------------------------------------
 * Load one plugin from a .so path; silently skip if invalid
 * ------------------------------------------------------------------ */
static void load_plugin(const char *sopath)
{
    if (s_n_plugins >= MAX_PLUGINS) return;

    void *h = dlopen(sopath, RTLD_LAZY | RTLD_LOCAL);
    if (!h) {
        /* Was a silent skip — which hid every real-world failure class
         * (missing DT_NEEDED lib, symbol mismatch, confinement denial)
         * behind "the plugin just doesn't appear". One line, no dialog:
         * a folder of non-plugin .so files must stay non-fatal. */
        g_message("plugin: dlopen failed for %s: %s", sopath, dlerror());
        return;
    }

    GetName_t       get_name     = (GetName_t)      dlsym(h, "getName");
    GetFuncsArray_t get_funcs    = (GetFuncsArray_t) dlsym(h, "getFuncsArray");
    BeNotified_t    be_notified  = (BeNotified_t)   dlsym(h, "beNotified");
    MessageProc_t   msg_proc     = (MessageProc_t)  dlsym(h, "messageProc");
    IsUnicode_t     is_unicode   = (IsUnicode_t)    dlsym(h, "isUnicode");

    if (!get_name || !get_funcs || !be_notified || !msg_proc || !is_unicode) {
        /* GAP-157f — the ABI strictness (all five exports, GAP-88) is
         * deliberate, but rejecting SILENTLY cost a debugging session
         * (CSVLint). Name the missing ones. */
        g_warning("plugin: rejected %s — missing export(s):%s%s%s%s%s",
                  sopath,
                  get_name    ? "" : " getName",
                  get_funcs   ? "" : " getFuncsArray",
                  be_notified ? "" : " beNotified",
                  msg_proc    ? "" : " messageProc",
                  is_unicode  ? "" : " isUnicode");
        dlclose(h);
        return;
    }

    /* Optional: pass NppData before querying func array */
    SetInfo_t set_info = (SetInfo_t) dlsym(h, "setInfo");
    if (set_info) set_info(s_npp_data);

    LoadedPlugin *p = &s_plugins[s_n_plugins];
    p->wants_updateui = TRUE;    /* GAP-88c — subscriptions default ON */
    p->wants_painted  = TRUE;
    p->dl_handle   = h;
    p->be_notified = be_notified;
    p->message_proc = msg_proc;

    const char *raw = get_name();
    snprintf(p->name, sizeof(p->name), "%s", raw ? raw : "Plugin");

    int n = 0;
    FuncItem *funcs = get_funcs(&n);
    p->funcs   = (n > 0 && funcs) ? funcs : NULL;
    p->n_funcs = (n > 0 && funcs) ? n     : 0;

    /* GAP-157c — separators (pFunc == NULL) get NO cmdID, like macOS
     * (NppPluginManager.mm:486-489). Saved shortcuts are unaffected:
     * shortcuts.xml stores the FuncItem INDEX (internalID), not the
     * runtime cmdID.
     * npplnx-8pu.7 — the static range is CAPPED below the dynamic base
     * (Windows/macOS behavior): once exhausted, remaining items keep
     * cmdID 0 and get no menu entry, but the plugin stays loaded —
     * setInfo already ran, it may own timers that would dangle. */
    int dropped = 0;
    for (int i = 0; i < p->n_funcs; i++) {
        if (!p->funcs[i].pFunc) { p->funcs[i].cmdID = 0; continue; }
        if (s_next_cmd_id < CMD_ID_LIMIT)
            p->funcs[i].cmdID = s_next_cmd_id++;
        else { p->funcs[i].cmdID = 0; dropped++; }
    }
    if (dropped > 0)
        g_warning("plugin: %s: static command ids %d-%d exhausted; "
                  "%d of its commands get no menu item (plugin stays loaded)",
                  p->name, CMD_ID_BASE, CMD_ID_LIMIT - 1, dropped);

    /* GAP-157g — remember where the .so lives: toolbar-icon fallbacks
     * (toolbar.png / toolbar_dark.png) resolve against this. */
    {
        gchar *d = g_path_get_dirname(sopath);
        g_strlcpy(p->dir, d, sizeof(p->dir));
        g_free(d);
    }

    s_n_plugins++;
    g_message("plugin: loaded '%s' (%d items) from %s", p->name, p->n_funcs, sopath);
}

/* ------------------------------------------------------------------
 * Scan a directory for plugins laid out as <dir>/<Name>/<Name>.so
 * ------------------------------------------------------------------ */
static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.') continue;
        char sopath[2048];
        snprintf(sopath, sizeof(sopath), "%s/%s/%s.so",
                 dir, ent->d_name, ent->d_name);
        /* macOS loadPlugins parity: a subfolder without the eponymous
         * binary is DATA, not a plugin (plugins/Config is the settings
         * dir the host itself creates) — skip silently. The loud
         * dlopen message below stays for .so files that exist but
         * fail to load. */
        if (!g_file_test(sopath, G_FILE_TEST_IS_REGULAR)) continue;
        load_plugin(sopath);
    }
    closedir(d);
}

/* ------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------ */

void plugin_init(GtkWidget *main_window)
{
    s_window                         = main_window;
    s_npp_data.nppHandle             = main_window;
    s_npp_data.scintillaMainHandle   = NULL;
    s_npp_data.scintillaSecondHandle = NULL;
    s_npp_data.hostMsg               = host_msg_cb;
}

/* Refresh the Sci handles in NppData after the editor and split-view
 * widgets exist. Called from main.c once build_main_window has returned.
 * macOS keeps a similar invariant — the handles are pointers the
 * plugin treats as opaque and passes back via host_msg_cb so the host
 * routes SCI_* messages to the correct view (see plugin_split_view_routing
 * in NppPluginManager.mm:1343-1368). */
void plugin_refresh_handles(void)
{
    NppDoc *cur = editor_current_doc();
    s_npp_data.scintillaMainHandle = cur ? cur->sci : NULL;
    /* GAP-160 — routing OFF hides the split view from plugins (macOS
     * falls back to the current editor for everything). */
    s_npp_data.scintillaSecondHandle =
        g_prefs.plugin_split_routing ? split_secondary_current_sci() : NULL;
}

void plugin_load_all(void)
{
    /* User plugins */
    gchar *user_dir = npp_local_file("plugins", NULL);
    g_mkdir_with_parents(user_dir, 0755);
    scan_dir(user_dir);
    g_free(user_dir);

    /* System-wide plugins (optional) */
    scan_dir("/usr/lib/nextpad-plus-plus/plugins");
    scan_dir("/usr/local/lib/nextpad-plus-plus/plugins");
}

/* GAP-88c — SCN forwarding parity (macOS forwardScintillaNotification:).
 * NPPN_* host notifications (codes 1000..1999) fan out unfiltered and
 * unguarded, like macOS notifyPluginsWithCode:. SCN_* editor
 * notifications (2000+) get the full macOS treatment:
 *  - nothing is forwarded after NPPN_SHUTDOWN has been delivered;
 *  - a reentrancy guard — a plugin mutating the document inside its
 *    handler makes Scintilla fire another SCN_MODIFIED synchronously,
 *    which would recurse forever;
 *  - SCN_MODIFIED is dropped unless modificationType intersects the
 *    Windows-canon mask (extendable via NPPM_ADDSCNMODIFIEDFLAGS);
 *  - per-plugin NPPM_SETPLUGINSUBSCRIPTIONS opt-outs for
 *    SCN_UPDATEUI / SCN_PAINTED;
 *  - plugins receive a COPY, so none of them can corrupt the host's
 *    live struct for the host's own consumers or the next plugin. */
static gboolean s_shutdown_delivered;
static gboolean s_forwarding_scn;
static int      s_extra_mod_flags;   /* NPPM_ADDSCNMODIFIEDFLAGS additions */

void plugin_notify_all(void *pNotify)
{
    SCNotification *n = (SCNotification *)pNotify;
    if (!n || s_n_plugins == 0) return;
    if (s_shutdown_delivered) return;          /* stops after SHUTDOWN */

    unsigned int code = n->nmhdr.code;
    gboolean is_scn = code >= 2000;

    if (is_scn) {
        if (s_forwarding_scn) return;          /* reentrancy guard */
        if (code == SCN_MODIFIED) {
            static const int kForwardedModFlags =
                SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT |
                SC_PERFORMED_UNDO | SC_PERFORMED_REDO |
                SC_MOD_CHANGEFOLD | SC_MOD_CHANGEINDICATOR;
            if (!(n->modificationType &
                  (kForwardedModFlags | s_extra_mod_flags)))
                return;
        }
        s_forwarding_scn = TRUE;
    }

    SCNotification copy = *n;                  /* plugins can't corrupt it */
    for (int i = 0; i < s_n_plugins; i++) {
        LoadedPlugin *p = &s_plugins[i];
        if (!p->be_notified) continue;
        if (is_scn) {
            if (code == SCN_UPDATEUI && !p->wants_updateui) continue;
            if (code == SCN_PAINTED  && !p->wants_painted)  continue;
        }
        p->be_notified(&copy);
    }

    if (is_scn) s_forwarding_scn = FALSE;
    else if (code == NPPN_SHUTDOWN) s_shutdown_delivered = TRUE;
}

void plugin_notify_tbmodification(void)
{
    /* GAP-88a — macOS NppPluginManager fireReady sends READY then
     * TBMODIFICATION back-to-back; plugins register toolbar icons here. */
    SCNotification n2;
    memset(&n2, 0, sizeof(n2));
    n2.nmhdr.code     = NPPN_TBMODIFICATION;
    n2.nmhdr.hwndFrom = (void *)s_npp_data.nppHandle;   /* GAP-157b */
    plugin_notify_all(&n2);
}

int plugin_count(void)
{
    return s_n_plugins;
}

/* ------------------------------------------------------------------
 * FuncItem enumeration + dispatch — feeds the dynamic Plugins menu and
 * macro replay of recorded plugin commands (GAP-20).
 * ------------------------------------------------------------------ */
const char *plugin_name_at(int i)
{
    if (i < 0 || i >= s_n_plugins) return NULL;
    return s_plugins[i].name;
}

int plugin_func_count(int i)
{
    if (i < 0 || i >= s_n_plugins) return 0;
    return s_plugins[i].n_funcs;
}

const char *plugin_func_name(int i, int j)
{
    if (i < 0 || i >= s_n_plugins) return NULL;
    if (j < 0 || j >= s_plugins[i].n_funcs) return NULL;
    return s_plugins[i].funcs[j].itemName;
}

int plugin_func_cmd_id(int i, int j)
{
    if (i < 0 || i >= s_n_plugins) return 0;
    if (j < 0 || j >= s_plugins[i].n_funcs) return 0;
    return s_plugins[i].funcs[j].cmdID;
}

int plugin_func_init2check(int i, int j)
{
    if (i < 0 || i >= s_n_plugins) return 0;
    if (j < 0 || j >= s_plugins[i].n_funcs) return 0;
    return s_plugins[i].funcs[j].init2Check;
}

gboolean plugin_run_command_by_id(int cmd_id)
{
    for (int i = 0; i < s_n_plugins; i++) {
        LoadedPlugin *p = &s_plugins[i];
        for (int j = 0; j < p->n_funcs; j++) {
            if (p->funcs[j].cmdID == cmd_id && p->funcs[j].pFunc) {
                p->funcs[j].pFunc();
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* GAP-89 — the FuncItem name that owns a cmdID (toolbar tooltip + the
 * Tahoe Plugins-capsule config key; macOS keys the split by command
 * name). NULL when no plugin owns the id. */
const char *plugin_cmd_name_by_id(int cmd_id)
{
    for (int i = 0; i < s_n_plugins; i++)
        for (int j = 0; j < s_plugins[i].n_funcs; j++)
            if (s_plugins[i].funcs[j].cmdID == cmd_id)
                return s_plugins[i].funcs[j].itemName;
    return NULL;
}

/* ------------------------------------------------------------------
 * NPPM host message router
 * ------------------------------------------------------------------ */
static long host_msg_cb(unsigned int msg, unsigned long wParam, long lParam)
{
    return plugin_host_message(msg, wParam, lParam);
}

/* External hooks from sci_c.h */
#include "sci_c.h"
#include "lexer.h"

/* ------------------------------------------------------------------
 * G33 — NPPN_* notification dispatching
 *
 * Each helper builds an SCNotification with nmhdr.code = NPPN_* and
 * nmhdr.idFrom = (uintptr_t)buffer_id (NppDoc *). The notification is
 * sent to every loaded plugin's beNotified() entry. Plugins compare
 * code to their own NPPN_* expectations.
 * ------------------------------------------------------------------ */

static void fire_notification(unsigned int code, void *buffer_id) {
    SCNotification n;
    memset(&n, 0, sizeof(n));
    /* GAP-157b — stamp hwndFrom with the host handle plugins were given
     * in NppData (macOS stamps kHandleNpp the same way,
     * NppPluginManager.mm:541-543): a Windows-idiom
     * `hwndFrom == nppData._nppHandle` source filter now matches.
     * EXCEPTION: NPPN_DOCORDERCHANGED — Windows overloads hwndFrom with
     * the new tab index there, and the LuaScript port reads it as an
     * int; keep it NULL (= index unknown) rather than a fake pointer.
     * SCN_* forwards are untouched: ScintillaGTK stamps the real
     * emitting widget, which equals scintillaMain/SecondHandle — ports
     * (ColumnsPlusPlus elastic tabstops) rely on that identity. */
    n.nmhdr.hwndFrom = (code == NPPN_DOCORDERCHANGED)
                           ? NULL : (void *)s_npp_data.nppHandle;
    n.nmhdr.idFrom   = (uptr_t)buffer_id;
    n.nmhdr.code     = code;
    /* Use the generic plugin_notify_all dispatcher already wired. */
    plugin_notify_all(&n);
}

void plugin_notify_buffer_activated(void *buf)  { fire_notification(NPPN_BUFFERACTIVATED, buf); }
void plugin_notify_file_opened(void *buf)        { fire_notification(NPPN_FILEOPENED,     buf); }
void plugin_notify_file_saved(void *buf)         { fire_notification(NPPN_FILESAVED,      buf); }
void plugin_notify_file_before_close(void *buf)  { fire_notification(NPPN_FILEBEFORECLOSE,buf); }
void plugin_notify_file_closed(void *buf)        { fire_notification(NPPN_FILECLOSED,     buf); }
void plugin_notify_lang_changed(void *buf)       { fire_notification(NPPN_LANGCHANGED,    buf); }
void plugin_notify_readonly_changed(void *buf)   { fire_notification(NPPN_READONLYCHANGED,buf); }
void plugin_notify_doc_order_changed(void)       { fire_notification(NPPN_DOCORDERCHANGED, NULL); }
void plugin_notify_ready(void)                   { fire_notification(NPPN_READY,           NULL); }
void plugin_notify_before_shutdown(void)         { fire_notification(NPPN_BEFORESHUTDOWN,  NULL); }
void plugin_notify_shutdown(void)                { fire_notification(NPPN_SHUTDOWN,        NULL); }

/* GAP-157d — macOS unloads every plugin right after NPPN_SHUTDOWN
 * (PluginInfo dtor dlclose, NppPluginManager.mm:88-90/525-527); Linux
 * never dlclose'd, so plugin destructors/atexit never ran. The table is
 * emptied FIRST so a stray late dispatch cannot reach a dying .so. */
void plugin_unload_all(void)
{
    int n = s_n_plugins;
    s_n_plugins = 0;
    for (int i = 0; i < n; i++) {
        if (s_plugins[i].dl_handle)
            dlclose(s_plugins[i].dl_handle);
        s_plugins[i].dl_handle = NULL;
        s_plugins[i].funcs     = NULL;
        s_plugins[i].n_funcs   = 0;
    }
}

/* Track plugin panel registrations — stub list for now; G21 hooks them in. */
typedef struct {
    void      *panel_widget;   /* plugin-owned GtkWidget */
    char      *title;          /* owned copy (GAP-49) */
    GtkWidget *frame;          /* our panel_frame once docked, or NULL */
    int        visible;
    /* GAP-81 — NPPM_DMM_SETPANELINFO restore metadata. module NULL =
     * never declared = not restorable. cmd_name is resolved at declare
     * time (names survive FuncItem reordering; index is the fallback). */
    char      *module;
    int        cmd_index;
    char      *cmd_name;
    /* GAP-185 — NPPM_DMMREGASDCKDLG (Windows-named registration). The
     * tTbData uMask, kept so its DWS_DF_CONT_* hint can pick the default
     * dock side for the panel. has_mask distinguishes "never given" from
     * a mask of 0 (CONT_LEFT is zero). float_pending = DWS_DF_FLOATING,
     * consumed once at the first show (macOS NppPluginManager parity).
     * dock_name is the stable frame name derived from pszModuleName +
     * dlgID (side/width memory survives plugin load-order changes, which
     * the legacy plugin-panel-N name does not). */
    unsigned int dock_mask;
    gboolean     has_mask;
    gboolean     float_pending;
    char        *dock_name;
} PluginPanel;
static PluginPanel s_plugin_panels[32];
static int         s_plugin_panel_count = 0;

/* GAP-185 — default dock region from a registered panel's uMask, or -1
 * when the plugin never provided one. Values match NppDockSide (0 left /
 * 1 right / 2 bottom); CONT_TOP maps to bottom (no top dock). Mirrors
 * macOS dockSideHintForPanelView, including the &0x7 quirk: a mask of
 * DWS_DF_FLOATING alone reads as CONT_LEFT. */
static int dock_side_hint_from_mask(unsigned int mask)
{
    switch ((mask >> 28) & 0x7) {   /* CONT_* container bits */
        case CONT_LEFT:   return NPP_DOCK_LEFT;
        case CONT_RIGHT:  return NPP_DOCK_RIGHT;
        case CONT_TOP:                       /* no top dock — falls through */
        case CONT_BOTTOM: return NPP_DOCK_BOTTOM;
    }
    return -1;
}

/* Indicator / marker slot allocators — Windows/macOS layout (8pu.12/.13):
 * indicators 9..20 (links own 8 = INDIC_CONTAINER), markers 1..14. Ranges
 * live in npp_scintilla_ids.h. */
/* npplnx-8pu.15 (= macOS 50392a0 SpanIDAllocator): indicators come from
 * three disjoint spans tried in order — 9-20, spare 27, extension 44-63
 * (patch 0022). A request is satisfied contiguously within ONE span. */
static struct { int next, limit; } s_ind_spans[] = {
    { NPP_PLUGIN_INDIC_FIRST,     NPP_PLUGIN_INDIC_LIMIT     },
    { NPP_PLUGIN_INDIC_SPARE,     NPP_PLUGIN_INDIC_SPARE + 1 },
    { NPP_PLUGIN_INDIC_EXT_FIRST, NPP_PLUGIN_INDIC_EXT_LIMIT },
};
static int s_next_marker    = NPP_PLUGIN_MARKER_FIRST;
static int s_next_alloc_cmd = 11000;                /* well above CMD_ID_BASE */

/* Canonical Windows NPP LangType values, ported from macOS
 * NppPluginManager.mm:700-797. A plugin built against
 * Notepad_plus_msgs.h sees the same L_* IDs on every platform. */
static const struct { const char *name; int id; } s_langtypes[] = {
            { "c",            2  }, { "cpp",          3  }, { "cs",           4  },
            { "objc",         5  }, { "java",         6  }, { "rc",           7  },
            { "html",         8  }, { "xml",          9  }, { "makefile",     10 },
            { "pascal",       11 }, { "batch",        12 }, { "ini",          13 },
            { "asp",          16 }, { "sql",          17 }, { "vb",           18 },
            { "css",          20 }, { "perl",         21 }, { "python",       22 },
            { "lua",          23 }, { "tex",          24 }, { "fortran",      25 },
            { "bash",         26 }, { "actionscript", 27 }, { "nsis",         28 },
            { "tcl",          29 }, { "lisp",         30 }, { "scheme",       31 },
            { "asm",          32 }, { "diff",         33 }, { "props",        34 },
            { "postscript",   35 }, { "ruby",         36 }, { "smalltalk",    37 },
            { "vhdl",         38 }, { "kix",          39 }, { "autoit",       40 },
            { "caml",         41 }, { "ada",          42 }, { "verilog",      43 },
            { "matlab",       44 }, { "haskell",      45 }, { "inno",         46 },
            { "cmake",        48 }, { "yaml",         49 }, { "cobol",        50 },
            { "d",            52 }, { "powershell",   53 }, { "r",            54 },
            { "coffeescript", 56 }, { "json",         57 }, { "javascript",   58 },
            { "javascript.js",58 }, { "fortran77",    59 }, { "baanc",        60 },
            { "swift",        64 }, { "avs",          66 }, { "blitzbasic",   67 },
            { "purebasic",    68 }, { "freebasic",    69 }, { "csound",       70 },
            { "erlang",       71 }, { "escript",      72 }, { "forth",        73 },
            { "latex",        74 }, { "nim",          76 }, { "nncrontab",    77 },
            { "oscript",      78 }, { "registry",     80 }, { "rust",         81 },
            { "spice",        82 }, { "visualprolog", 84 }, { "typescript",   85 },
            { "mssql",        87 }, { "gdscript",     88 }, { "hollywood",    89 },
            { "go",           90 }, { "raku",         91 }, { "toml",         92 },
            { "sas",          93 },
};

static int langtype_from_key(const char *key)
{
    if (!key) return 0;
    for (size_t i = 0; i < G_N_ELEMENTS(s_langtypes); i++)
        if (g_ascii_strcasecmp(key, s_langtypes[i].name) == 0)
            return s_langtypes[i].id;
    return 0;
}

static const char *langtype_to_key(int id)
{
    for (size_t i = 0; i < G_N_ELEMENTS(s_langtypes); i++)
        if (s_langtypes[i].id == id) return s_langtypes[i].name;
    return NULL;
}

long plugin_host_message(unsigned int msg, unsigned long wParam, long lParam)
{
    switch (msg) {

    /* ── Scintilla / view ────────────────────────────────────────────── */
    case NPPM_GETCURRENTSCINTILLA: {
        NppDoc *doc = editor_current_doc();
        /* GAP-160 — with split routing ON (macOS
         * pluginSplitViewRouting, default), report view 1 when the
         * focused editor IS the secondary split view; OFF forces the
         * macOS fallback of always-main. */
        int view = 0;
        if (g_prefs.plugin_split_routing && doc &&
            doc->sci == split_secondary_current_sci())
            view = 1;
        if (lParam) *((int *)(intptr_t)lParam) = view;
        (void)wParam;
        return doc ? (long)(intptr_t)doc->sci : 0L;
    }
    case NPPM_GETCURRENTVIEW: {
        NppDoc *doc = editor_current_doc();
        return (g_prefs.plugin_split_routing && doc &&
                doc->sci == split_secondary_current_sci()) ? 1L : 0L;
    }
    case NPPM_GETCURRENTBUFFERID: {
        NppDoc *doc = editor_current_doc();
        return doc ? (long)(intptr_t)doc : 0L;
    }
    case NPPM_GETFULLPATHFROMBUFFERID: {
        /* GAP-51 (macOS 56b5eff): a bufferID is an NppDoc* handle we handed
         * out earlier — validate it against the live document set before
         * dereferencing, so a stale/garbage ID from a plugin can't crash. */
        NppDoc *doc = validate_buffer_id((void *)(intptr_t)wParam);
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return doc && doc->filepath ? (long)strlen(doc->filepath) : 0;
        if (doc && doc->filepath) snprintf(buf, 2048, "%s", doc->filepath);
        else buf[0] = '\0';
        return doc && doc->filepath ? (long)strlen(doc->filepath) : 0;
    }

    /* ── Document set ────────────────────────────────────────────────── */
    case NPPM_GETNBOPENFILES:
        return (long)editor_page_count();
    case NPPM_DOOPEN: {
        /* GAP-51 (macOS 17eda10): guard NULL/empty/dangling paths — a
         * plugin passing a stale pointer must not crash the host. */
        const char *path = (const char *)(intptr_t)lParam;
        if (!path || !*path) return 0;
        if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) return 0;
        return editor_open_path(path) ? 1 : 0;
    }

    /* ── Path queries ────────────────────────────────────────────────── */
    case NPPM_GETFULLCURRENTPATH: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) snprintf(buf, 2048, "%s", doc->filepath);
        else buf[0] = '\0';
        return 1L;
    }
    case NPPM_GETFILENAME: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) {
            const char *base = strrchr(doc->filepath, '/');
            snprintf(buf, 256, "%s", base ? base + 1 : doc->filepath);
        } else buf[0] = '\0';
        return 1L;
    }
    case NPPM_GETDIRECTORYPATH: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) {
            char *dir = g_path_get_dirname(doc->filepath);
            snprintf(buf, 2048, "%s", dir); g_free(dir);
        } else buf[0] = '\0';
        return 1L;
    }
    case NPPM_GETNAMEPART: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) {
            const char *base = strrchr(doc->filepath, '/');
            const char *name = base ? base + 1 : doc->filepath;
            const char *dot = strrchr(name, '.');
            if (dot) snprintf(buf, 256, "%.*s", (int)(dot - name), name);
            else     snprintf(buf, 256, "%s", name);
        } else buf[0] = '\0';
        return 1L;
    }
    case NPPM_GETEXTPART: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        NppDoc *doc = editor_current_doc();
        if (doc && doc->filepath) {
            const char *dot = strrchr(doc->filepath, '.');
            snprintf(buf, 64, "%s", dot ? dot : "");
        } else buf[0] = '\0';
        return 1L;
    }

    /* ── App-wide paths ──────────────────────────────────────────────── */
    case NPPM_GETNPPDIRECTORY: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        /* System data dir is /usr/share/<APP_DATA_DIR> (NOT APP_CONFIG_DIR which is
         * the dotfile user dir). */
        snprintf(buf, 2048, "/usr/share/%s", APP_DATA_DIR);
        return 1L;
    }
    case NPPM_GETNPPSETTINGSDIRPATH: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        {
            gchar *p = npp_user_dir();
            g_strlcpy(buf, p, 2048);
            g_free(p);
        }
        return 1L;
    }
    case NPPM_GETPLUGINSCONFIGDIR: {
        /* macOS parity (NppPluginManager.mm:1438): the answer is
         * <plugins>/Config, created lazily HERE on every query — the
         * plugins/ base dir itself is made earlier at scan stage
         * (plugin_load_all). Plugins append only their filename. */
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        {
            gchar *p = npp_local_file("plugins", "Config");
            g_mkdir_with_parents(p, 0755);
            g_strlcpy(buf, p, 2048);
            g_free(p);
        }
        return 1L;
    }
    case NPPM_GETPLUGINHOMEPATH: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        /* Plugins live alongside their .so under .../plugins/<Name>/. We don't
         * track which plugin is calling, so return the parent dir. */
        {
            gchar *p = npp_local_file("plugins", NULL);
            g_strlcpy(buf, p, 2048);
            g_free(p);
        }
        return 1L;
    }
    case NPPM_GETAPPDATAPLUGINSALLOWED:
        return 1L;

    /* ── Caret position ──────────────────────────────────────────────────
     * ZERO-BASED, like Windows NppBigSwitch and macOS NppPluginManager.mm
     * (both return a bare SCI_LINEFROMPOSITION / SCI_GETCOLUMN). These used
     * to add 1, which reads as a display line/column number but is not what
     * the plugin SDK promises — a plugin comparing this against its own
     * SCI_LINEFROMPOSITION result is then off by one on every line. */
    case NPPM_GETCURRENTLINE: {
        NppDoc *doc = editor_current_doc();
        if (!doc) return 0;
        sptr_t pos = scintilla_send_message(SCINTILLA(doc->sci), SCI_GETCURRENTPOS, 0, 0);
        return (long)scintilla_send_message(SCINTILLA(doc->sci),
            SCI_LINEFROMPOSITION, pos, 0);
    }
    case NPPM_GETCURRENTCOLUMN: {
        NppDoc *doc = editor_current_doc();
        if (!doc) return 0;
        sptr_t pos = scintilla_send_message(SCINTILLA(doc->sci), SCI_GETCURRENTPOS, 0, 0);
        return (long)scintilla_send_message(SCINTILLA(doc->sci),
            SCI_GETCOLUMN, pos, 0);
    }
    case NPPM_GETCURRENTDIRECTORY:
        /* Synonym for GETDIRECTORYPATH (path of current doc's containing dir) */
        return plugin_host_message(NPPM_GETDIRECTORYPATH, wParam, lParam);

    /* ── Language ────────────────────────────────────────────────────── */
    case NPPM_GETCURRENTLANGTYPE: {
        /* Canonical Windows NPP LangType values, ported from macOS
         * NppPluginManager.mm:700-797. A plugin built against
         * Notepad_plus_msgs.h sees the same L_* IDs on every platform. */
        NppDoc *doc = editor_current_doc();
        int *out = (int *)(intptr_t)lParam;
        if (!doc || !doc->sci) { if (out) *out = 0; return 0; }
        const char *lang = g_object_get_data(G_OBJECT(doc->sci), "npp-lang");
        if (!lang) lang = "";
        int found = langtype_from_key(lang);
        if (out) *out = found;
        return found;
    }
    case NPPM_GETLANGUAGENAME: {
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0L;
        int langType = (int)wParam;
        static const struct { int id; const char *display; } lname[] = {
            { 0,  "Normal text"     }, { 1,  "PHP"               },
            { 2,  "C"               }, { 3,  "C++"               },
            { 4,  "C#"              }, { 5,  "Objective-C"       },
            { 6,  "Java"            }, { 7,  "RC"                },
            { 8,  "HTML"            }, { 9,  "XML"               },
            { 10, "Makefile"        }, { 11, "Pascal"            },
            { 12, "Batch"           }, { 13, "ini"               },
            { 16, "ASP"             }, { 17, "SQL"               },
            { 18, "Visual Basic"    }, { 20, "CSS"               },
            { 21, "Perl"            }, { 22, "Python"            },
            { 23, "Lua"             }, { 24, "TeX"               },
            { 25, "Fortran"         }, { 26, "Shell"             },
            { 27, "Flash ActionScript" }, { 28, "NSIS"           },
            { 29, "TCL"             }, { 30, "Lisp"              },
            { 31, "Scheme"          }, { 32, "Assembly"          },
            { 33, "Diff"            }, { 34, "Properties"        },
            { 35, "PostScript"      }, { 36, "Ruby"              },
            { 37, "Smalltalk"       }, { 38, "VHDL"              },
            { 39, "KiXtart"         }, { 40, "AutoIt"            },
            { 41, "CAML"            }, { 42, "Ada"               },
            { 43, "Verilog"         }, { 44, "MATLAB"            },
            { 45, "Haskell"         }, { 46, "Inno Setup"        },
            { 48, "CMake"           }, { 49, "YAML"              },
            { 50, "COBOL"           }, { 52, "D"                 },
            { 53, "PowerShell"      }, { 54, "R"                 },
            { 56, "CoffeeScript"    }, { 57, "JSON"              },
            { 58, "JavaScript"      }, { 59, "Fortran 77"        },
            { 60, "BaanC"           }, { 64, "Swift"             },
            { 66, "AviSynth"        }, { 67, "BlitzBasic"        },
            { 68, "PureBasic"       }, { 69, "FreeBasic"         },
            { 70, "Csound"          }, { 71, "Erlang"            },
            { 72, "ESCRIPT"         }, { 73, "Forth"             },
            { 74, "LaTeX"           }, { 76, "Nim"               },
            { 77, "nnCron"          }, { 78, "OScript"           },
            { 80, "Registry"        }, { 81, "Rust"              },
            { 82, "Spice"           }, { 84, "Visual Prolog"     },
            { 85, "TypeScript"      }, { 87, "MS-SQL"            },
            { 88, "GDScript"        }, { 89, "Hollywood"         },
            { 90, "Go"              }, { 91, "Raku"              },
            { 92, "TOML"            }, { 93, "SAS"               },
        };
        for (size_t i = 0; i < G_N_ELEMENTS(lname); i++) {
            if (lname[i].id == langType) {
                g_strlcpy(buf, lname[i].display, 1024);
                return (long)strlen(buf);
            }
        }
        buf[0] = '\0';
        return 0L;
    }

    /* ── Version / mode ──────────────────────────────────────────────── */
    case NPPM_GETNPPVERSION:
        /* GAP-88h — (major << 16) | minor. macOS parity: both ports
         * report Notepad++ 8.7, NOT their own port version — ported
         * Windows plugins gate features on N++ version thresholds and
         * a literal 1.x would disable everything. */
        return (long)((8 << 16) | 7);
    case NPPM_ISDARKMODEENABLED: {
        /* GAP-88g — truthful now: resolves the live appearance (dark /
         * light / auto-follows-system) via theme_mode_from_prefs(). */
        extern ThemeMode theme_mode_from_prefs(void);
        return theme_mode_from_prefs() == THEME_DARK ? 1L : 0L;
    }

    /* ── Resource allocators ─────────────────────────────────────────── */
    /* npplnx-8pu.7 — Windows/macOS allocator semantics (macOS
     * NppPluginManager.mm IDAllocator, PluginsManager.cpp:798-834):
     * count <= 0, a null out-pointer and exhaustion are all REFUSED and
     * logged (the old code let a negative count rewind the pool —
     * runtime-confirmed double grants). On refusal CMDID and MARKER
     * zero *lParam; INDICATOR leaves it untouched (Windows parity). */
    case NPPM_ALLOCATECMDID: {
        int count = (int)wParam;
        int *out = (int *)(intptr_t)lParam;
        if (!out) return 0;
        if (count <= 0 || count > ALLOC_CMD_LIMIT - s_next_alloc_cmd) {
            *out = 0;
            g_warning("plugin: NPPM_ALLOCATECMDID(%d) refused: range %d-%d "
                      "exhausted or invalid request",
                      count, ALLOC_CMD_BASE, ALLOC_CMD_LIMIT - 1);
            return 0;
        }
        *out = s_next_alloc_cmd;
        s_next_alloc_cmd += count;
        return 1;
    }
    case NPPM_ALLOCATEINDICATOR: {
        int count = (int)wParam;
        int *out = (int *)(intptr_t)lParam;
        if (!out) return 0;
        if (count > 0) {
            for (gsize sp = 0; sp < G_N_ELEMENTS(s_ind_spans); sp++) {
                if (count <= s_ind_spans[sp].limit - s_ind_spans[sp].next) {
                    *out = s_ind_spans[sp].next;
                    s_ind_spans[sp].next += count;
                    g_message("plugin: NPPM_ALLOCATEINDICATOR(%d) -> "
                              "indicators %d-%d",
                              count, *out, *out + count - 1);
                    return 1;
                }
            }
        }
        g_warning("plugin: NPPM_ALLOCATEINDICATOR(%d) refused: spans %d-%d, "
                  "%d, %d-%d exhausted or invalid request",
                  count, NPP_PLUGIN_INDIC_FIRST, NPP_PLUGIN_INDIC_LIMIT - 1,
                  NPP_PLUGIN_INDIC_SPARE,
                  NPP_PLUGIN_INDIC_EXT_FIRST, NPP_PLUGIN_INDIC_EXT_LIMIT - 1);
        return 0;
    }
    case NPPM_ALLOCATEMARKER: {
        int count = (int)wParam;
        int *out = (int *)(intptr_t)lParam;
        if (!out) return 0;
        if (count <= 0 || count > ALLOC_MARKER_LIMIT - s_next_marker) {
            *out = 0;
            g_warning("plugin: NPPM_ALLOCATEMARKER(%d) refused: range "
                      "%d-%d exhausted or invalid request",
                      count, NPP_PLUGIN_MARKER_FIRST, ALLOC_MARKER_LIMIT - 1);
            return 0;
        }
        *out = s_next_marker;
        s_next_marker += count;
        g_message("plugin: NPPM_ALLOCATEMARKER(%d) -> markers %d-%d",
                  count, *out, *out + count - 1);
        return 1;
    }
    case NPPM_GETBOOKMARKID:
        return (long)SC_MARKNUM_BOOKMARK;

    /* ── Dockable plugin panel API (G21 backbone) ────────────────────── */
    case NPPM_DMM_REGISTERPANEL: {
        /* Linux ABI: lParam = the plugin's GtkWidget*, wParam = optional
         * panel title (const char *, may be 0 — older plugins). GAP-51:
         * reject NULL / non-widget pointers so a bogus handle can't
         * crash later show/hide. GAP-49: the widget is wrapped in a
         * standard panel_frame and docked into the right-side host on
         * first SHOWPANEL. */
        if (s_plugin_panel_count >= 32) return 0;
        /* GAP-88j EVALUATED AND REJECTED: auto-accepting the macOS
         * param order via a GTK_IS_WIDGET sniff SEGFAULTS — type-
         * checking an arbitrary pointer dereferences the title string's
         * bytes as a GTypeClass pointer (reproduced live: "Sniff Panel"
         * → non-canonical address → crash), and every deeper GType
         * probe just moves the faulting read down one level. Strict
         * Linux order stays: lParam = GtkWidget*, wParam = title
         * (PORTING_NOTES trap #8 — ports swap two args once). */
        void *w = (void *)(intptr_t)lParam;
        const char *title = (const char *)(intptr_t)wParam;
        if (!w || !GTK_IS_WIDGET(w)) return 0;
        PluginPanel *p = &s_plugin_panels[s_plugin_panel_count++];
        p->panel_widget = w;
        p->visible = 0;
        p->frame = NULL;
        g_free(p->title);
        p->title = title ? g_strdup(title) : g_strdup("Plugin Panel");
        return (long)s_plugin_panel_count;  /* opaque handle */
    }
    case NPPM_DMM_SHOWPANEL: {
        int idx = (int)wParam - 1;
        if (idx < 0 || idx >= s_plugin_panel_count) return 0;
        PluginPanel *p = &s_plugin_panels[idx];
        if (!p->panel_widget || !GTK_IS_WIDGET(p->panel_widget)) return 0;
        if (!p->frame) {
            extern GtkWidget *main_plugin_panel_attach(const char *,
                                                       const char *,
                                                       GtkWidget *, int);
            char namebuf[32];
            const char *name = p->dock_name;   /* GAP-185 — stable key */
            if (!name) {
                g_snprintf(namebuf, sizeof namebuf,
                           "plugin-panel-%d", idx + 1);
                name = namebuf;
            }
            /* GAP-185 — Windows-parity docking hint (tTbData uMask): the
             * mask picks the DEFAULT dock side, only while the user has
             * no remembered side for this panel (right = absent-default
             * in panelstate — exactly the macOS _hasDockKey gate).
             * Resolved here, applied inside the attach so the frame is
             * packed into its host exactly once. */
            int hint = p->has_mask ? dock_side_hint_from_mask(p->dock_mask)
                                   : -1;
            p->frame = main_plugin_panel_attach(name, p->title,
                                                GTK_WIDGET(p->panel_widget),
                                                hint);
            if (!p->frame) return 0;
            /* GAP-81/83 — pop-out support (the frame's detach button
             * dispatches floating_toggle on this name) + per-panel width
             * memory and open-state save triggers via panelstate. The
             * panelstate key is the TITLE (stable across sessions;
             * plugin-panel-N is load-order-dependent). Not restorable
             * through the built-in toggle replay — plugin restore is
             * the SETPANELINFO phase-2 path. */
            floating_register(name, p->frame);
            panelstate_register(p->title, p->frame, FALSE);
        }
        p->visible = 1;
        gtk_widget_set_visible(GTK_WIDGET(p->panel_widget), TRUE);
        gtk_widget_set_visible(p->frame, TRUE);
        /* GAP-185 — DWS_DF_FLOATING (Windows-named registration): float
         * on the FIRST show only — afterwards the user's pop/dock
         * choices own the state (macOS floatShowPending parity). */
        if (p->float_pending) {
            p->float_pending = FALSE;
            floating_popout(panel_frame_get_name(p->frame));
        }
        panelstate_layout_changed();   /* GAP-81 — persist open set */
        return 1;
    }
    case NPPM_DMM_HIDEPANEL: {
        int idx = (int)wParam - 1;
        if (idx < 0 || idx >= s_plugin_panel_count) return 0;
        PluginPanel *p = &s_plugin_panels[idx];
        p->visible = 0;
        if (p->frame) gtk_widget_set_visible(p->frame, FALSE);
        panelstate_layout_changed();   /* GAP-81 — persist open set */
        return 1;
    }
    case NPPM_DMM_UNREGISTERPANEL: {
        /* Hide the frame and detach the plugin's widget so the plugin
         * regains sole ownership; the frame husk stays (slots are not
         * reused within a session — cheap and safe). */
        int idx = (int)wParam - 1;
        if (idx < 0 || idx >= s_plugin_panel_count) return 0;
        PluginPanel *p = &s_plugin_panels[idx];
        if (p->frame) gtk_widget_set_visible(p->frame, FALSE);
        p->panel_widget = NULL;
        return 1;
    }
    case NPPM_DMM_SETPANELINFO: {
        /* GAP-81 (macOS 7d74dcb): wParam = REGISTERPANEL handle, lParam =
         * const NppPanelInfo *. May legitimately point at the caller's
         * stack — same trust level as the title lParam in REGISTERPANEL.
         * The command NAME is resolved NOW; runtime cmd ids are
         * load-order-dependent and never persisted. */
        int idx = (int)wParam - 1;
        if (idx < 0 || idx >= s_plugin_panel_count) return 0;
        const NppPanelInfo *info = (const NppPanelInfo *)(intptr_t)lParam;
        if (!info || !info->moduleName || !*info->moduleName) return 0;
        PluginPanel *p = &s_plugin_panels[idx];
        g_free(p->module);
        g_free(p->cmd_name);
        p->module    = g_strdup(info->moduleName);
        p->cmd_index = info->cmdIndex;
        p->cmd_name  = NULL;
        for (int i = 0; i < s_n_plugins; i++) {
            if (g_ascii_strcasecmp(s_plugins[i].name, p->module) != 0)
                continue;
            if (p->cmd_index >= 0 && p->cmd_index < s_plugins[i].n_funcs)
                p->cmd_name =
                    g_strdup(s_plugins[i].funcs[p->cmd_index].itemName);
            break;
        }
        return 1;
    }

    /* ── Menu / toolbar (stub-only for now) ──────────────────────────── */
    case NPPM_GETMENUHANDLE:
        /* No HMENU equivalent on Linux; return NULL. Plugins should fall
         * back to NPPM_MENUCOMMAND if they relied on raw menu access. */
        return 0;
    case NPPM_ADDTOOLBARICON_FORDARKMODE:
        /* Linux ABI (GAP-74): wParam = the plugin FuncItem cmdID, lParam
         * = const char * path to a PNG icon (both light+dark sets are
         * the plugin's concern on this platform). */
        {
            /* GAP-157g (supersedes the GAP-88g add-time resolve) — hand
             * the RAW hint plus the owning plugin's directory to the
             * toolbar; it resolves macOS's lookup order (hint_dark →
             * hint → toolbar_dark.png → toolbar.png, probed in the
             * plugin root then resources/, MWC:2808-2853) and can
             * re-resolve live on a theme flip. */
            const char *icon = (const char *)(intptr_t)lParam;
            const char *dir  = NULL;
            gboolean    owned = FALSE;
            /* npplnx-8pu.8 — cmdID 0 (dropped/separator items match it)
             * and ids no FuncItem owns made DEAD buttons; refuse like
             * macOS (returns 0). The owner scan below doubles as the
             * validity check. */
            if ((int)wParam == 0) {
                g_warning("plugin: ADDTOOLBARICON refused for cmdID 0");
                return 0;
            }
            for (int i = 0; i < s_n_plugins && !owned; i++)
                for (int f = 0; f < s_plugins[i].n_funcs; f++)
                    if (s_plugins[i].funcs[f].pFunc &&
                        s_plugins[i].funcs[f].cmdID == (int)wParam) {
                        dir = s_plugins[i].dir;
                        owned = TRUE;
                        break;
                    }
            if (!owned) {
                g_warning("plugin: ADDTOOLBARICON refused for unknown "
                          "cmdID %d", (int)wParam);
                return 0;
            }
            extern void toolbar_add_plugin_button(const char *,
                                                  const char *, int,
                                                  const char *);
            toolbar_add_plugin_button(dir, icon, (int)wParam,
                                      plugin_cmd_name_by_id((int)wParam));
            return 1;
        }
    case NPPM_DARKMODESUBCLASSANDTHEME:
        return 0;

    /* ── G36 additions ───────────────────────────────────────────────── */
    case NPPM_SAVECURRENTSESSION: {
        extern void session_save(void);
        session_save();
        return 1;
    }
    case NPPM_SAVEALLFILES: {
        return editor_save_all() ? 1 : 0;
    }
    case NPPM_SAVEFILE: {
        /* lParam = path; save the buffer whose filepath matches. We only
         * track the active doc easily, so this is a no-op if not active. */
        const char *path = (const char *)(intptr_t)lParam;
        NppDoc *d = editor_current_doc();
        if (d && d->filepath && path && strcmp(d->filepath, path) == 0)
            return editor_save() ? 1 : 0;
        return 0;
    }
    case NPPM_RELOADFILE: {
        /* GAP-190 — Windows contract: BOOL NPPM_RELOADFILE(BOOL
         * withAlert, TCHAR *path). Any open doc matching the path
         * reloads (not just the current one); withAlert shows the
         * reload confirmation only when that doc has unsaved changes,
         * otherwise the reload is silent and unconditional. */
        const char *path = (const char *)(intptr_t)lParam;
        return editor_plugin_reload_file(path, wParam != 0) ? 1 : 0;
    }
    case NPPM_RELOADBUFFERID: {
        NppDoc *d = (NppDoc *)(intptr_t)wParam;
        if (d && d == editor_current_doc()) {
            editor_reload_current();
            return 1;
        }
        return 0;
    }
    case NPPM_MENUCOMMAND: {
        /* lParam = command ID. GAP-88d: the five Windows IDM_ ids macOS
         * maps work here too (any other IDM never worked on macOS
         * either); everything else is a plugin FuncItem cmdID. */
        const char *idm_action = NULL;
        switch ((int)lParam) {
        case 41001: idm_action = "new";       break;   /* IDM_FILE_NEW      */
        case 41002: idm_action = "open";      break;   /* IDM_FILE_OPEN     */
        case 41003: idm_action = "close";     break;   /* IDM_FILE_CLOSE    */
        case 41004: idm_action = "close-all"; break;   /* IDM_FILE_CLOSEALL */
        case 41006: idm_action = "save";      break;   /* IDM_FILE_SAVE     */
        }
        if (idm_action) {
            GApplication *app = g_application_get_default();
            if (!app) return 0;
            g_action_group_activate_action(G_ACTION_GROUP(app),
                                           idm_action, NULL);
            return 1;
        }
        return plugin_run_command_by_id((int)lParam) ? 1 : 0;
    }
    case NPPM_GETCURRENTMACROSTATUS: {
        /* 0 = none, 1 = recording, 2 = playable. */
        extern gboolean macro_is_recording(void);
        extern gboolean macro_has_macro(void);
        if (macro_is_recording()) return 1;
        if (macro_has_macro())    return 2;
        return 0;
    }
    case NPPM_CREATESCINTILLAHANDLE: {
        editor_new_doc();
        NppDoc *d = editor_current_doc();
        return d ? (long)(intptr_t)d->sci : 0;
    }
    case NPPM_DESTROYSCINTILLAHANDLE: {
        /* Plugins shouldn't destroy sci widgets directly on Linux — the
         * tab manager owns lifecycle. Return 1 to claim handled. */
        return 1;
    }
    case NPPM_GETNBSESSIONFILES: {
        return (long)editor_page_count();
    }
    case NPPM_GETSESSIONFILES: {
        char **arr = (char **)(intptr_t)lParam;
        if (!arr) return 0;
        int n = editor_page_count();
        int out = 0;
        for (int i = 0; i < n; i++) {
            NppDoc *d = editor_doc_at(i);
            if (d && d->filepath) arr[out++] = g_strdup(d->filepath);
        }
        return out;
    }
    case NPPM_GETLINENUMBERWIDTHMODE:
        return 0;  /* 0 = dynamic, 1 = constant */
    case NPPM_SETLINENUMBERWIDTHMODE:
        return 1;  /* accept but no-op for now */
    case NPPM_TRIGGERTABBARCONTEXTMENU:
        /* Plugins can request the tab context menu to appear. Stub. */
        return 0;

    /* ── G36 batch 2 ─────────────────────────────────────────────────── */
    case NPPM_GETOPENFILENAMES:
    case NPPM_GETOPENFILENAMESPRIMARY: {
        char **arr = (char **)(intptr_t)wParam;
        int    cap = (int)lParam;
        if (!arr) return (long)editor_page_count();
        int n = editor_page_count();
        int out = 0;
        for (int i = 0; i < n && out < cap; i++) {
            NppDoc *d = editor_doc_at(i);
            if (d && d->filepath) arr[out++] = g_strdup(d->filepath);
        }
        return (long)out;
    }
    case NPPM_GETOPENFILENAMESSECOND:
        /* No second view yet (G14 deferred). */
        return 0;
    case NPPM_SAVECURRENTSESSIONAS: {
        /* lParam = path; we don't support custom paths yet — fall back to default. */
        extern void session_save(void);
        session_save();
        return 1;
    }
    case NPPM_LOADSESSION: {
        extern void session_restore(void);
        session_restore();
        return 1;
    }
    case NPPM_ACTIVATEDOC: {
        /* wParam = view (0/1), lParam = index */
        GtkWidget *n = editor_get_notebook();
        if (n) gtk_notebook_set_current_page(GTK_NOTEBOOK(n), (int)lParam);
        return 1;
    }
    case NPPM_RUNMENUCOMMAND:
        /* Synonym for MENUCOMMAND. */
        return plugin_host_message(NPPM_MENUCOMMAND, wParam, lParam);

    case NPPM_GETBUFFERLANGTYPE: {
        /* GAP-157a — Windows contract: int(UINT_PTR bufferID); -1 for
         * an invalid id (macOS NppPluginManager.mm:1382-1398). Was an
         * alias of GETCURRENTLANGTYPE that ignored the bufferID, so
         * plugins asking about a BACKGROUND buffer (LuaScript, NppMCP)
         * got the active buffer's language. Resolution mirrors macOS:
         * built-in table, then loaded-UDL name → L_USER, else L_TEXT. */
        NppDoc *d = validate_buffer_id((void *)(intptr_t)wParam);
        if (!d || !d->sci) return -1;
        const char *lang = g_object_get_data(G_OBJECT(d->sci), "npp-lang");
        if (!lang) lang = "";
        int found = langtype_from_key(lang);
        if (found == 0 && lang[0] && udl_find_by_name(lang) >= 0)
            return 15;   /* L_USER */
        return found;
    }
    case NPPM_SETBUFFERLANGTYPE: {
        /* GAP-88f (Windows: BOOL(bufferID, langType); macOS parity):
         * 0 = plain text; unmapped ids / L_USER refused like Windows
         * refuses out-of-range values. Fires NPPN_LANGCHANGED — the
         * macOS setLanguage: contract (explicit language change). */
        NppDoc *d = wParam ? validate_buffer_id((void *)(intptr_t)wParam)
                           : editor_current_doc();
        int lang_type = (int)lParam;
        if (!d || !d->sci || lang_type < 0) return 0;
        const char *key = "";
        if (lang_type != 0) {
            key = langtype_to_key(lang_type);
            if (!key) return 0;              /* unmapped / L_USER */
        }
        extern void lexer_apply(GtkWidget *, const char *);
        lexer_apply(d->sci, key[0] ? key : NULL);
        g_free(d->language);
        d->language = g_strdup(key);
        if (d == editor_current_doc()) {
            extern void main_sync_language_menu(const char *);
            main_sync_language_menu(key);
        }
        plugin_notify_lang_changed(d);
        return 1;
    }
    case NPPM_GETBUFFERENCODING: {
        NppDoc *d = (NppDoc *)(intptr_t)wParam;
        if (!d) d = editor_current_doc();
        /* Return a numeric encoding hint: 0=UTF-8, 1=UTF-8 BOM, 2=UTF-16LE,
         * 3=UTF-16BE, 4=ANSI. Stub mapping. */
        if (d && d->encoding) {
            if (!strcmp(d->encoding, "UTF-8 BOM"))     return 1;
            if (!strcmp(d->encoding, "UTF-16 LE BOM")) return 2;
            if (!strcmp(d->encoding, "UTF-16 BE BOM")) return 3;
            if (!strcmp(d->encoding, "Windows-1252"))  return 4;
        }
        return 0;
    }
    case NPPM_SETBUFFERENCODING:
        return 0;  /* stub */
    case NPPM_GETBUFFERFORMAT: {
        /* EOL mode: 0=CRLF, 1=CR, 2=LF */
        NppDoc *d = (NppDoc *)(intptr_t)wParam;
        if (!d) d = editor_current_doc();
        if (!d) return 2;
        return (long)scintilla_send_message(SCINTILLA(d->sci), SCI_GETEOLMODE, 0, 0);
    }
    case NPPM_SETBUFFERFORMAT: {
        NppDoc *d = (NppDoc *)(intptr_t)wParam;
        if (!d) d = editor_current_doc();
        if (!d) return 0;
        scintilla_send_message(SCINTILLA(d->sci), SCI_SETEOLMODE, (uptr_t)lParam, 0);
        scintilla_send_message(SCINTILLA(d->sci), SCI_CONVERTEOLS, (uptr_t)lParam, 0);
        return 1;
    }

    /* UI visibility queries / setters — all stub-OK */
    case NPPM_HIDETABBAR:        return 1;
    case NPPM_ISTABBARHIDDEN:    return 0;
    /* GAP-170 — toolbar visibility (macOS 5c876f1). Backed by
     * g_prefs.show_toolbar — the same pref Preferences ▸ Toolbar ▸ Hide
     * drives, so plugin and user changes stay in sync and persist.
     * Returns the OLD visible state, matching NppBigSwitch. */
    case NPPM_HIDETOOLBAR: {
        gboolean was_visible = g_prefs.show_toolbar;
        gboolean hide = (lParam != 0);
        if (hide == was_visible) {          /* state actually changes */
            g_prefs.show_toolbar = !hide;
            main_chrome_update();
            prefs_save();
        }
        return was_visible;
    }
    case NPPM_ISTOOLBARHIDDEN:   return !g_prefs.show_toolbar;
    case NPPM_HIDESTATUSBAR:     return 1;
    case NPPM_ISSTATUSBARHIDDEN: return 0;
    /* Plugin-writable status-bar text. macOS b5b73b2 gives plugins one
     * dedicated middle field; every STATUSBAR_* id routes there so the
     * built-in left/right blocks can't be clobbered. */
    case NPPM_SETSTATUSBAR: {
        const char *text = (const char *)(intptr_t)lParam;
        statusbar_set_plugin_text(text);
        return 1;
    }
    case NPPM_HIDEMENU:          return 1;
    case NPPM_ISMENUHIDDEN:      return 0;
    case NPPM_SHOWDOCSWITCHER:   return 1;
    case NPPM_ISDOCSWITCHERSHOWN: return 0;

    case NPPM_GETLANGUAGEDESC: {
        /* wParam = L_* id, lParam = char * buf. Return generic display name. */
        char *buf = (char *)(intptr_t)lParam;
        if (!buf) return 0;
        snprintf(buf, 64, "%s", "Generic Language");
        return 1;
    }
    case NPPM_MAKECURRENTBUFFERDIRTY: {
        /* GAP-88i — was INVERTED: it sent SCI_SETSAVEPOINT, which marks
         * the buffer CLEAN. Windows canon: flag the buffer dirty (host
         * flag + tab/title/doclist refresh — Scintilla itself has no
         * "make modified" message). */
        NppDoc *d = editor_current_doc();
        if (!d) return 0;
        editor_mark_dirty(d);
        return 1;
    }
    case NPPM_GETSETTINGSONCLOUDPATH: {
        char *buf = (char *)(intptr_t)lParam;
        if (buf) buf[0] = '\0';  /* No cloud-settings feature on Linux. */
        return 0;
    }
    case NPPM_SETSMOOTHFONT:
    case NPPM_SETEDITORBORDEREDGE:
        return 1;  /* accept, no-op */
    case NPPM_MSGTOPLUGIN: {
        /* GAP-88e (macOS parity): wParam = dest module name (getName()),
         * lParam = struct CommunicationInfo *. Delivered synchronously;
         * the destination's messageProc return value is relayed. */
        const char *dest = (const char *)(intptr_t)wParam;
        if (!dest || !*dest || !lParam) return 0;
        for (int i = 0; i < s_n_plugins; i++) {
            if (strcmp(s_plugins[i].name, dest) != 0) continue;
            if (!s_plugins[i].message_proc) return 0;
            return s_plugins[i].message_proc(NPPM_MSGTOPLUGIN, 0, lParam);
        }
        return 0;
    }

    /* ENABLED 2026-05-14 — plugin.h renumbered to canonical Notepad++
     * offsets, so these handlers no longer collide with the existing ones. */
    /* ────────────────────────────────────────────────────────────── */
    /* Q-fix block: 20 macOS-parity NPPM_* handlers (plugin SDK gap).  */
    /* Mirrors NppPluginManager.mm dispatcher entries from the macOS  */
    /* port. Each lands the minimal behavior plugins expect — full    */
    /* fidelity comes incrementally as host features mature.           */
    /* ────────────────────────────────────────────────────────────── */

    /* Word under caret. lParam = char*, wParam = buf size. */
    case NPPM_GETCURRENTWORD: {
        char *out = (char *)(intptr_t)lParam; if (!out) return 0;
        NppDoc *doc = editor_current_doc();
        if (!doc) { out[0] = '\0'; return 0; }
        ScintillaObject *sci = SCINTILLA(doc->sci);
        sptr_t pos = scintilla_send_message(sci, SCI_GETCURRENTPOS, 0, 0);
        sptr_t s   = scintilla_send_message(sci, SCI_WORDSTARTPOSITION, (uptr_t)pos, TRUE);
        sptr_t e   = scintilla_send_message(sci, SCI_WORDENDPOSITION,   (uptr_t)pos, TRUE);
        sptr_t n   = e - s;
        if (n <= 0 || (unsigned long)n + 1 > wParam) { out[0] = '\0'; return 0; }
        struct Sci_TextRangeFull tr = {{s, e}, out};
        scintilla_send_message(sci, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
        return 1;
    }

    /* Current line text (no newline). lParam = char*, wParam = buf size. */
    case NPPM_GETCURRENTLINESTR: {
        char *out = (char *)(intptr_t)lParam; if (!out) return 0;
        NppDoc *doc = editor_current_doc();
        if (!doc) { out[0] = '\0'; return 0; }
        ScintillaObject *sci = SCINTILLA(doc->sci);
        sptr_t pos  = scintilla_send_message(sci, SCI_GETCURRENTPOS, 0, 0);
        sptr_t line = scintilla_send_message(sci, SCI_LINEFROMPOSITION, (uptr_t)pos, 0);
        sptr_t need = scintilla_send_message(sci, SCI_LINELENGTH, (uptr_t)line, 0);
        if ((unsigned long)need + 1 > wParam) { out[0] = '\0'; return 0; }
        scintilla_send_message(sci, SCI_GETLINE, (uptr_t)line, (sptr_t)out);
        out[need] = '\0';
        /* Strip trailing CR/LF for caller convenience. */
        while (need > 0 && (out[need-1] == '\n' || out[need-1] == '\r'))
            out[--need] = '\0';
        return 1;
    }

    /* Current tab index in the notebook. */
    case NPPM_GETCURRENTDOCINDEX: {
        (void)wParam; (void)lParam;
        return (long)editor_current_page();
    }

    /* Path → buffer id (we use the doc pointer as the id). */
    case NPPM_GETPOSFROMBUFFERID: {
        NppDoc *target = (NppDoc *)(intptr_t)wParam; if (!target) return -1;
        GtkWidget *nb = editor_get_notebook();
        int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
        for (int i = 0; i < n; i++)
            if (editor_doc_at(i) == target) return i;
        return -1;
    }

    /* Position → buffer id. wParam = tab index. */
    case NPPM_GETBUFFERIDFROMPOS: {
        NppDoc *d = editor_doc_at((int)wParam);
        return d ? (long)(intptr_t)d : 0;
    }

    /* File path under the caret (selection-as-path). Used by plugins to
     * open the file the user clicked. lParam = char* buf, wParam = size. */
    case NPPM_GETFILENAMEATCURSOR: {
        char *out = (char *)(intptr_t)lParam; if (!out) return 0;
        NppDoc *doc = editor_current_doc();
        if (!doc) { out[0] = '\0'; return 0; }
        ScintillaObject *sci = SCINTILLA(doc->sci);
        sptr_t ss = scintilla_send_message(sci, SCI_GETSELECTIONSTART, 0, 0);
        sptr_t se = scintilla_send_message(sci, SCI_GETSELECTIONEND, 0, 0);
        sptr_t pos = (ss == se)
            ? scintilla_send_message(sci, SCI_GETCURRENTPOS, 0, 0)
            : ss;
        sptr_t s = scintilla_send_message(sci, SCI_WORDSTARTPOSITION, (uptr_t)pos, TRUE);
        sptr_t e = scintilla_send_message(sci, SCI_WORDENDPOSITION,   (uptr_t)pos, TRUE);
        if (ss != se) { s = ss; e = se; }
        sptr_t n = e - s;
        if (n <= 0 || (unsigned long)n + 1 > wParam) { out[0] = '\0'; return 0; }
        struct Sci_TextRangeFull tr = {{s, e}, out};
        scintilla_send_message(sci, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
        return 1;
    }

    /* Path to the running Nextpad++ binary. */
    case NPPM_GETNPPFULLFILEPATH: {
        char *out = (char *)(intptr_t)lParam; if (!out) return 0;
        char buf[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n <= 0) { out[0] = '\0'; return 0; }
        buf[n] = '\0';
        if ((unsigned long)n + 1 > wParam) { out[0] = '\0'; return 0; }
        memcpy(out, buf, n + 1);
        return 1;
    }

    /* Editor default fg/bg colours, as BGR-int (Scintilla's COLORREF). */
    case NPPM_GETEDITORDEFAULTFOREGROUNDCOLOR: {
        NppDoc *doc = editor_current_doc();
        if (!doc) return 0x000000;
        return (long)scintilla_send_message(SCINTILLA(doc->sci),
            SCI_STYLEGETFORE, STYLE_DEFAULT, 0);
    }
    case NPPM_GETEDITORDEFAULTBACKGROUNDCOLOR: {
        NppDoc *doc = editor_current_doc();
        if (!doc) return 0xFFFFFF;
        return (long)scintilla_send_message(SCINTILLA(doc->sci),
            SCI_STYLEGETBACK, STYLE_DEFAULT, 0);
    }

    /* Dark-mode palette block. lParam = NppDarkMode::Colors* (5 BGR ints).
     * We hand back a sensible default palette derived from theme state. */
    case NPPM_GETDARKMODECOLORS: {
        unsigned *out = (unsigned *)(intptr_t)lParam; if (!out) return 0;
        gboolean dark = FALSE;
        GtkSettings *s = gtk_settings_get_default();
        if (s) g_object_get(s, "gtk-application-prefer-dark-theme", &dark, NULL);
        if (dark) {
            out[0] = 0x1E1E1E; out[1] = 0x2D2D2D; out[2] = 0xD4D4D4;
            out[3] = 0x404040; out[4] = 0x569CD6;
        } else {
            out[0] = 0xFFFFFF; out[1] = 0xF0F0F0; out[2] = 0x000000;
            out[3] = 0xC0C0C0; out[4] = 0x0000FF;
        }
        return 1;
    }

    /* Save the current file. */
    case NPPM_SAVECURRENTFILE: {
        (void)wParam; (void)lParam;
        return (long)editor_save();
    }
    case NPPM_SAVECURRENTFILEAS: {
        /* macOS variant takes wParam = use-copy flag, lParam = char* path.
         * On Linux we only honour the dialog form for now; the parametric
         * path-save variant would need a path-aware helper added to editor.h. */
        (void)wParam; (void)lParam;
        return (long)editor_save_as_dialog();
    }
    case NPPM_SAVESESSION: {
        /* macOS variant takes a session-config struct. We honour the
         * default-location save; arbitrary-path save lives at follow-up. */
        (void)wParam; (void)lParam;
        session_save();
        return 1;
    }

    /* Doc list (the side panel that lists open documents). */
    case NPPM_ISDOCLISTSHOWN: {
        return doclist_is_visible() ? 1 : 0;
    }
    case NPPM_SHOWDOCLIST: {
        doclist_set_visible(wParam ? TRUE : FALSE);
        return 1;
    }
    /* macOS uses SWITCHTOFILE with a file path. editor_open_path is
     * idempotent — if the path is already open, it focuses that tab. */
    case NPPM_SWITCHTOFILE: {
        const char *path = (const char *)(intptr_t)lParam;
        if (!path || !*path) return 0;
        return editor_open_path(path) ? 1 : 0;
    }
    /* Override the displayed name of an Untitled doc — stub:
     * label refresh helper lives in editor.c and isn't yet exported. */
    case NPPM_SETUNTITLEDNAME: {
        (void)wParam; (void)lParam;
        return 0;
    }

    /* Toggle a checkbox on a registered command id. The full
     * implementation requires the plugin loader to expose each FuncItem
     * as a GAction+GMenuItem so we can locate and toggle the check
     * attribute (matches macOS NppPluginManager.mm:991-1019, which
     * walks the NSMenu tree). The loader still calls _pFunc callbacks
     * directly, so no menu item exists today — accept the request as a
     * no-op until the loader insertion lands (tracked separately). */
    case NPPM_SETMENUITEMCHECK: {
        /* GAP-88b — wParam = FuncItem cmdID, lParam = checked. cmdID 0
         * guard (macOS): separators keep the default-zero id — without
         * it a buggy plugin would toggle an arbitrary item. Returns 0
         * like macOS (Windows returns void). */
        if ((int)wParam == 0) return 0;
        extern void main_plugin_menu_set_check(int cmd_id, gboolean on);
        main_plugin_menu_set_check((int)wParam, lParam != 0);
        return 0;
    }
    /* Open the Find-in-Files dialog. */
    case NPPM_LAUNCHFINDINFILESDLG: {
        (void)wParam;
        const char *initial_text = (const char *)(intptr_t)lParam;
        findinfiles_show(NULL, initial_text);
        return 1;
    }

    /* ── Windows-named docking surface (GAP-185, macOS ef91925) ────────
     * Purely additive: no in-tree Linux plugin ever sent these (they were
     * dead forwards); the NPPM_DMM_*PANEL surface is untouched. */
    case NPPM_DMMREGASDCKDLG: {
        /* wParam 0, lParam = tTbData* — may live on the caller's stack
         * (like SETPANELINFO), so everything is copied out here. Composes
         * the two Linux primitives (REGISTERPANEL + SETPANELINFO) and
         * stores the docking-mask hint. */
        (void)wParam;
        const tTbData *d = (const tTbData *)(intptr_t)lParam;
        if (!d || !d->hClient || !GTK_IS_WIDGET(d->hClient)) return 0;
        int idx = -1;   /* idempotency: same client widget → same handle */
        for (int i = 0; i < s_plugin_panel_count; i++)
            if (s_plugin_panels[i].panel_widget == d->hClient) {
                idx = i;
                break;
            }
        if (idx < 0) {
            long h = plugin_host_message(NPPM_DMM_REGISTERPANEL,
                                         (unsigned long)(uintptr_t)d->pszName,
                                         (long)(intptr_t)d->hClient);
            if (h <= 0) return 0;
            idx = (int)h - 1;
        }
        PluginPanel *p = &s_plugin_panels[idx];
        p->dock_mask     = d->uMask;
        p->has_mask      = TRUE;
        p->float_pending = (d->uMask & DWS_DF_FLOATING) != 0;
        if (d->pszModuleName && d->pszModuleName[0]) {
            NppPanelInfo info = { d->pszModuleName, d->dlgID };
            plugin_host_message(NPPM_DMM_SETPANELINFO,
                                (unsigned long)(idx + 1),
                                (long)(intptr_t)&info);
            if (!p->dock_name && !p->frame) {
                /* Stable frame name — module + dlgID identify the panel
                 * across sessions and plugin load order (the legacy
                 * plugin-panel-N key does not). Sanitised: panelstate
                 * tokens are space-separated name=side pairs. */
                char *nm = g_strdup_printf("dmm-%s-%d",
                                           d->pszModuleName, d->dlgID);
                for (char *c = nm; *c; c++)
                    if (*c == ' ' || *c == '=') *c = '-';
                p->dock_name = nm;
            }
        }
        return idx + 1;
    }
    case NPPM_DMMSHOW:
    case NPPM_DMMHIDE:
    case NPPM_DMMUPDATEDISPINFO: {
        /* Keyed by the client widget, as Windows keys by HWND (wParam 0,
         * lParam = the registered GtkWidget*). Back-compat: when lParam
         * matches no registered widget, a nonzero wParam is honoured as
         * a NPPM_DMM_REGISTERPANEL handle — the pre-1.1.1 forwarding
         * shape keeps working for out-of-tree callers. */
        void *target = (void *)(intptr_t)lParam;
        long handle = 0;
        for (int i = 0; i < s_plugin_panel_count; i++)
            if (target && s_plugin_panels[i].panel_widget == target) {
                handle = i + 1;
                break;
            }
        if (!handle && wParam >= 1 && (int)wParam <= s_plugin_panel_count)
            handle = (long)wParam;
        if (!handle) return 0;
        if (msg == NPPM_DMMSHOW)
            return plugin_host_message(NPPM_DMM_SHOWPANEL, handle, 0);
        if (msg == NPPM_DMMHIDE)
            return plugin_host_message(NPPM_DMM_HIDEPANEL, handle, 0);
        return 1;   /* NPPM_DMMUPDATEDISPINFO — accepted, currently a no-op */
    }
    case NPPM_DMMVIEWOTHERTAB:    return 1;  /* multi-view stub */
    case NPPM_DMMGETPLUGINHWNDBYNAME: {
        /* Stub: returning 0 means "no panel registered under that name".
         * The panel-by-name lookup helper isn't exposed yet. */
        (void)wParam;
        return 0;
    }

    /* Shortcut introspection. lParam = ShortcutKey*; wParam = cmd id. We
     * surface "no shortcut" for IDs we don't recognise. Plugins that need
     * the actual binding can read it from shortcuts.xml. */
    case NPPM_GETSHORTCUTBYCMDID: {
        struct { unsigned char modifiers; unsigned char key; } *sk =
            (void *)(intptr_t)lParam;
        if (sk) { sk->modifiers = 0; sk->key = 0; }
        return 0;
    }
    case NPPM_REMOVESHORTCUTBYCMDID:  return 1;

    /* Catalog scaffolding plugins may probe. */
    case NPPM_GETNBUSERLANG:          return (long)udl_count();
    case NPPM_ISAUTOINDENTON:         return g_prefs.auto_indent ? 1 : 0;
    case NPPM_GETTABCOLORID:          return -1;  /* tab colour API stub */
    case NPPM_GETTOOLBARICONSETCHOICE:return (long)g_prefs.toolbar_icon_scale;
    /* Stubs for the remaining canonical handlers. */
    case NPPM_DISABLEAUTOUPDATE:        return 1;
    case NPPM_DOCLISTDISABLEEXTCOLUMN:  return 1;
    case NPPM_DOCLISTDISABLEPATHCOLUMN: return 1;
    case NPPM_MODELESSDIALOG:           return 1;
    case NPPM_GETCURRENTCMDLINE: {
        char *out = (char *)(intptr_t)lParam; if (out) out[0] = '\0';
        return 0;
    }
    case NPPM_GETNATIVELANGFILENAME: {
        char *out = (char *)(intptr_t)lParam; if (out) out[0] = '\0';
        return 0;
    }
    case NPPM_GETCURRENTNATIVELANGENCODING: return 65001;  /* UTF-8 */
    case NPPM_GETWINDOWSVERSION:            return 0;       /* not Windows */
    case NPPM_ADDTOOLBARICON:
        return plugin_host_message(NPPM_ADDTOOLBARICON_FORDARKMODE,
                                   wParam, lParam);
    case NPPM_ENCODESCI:
    case NPPM_DECODESCI:                    return 1;
    case NPPM_CREATELEXER:                  return 0;       /* stub */
    case NPPM_GETEXTERNALLEXERAUTOINDENTMODE: return 0;
    case NPPM_SETEXTERNALLEXERAUTOINDENTMODE: return 1;
    case NPPM_ADDSCNMODIFIEDFLAGS:
        /* Windows canon: extend the SCN_MODIFIED forward mask — load-
         * bearing since GAP-88c added the modificationType filter. */
        s_extra_mod_flags |= (int)lParam;
        return 1;
    case NPPM_SETPLUGINSUBSCRIPTIONS: {
        /* GAP-88c — wParam = NPPPLUGIN_WANTS_* mask, lParam = module
         * name (getName()); macOS message shape. */
        const char *mod = (const char *)(intptr_t)lParam;
        if (!mod || !*mod) return 0;
        for (int i = 0; i < s_n_plugins; i++) {
            if (strcmp(s_plugins[i].name, mod) != 0) continue;
            s_plugins[i].wants_updateui =
                (wParam & NPPPLUGIN_WANTS_UPDATEUI) != 0;
            s_plugins[i].wants_painted =
                (wParam & NPPPLUGIN_WANTS_PAINTED) != 0;
            return 1;
        }
        return 0;
    }
    case NPPM_ALLOCATESUPPORTED:            return 1;

    default:
        return 0L;
    }
}

/* ── GAP-81 — plugin-panel persistence (panelstate.c glue) ─────────── */

/* A panel is "open" when its frame is visible in the dock or the frame
 * is popped out. p->visible is unreliable (the frame's × close hides
 * the wrapper without informing us) — trust the widget tree. */
/* The floating-registry name for a panel: the name its frame was
 * registered under — GAP-185 dmm-<module>-<dlgID> for Windows-named
 * registrations, plugin-panel-N otherwise. `buf` backs the legacy
 * fallback only. */
static const char *panel_registry_name(int idx, char *buf, size_t n)
{
    PluginPanel *p = &s_plugin_panels[idx];
    if (p->frame) {
        const char *nm = panel_frame_get_name(p->frame);
        if (nm) return nm;
    }
    if (p->dock_name) return p->dock_name;
    g_snprintf(buf, n, "plugin-panel-%d", idx + 1);
    return buf;
}

static gboolean panel_is_open_idx(int idx)
{
    PluginPanel *p = &s_plugin_panels[idx];
    if (!p->frame) return FALSE;
    char nbuf[32];
    if (floating_is_floating(panel_registry_name(idx, nbuf, sizeof nbuf)))
        return TRUE;
    return gtk_widget_get_visible(p->frame);
}

char *plugin_panels_save_tokens(void)
{
    GString *out = g_string_new(NULL);
    for (int i = 0; i < s_plugin_panel_count; i++) {
        PluginPanel *p = &s_plugin_panels[i];
        if (!p->module || !panel_is_open_idx(i)) continue;   /* undeclared → not saved */
        char nbuf[32];
        const char *name = panel_registry_name(i, nbuf, sizeof nbuf);
        /* Float geometry+pin ride inside the token: the floating registry
         * keys plugin panels by load-order-dependent plugin-panel-N, so
         * the stable FloatingPanels group can't carry them. */
        int fw = 0, fh = 0;
        gboolean fpin = TRUE;
        floating_get_state(name, &fw, &fh, &fpin);
        char *em = g_uri_escape_string(p->module, NULL, FALSE);
        char *ec = g_uri_escape_string(p->cmd_name ? p->cmd_name : "", NULL, FALSE);
        char *et = g_uri_escape_string(p->title ? p->title : "", NULL, FALSE);
        g_string_append_printf(out, "%splugin=%s,%d,%s,%s,%d,%dx%d,%d",
                               out->len ? " " : "", em, p->cmd_index, ec, et,
                               floating_is_floating(name) ? 1 : 0,
                               fw, fh, fpin ? 1 : 0);
        g_free(em); g_free(ec); g_free(et);
    }
    return g_string_free(out, FALSE);
}

/* Find the registered panel matching a saved token (title always;
 * module too when the record declares one). */
static int panel_find_by_identity(const char *module, const char *title)
{
    for (int i = 0; i < s_plugin_panel_count; i++) {
        PluginPanel *p = &s_plugin_panels[i];
        if (!p->title || !title || strcmp(p->title, title) != 0) continue;
        if (p->module && module &&
            g_ascii_strcasecmp(p->module, module) != 0) continue;
        return i;
    }
    return -1;
}

void plugin_panel_restore(const char *module, int cmd_index,
                          const char *cmd_name, const char *title,
                          gboolean popped, int float_w, int float_h,
                          gboolean float_pinned)
{
    if (!module || !*module || !title || !*title) return;

    /* Tier 1 — already open (the plugin restored it itself, e.g. from
     * its own config in NPPN_READY): no-op. */
    int idx = panel_find_by_identity(module, title);
    if (idx >= 0 && panel_is_open_idx(idx)) return;

    /* Tier 2 (macOS 167d794) — invoke the plugin's DECLARED command,
     * even when the panel is registered-but-hidden: opening through the
     * plugin's own code path keeps its internal state consistent
     * (visibility flags, lazy engine spin-up). Name match first, index
     * fallback; runtime ids are never trusted. */
    gboolean replayed = FALSE;
    for (int i = 0; i < s_n_plugins && !replayed; i++) {
        if (g_ascii_strcasecmp(s_plugins[i].name, module) != 0) continue;
        int fi = -1;
        if (cmd_name && *cmd_name) {
            for (int j = 0; j < s_plugins[i].n_funcs; j++)
                if (strcmp(s_plugins[i].funcs[j].itemName, cmd_name) == 0) {
                    fi = j;
                    break;
                }
        }
        if (fi < 0 && cmd_index >= 0 && cmd_index < s_plugins[i].n_funcs)
            fi = cmd_index;
        if (fi >= 0 && s_plugins[i].funcs[fi].pFunc) {
            s_plugins[i].funcs[fi].pFunc();
            replayed = TRUE;
        }
        break;
    }

    /* Tier 3 — last resort when the declared command no longer
     * resolves: a direct host-side show of the registered panel. */
    if (g_getenv("NPP_PANEL_DEBUG"))
        g_message("[panel] restore %s/%s replayed=%d idx=%d",
                  module, title, replayed, idx);
    if (!replayed) {
        if (idx < 0) return;                 /* nothing to show */
        plugin_host_message(NPPM_DMM_SHOWPANEL,
                            (unsigned long)(idx + 1), 0);
    }

    /* Float geometry + popped state (GAP-83 shape): the frame exists
     * after either path above (the command replay funnels through
     * SHOWPANEL). Seed size/pin under THIS session's registry name
     * before any pop, so both the restore pop and a later manual
     * pop-out use the remembered geometry. */
    idx = panel_find_by_identity(module, title);
    if (idx >= 0 && s_plugin_panels[idx].frame) {
        char nbuf[32];
        const char *name = panel_registry_name(idx, nbuf, sizeof nbuf);
        if (float_w > 0 && float_h > 0)
            floating_set_state(name, float_w, float_h, float_pinned);
        if (popped && !floating_is_floating(name)) floating_popout(name);
    }
}
