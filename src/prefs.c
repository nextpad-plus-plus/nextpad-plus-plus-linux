#include "prefs.h"
#include "theme.h"
#include "toolbar.h"
#include "fileassoc.h"
#include "gtk_compat.h"
#include "branding.h"
#include "backup.h"
#include "encoding.h"
#include "sci_messages.h"
#include "i18n.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>   /* gNppUseBoostRegex is a C++ `extern "C" bool` */
#include <glib/gstdio.h>

/* ------------------------------------------------------------------ */
/* EOL enum translation                                                */
/*                                                                     */
/* Scintilla:      SC_EOL_CRLF=0, SC_EOL_CR=1, SC_EOL_LF=2             */
/* macOS XML:      0=CRLF, 1=LF, 2=CR (kPrefEOLType)                   */
/*                                                                     */
/* `g_prefs.default_eol` is held internally in Scintilla form so it    */
/* can be passed unchanged to SCI_SETEOLMODE; the helpers below        */
/* translate at the config.xml I/O boundary so the file is             */
/* byte-identical to what macOS writes.                                */
/* ------------------------------------------------------------------ */
static int mac_eol_to_sc(int mac) {
    switch (mac) {
        case 0: return SC_EOL_CRLF;
        case 1: return SC_EOL_LF;
        case 2: return SC_EOL_CR;
        default: return SC_EOL_LF;   /* macOS default */
    }
}
static int sc_eol_to_mac(int sc) {
    switch (sc) {
        case SC_EOL_CRLF: return 0;
        case SC_EOL_LF:   return 1;
        case SC_EOL_CR:   return 2;
        default: return 1;
    }
}

/* P10 — persisted workspace roots loaded from config.xml's <Workspace>
 * group. Public via prefs_workspace_roots() so main.c can apply them
 * after the workspace widget is constructed. */
static GPtrArray *s_workspace_roots = NULL;

const char *const *prefs_workspace_roots(int *out_n) {
    if (!s_workspace_roots) { if (out_n) *out_n = 0; return NULL; }
    if (out_n) *out_n = (int)s_workspace_roots->len;
    return (const char *const *)s_workspace_roots->pdata;
}

void prefs_workspace_roots_set(const char *const *paths, int n) {
    if (s_workspace_roots) {
        for (guint i = 0; i < s_workspace_roots->len; i++)
            g_free(s_workspace_roots->pdata[i]);
        g_ptr_array_set_size(s_workspace_roots, 0);
    } else {
        s_workspace_roots = g_ptr_array_new();
    }
    for (int i = 0; i < n; i++)
        if (paths[i]) g_ptr_array_add(s_workspace_roots, g_strdup(paths[i]));
}

/* P14 — per-language indentation overrides. lang → TabOverride*. */
static GHashTable *s_tab_overrides = NULL;
static void ensure_tab_overrides(void) {
    if (!s_tab_overrides)
        s_tab_overrides = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);
}
const TabOverride *prefs_tab_override_for(const char *lang) {
    if (!s_tab_overrides || !lang) return NULL;
    return (const TabOverride *)g_hash_table_lookup(s_tab_overrides, lang);
}
void prefs_tab_override_set(const char *lang, int tab_size, gboolean use_tabs) {
    if (!lang) return;
    ensure_tab_overrides();
    TabOverride *o = g_new(TabOverride, 1);
    o->tab_size = tab_size;
    o->use_tabs = use_tabs;
    g_hash_table_insert(s_tab_overrides, g_strdup(lang), o);
}
void prefs_tab_override_clear(const char *lang) {
    if (!s_tab_overrides || !lang) return;
    g_hash_table_remove(s_tab_overrides, lang);
}
GList *prefs_tab_overrides_keys(void) {
    if (!s_tab_overrides) return NULL;
    return g_hash_table_get_keys(s_tab_overrides);
}

/* ------------------------------------------------------------------ */
/* Global prefs instance — initialised to defaults                    */
/* ------------------------------------------------------------------ */

NppPrefs g_prefs = {
    /* Indentation */
    .tab_width               = 4,
    .use_tabs                = TRUE,    /* Q-align: macOS default */
    .auto_indent             = AUTO_INDENT_ADVANCED,  /* macOS default — kPrefAutoIndent=@1 */
    .backspace_unindent      = FALSE,
    .column_sel_to_multi_edit= TRUE,   /* N++/macOS default */
    .toolbar_color_custom    = "#0078D4",
    .file_auto_detect        = TRUE,
    .file_update_silently    = FALSE,
    .clickable_link_enable   = TRUE,
    .clickable_link_no_underline = FALSE,
    .clickable_link_fullbox  = FALSE,
    .clickable_link_schemes  =
        "svn:// cvs:// git:// imap:// irc:// irc6:// ircs:// ldap:// ldaps:// news: "
        "telnet:// gopher:// ssh:// sftp:// smb:// skype: snmp:// spotify: steam:// "
        "sms: slack:// chrome:// bitcoin:",
    /* Editor */
    .highlight_current_line  = TRUE,
    .caret_width             = 1,
    .caret_blink_rate        = 500,     /* Q-align: macOS default */
    .scroll_beyond_last_line = FALSE,
    .word_wrap               = FALSE,
    .show_indent_guides      = TRUE,
    .cjk_wrap                = TRUE,    /* GAP-119 (macOS default ON) */
    .ai_parens               = FALSE,
    .ai_brackets             = FALSE,
    .ai_braces               = FALSE,
    .ai_quotes               = FALSE,
    .ai_dquotes              = FALSE,
    .ai_html                 = FALSE,
    .smart_highlight         = TRUE,
    .funclist_use_xml        = TRUE,    /* macOS default — kPrefFuncListUseXML=YES */
    .smart_hilite_case       = FALSE,
    .smart_hilite_word       = FALSE,   /* Q-align: macOS default */
    .virtual_space           = FALSE,
    .disable_text_drag_drop  = FALSE,
    .right_click_keeps_sel   = FALSE,   /* Q-align: macOS default */
    .font_quality            = 3,       /* Q-align: macOS LCD rendering */
    .date_time_reverse       = FALSE,
    .save_all_confirm        = TRUE,
    .mute_sounds             = FALSE,
    /* Margins */
    .show_line_numbers       = TRUE,
    .line_num_dyn_width      = TRUE,
    .show_bookmark_margin    = TRUE,
    .show_whitespace         = FALSE,
    .show_eol                = FALSE,
    .edge_mode               = EDGE_NONE,
    .edge_column             = 80,
    .fold_style              = FOLD_BOX_TREE,
    .padding_left            = 4,
    .padding_right           = 4,
    /* New Document */
    .default_eol             = 2,         /* SC_EOL_LF */
    .default_encoding        = "UTF-8",
    .default_language        = "",
    /* General */
    .show_full_path_in_title = FALSE,
    .show_status_bar         = TRUE,
    .copy_line_no_selection  = TRUE,
    .toolbar_icon_scale      = 3,    /* 100 % — matches macOS default */
    .show_toolbar            = TRUE, /* GAP-170 — Toolbar ▸ Hide off */
    .remember_session        = TRUE,
    .keep_absent_session     = FALSE,
    .panel_keep_state        = TRUE,
    .appearance              = APPEAR_AUTO,
    .theme_preset            = "Default",
    /* Auto-completion */
    .autocomplete_enabled    = TRUE,
    .autocomplete_min_chars  = 1,
    .ac_insert_tab           = TRUE,  /* GH #13 — Windows/macOS default */
    .ac_insert_enter         = TRUE,
    .ac_mode                 = 2,     /* Function and word (Windows dflt) */
    .ac_brief                = FALSE,
    .ac_ignore_numbers       = FALSE,
    .func_params_hint        = FALSE,   /* Q-align: macOS default */
    .spell_check             = FALSE,
    /* Searching */
    .fill_find_with_selection= TRUE,
    .mono_font_find          = FALSE,   /* Q-align: macOS default */
    .confirm_replace_all     = TRUE,
    .replace_and_stop        = FALSE,
    .use_boost_regex         = FALSE,
    .find_transp_enabled     = TRUE,
    .find_transp_always      = FALSE,
    .find_transp_alpha       = 50,
    .appearance_style        = 0,     /* Classic */
    .in_sel_threshold        = 1024,
    .search_engine_url       = "https://duckduckgo.com/?q=%s",
    .custom_browser          = "",
    .auto_check_updates      = TRUE,   /* GAP-107 (macOS default YES) */
    /* Delimiter */
    .delim_open              = "(",
    .delim_close             = ")",
    .delim_entire_doc        = FALSE,
    .word_chars              = "",
    .word_chars_use_default  = TRUE,
    /* Performance */
    .large_file_enabled            = TRUE,
    .large_file_size_mb            = 200,
    .large_file_suppress           = FALSE,
    .large_file_no_wrap            = TRUE,
    .large_file_allow_autocomplete = FALSE,
    .large_file_allow_smart_hilite = FALSE,
    .large_file_allow_brace_match  = FALSE,
    .large_file_allow_url_click    = FALSE,   /* Q-align: macOS default */
    /* Tab bar */
    .tab_close_button        = TRUE,
    .double_click_tab_close  = FALSE,
    .exit_on_close_last_tab  = FALSE,
    .tab_bar_wrap            = FALSE,
    .tab_max_label_width     = 200,
    .hide_tab_bar            = FALSE,
    .line_spacing10          = 10,
    .scroll_wheel_gain       = 1,
    .plugin_split_routing    = TRUE,
    .doclist_show_ext        = TRUE,
    .doclist_show_path       = TRUE,
    /* Backup */
    .backup_enabled          = TRUE,
    .backup_interval_secs    = 60,
    .sr_word_wrap            = FALSE,
    .sr_purge                = FALSE,
};

/* ------------------------------------------------------------------ */
/* config.xml — macOS-compatible <GUIConfig> schema.                  */
/*                                                                    */
/* Matches notepad-plus-plus-macos/src/MainWindowController.mm        */
/* writeConfigXML()/readConfigXML() exactly so configs round-trip     */
/* between platforms.                                                 */
/* ------------------------------------------------------------------ */

#include "paths.h"

static inline gboolean is_yes(const char *v) {
    return v && (g_ascii_strcasecmp(v, "yes") == 0 ||
                 g_ascii_strcasecmp(v, "true") == 0 ||
                 strcmp(v, "1") == 0);
}
static inline gboolean is_show(const char *v) {
    return v && (g_ascii_strcasecmp(v, "show") == 0 ||
                 g_ascii_strcasecmp(v, "yes")  == 0 ||
                 strcmp(v, "1") == 0);
}
static inline const char *b2yn(gboolean b) { return b ? "yes" : "no"; }
static inline const char *b2sh(gboolean b) { return b ? "show" : "hide"; }

/* Encoding int <-> display string mapping (matches macOS port). */
static int encoding_str_to_int(const char *s) {
    if (!s || !*s) return 0;
    if (g_ascii_strcasecmp(s, "UTF-8") == 0) return 0;
    if (g_ascii_strcasecmp(s, "ISO-8859-1") == 0 || g_ascii_strcasecmp(s, "Latin-1") == 0) return 1;
    return 0;
}
static const char *encoding_int_to_str(int n) {
    return (n == 1) ? "ISO-8859-1" : "UTF-8";
}

/* Fold-style names matching Windows NPP. */
static int fold_str_to_int(const char *s) {
    if (!s) return 0;
    if (!g_ascii_strcasecmp(s, "circle")) return 1;
    if (!g_ascii_strcasecmp(s, "arrow"))  return 2;
    if (!g_ascii_strcasecmp(s, "simple")) return 3;
    if (!g_ascii_strcasecmp(s, "none"))   return 4;
    return 0; /* "box" / default */
}
static const char *fold_int_to_str(int n) {
    static const char *names[] = { "box", "circle", "arrow", "simple", "none" };
    return (n >= 0 && n < 5) ? names[n] : "box";
}

/* ── XML parser state ─────────────────────────────────────────────── */

typedef struct {
    char     group[64];   /* name="..." of currently-open <GUIConfig> */
    GString *text;        /* accumulated text content of the element */
} ParseState;

/* GAP-141 — Find-window search histories (macOS kHistory* arrays). */
static GPtrArray *s_hist[PREFS_HIST_N];

GPtrArray *prefs_history(PrefsHistKind kind)
{
    if (kind < 0 || kind >= PREFS_HIST_N) kind = PREFS_HIST_FIND;
    if (!s_hist[kind])
        s_hist[kind] = g_ptr_array_new_with_free_func(g_free);
    return s_hist[kind];
}

void prefs_history_add(PrefsHistKind kind, const char *text)
{
    if (!text || !*text) return;
    GPtrArray *h = prefs_history(kind);
    /* Dedupe (case-sensitive, like NSArray removeObject:), prepend,
     * cap at 20 — macOS _addToHistory verbatim. */
    for (guint i = 0; i < h->len; i++) {
        if (strcmp((const char *)g_ptr_array_index(h, i), text) == 0) {
            g_ptr_array_remove_index(h, i);
            break;
        }
    }
    g_ptr_array_insert(h, 0, g_strdup(text));
    while (h->len > 20) g_ptr_array_remove_index(h, h->len - 1);
    prefs_save();
}

static void apply_attr(const char *group, const char *attr, const char *val)
{
    /* Bail on null/empty input. */
    if (!group || !attr || !val) return;

    if (!strcmp(group, "TabBar")) {
        if      (!strcmp(attr, "closeButton"))        g_prefs.tab_close_button       = is_yes(val);
        else if (!strcmp(attr, "doubleClick2Close"))  g_prefs.double_click_tab_close = is_yes(val);
        else if (!strcmp(attr, "exitOnCloseLastTab")) g_prefs.exit_on_close_last_tab = is_yes(val);
        else if (!strcmp(attr, "multiLine"))          g_prefs.tab_bar_wrap           = is_yes(val);
        else if (!strcmp(attr, "followZoom"))         g_prefs.tab_follow_zoom        = is_yes(val);
        else if (!strcmp(attr, "tabCompactLabelLen")) g_prefs.tab_max_label_width    = atoi(val);
        else if (!strcmp(attr, "hide"))               g_prefs.hide_tab_bar           = is_yes(val);
    }
    else if (!strcmp(group, "LineSpacing")) {
        if (!strcmp(attr, "value")) {
            g_prefs.line_spacing10 = atoi(val);
            if (g_prefs.line_spacing10 < 10 || g_prefs.line_spacing10 > 15)
                g_prefs.line_spacing10 = 10;
        }
    }
    else if (!strcmp(group, "DocList")) {
        if      (!strcmp(attr, "showExt"))  g_prefs.doclist_show_ext  = is_yes(val);
        else if (!strcmp(attr, "showPath")) g_prefs.doclist_show_path = is_yes(val);
    }
    else if (!strcmp(group, "TabSetting")) {
        if      (!strcmp(attr, "replaceBySpace"))     g_prefs.use_tabs               = !is_yes(val);
        else if (!strcmp(attr, "size"))               g_prefs.tab_width              = atoi(val);
    }
    else if (!strcmp(group, "Caret")) {
        if      (!strcmp(attr, "width"))              g_prefs.caret_width            = atoi(val);
        else if (!strcmp(attr, "blinkRate"))          g_prefs.caret_blink_rate       = atoi(val);
    }
    else if (!strcmp(group, "titleBar")) {
        /* macOS stores `short="yes"` when path is NOT full. Invert. */
        if (!strcmp(attr, "short"))                   g_prefs.show_full_path_in_title = !is_yes(val);
    }
    else if (!strcmp(group, "insertDateTime")) {
        if (!strcmp(attr, "reverseDefaultOrder"))     g_prefs.date_time_reverse      = is_yes(val);
    }
    else if (!strcmp(group, "auto-completion")) {
        if      (!strcmp(attr, "autoCAction")) {
            /* Windows encoding: 0 none, 1 function, 2 word, 3 both. */
            int v = atoi(val);
            g_prefs.autocomplete_enabled = (v != 0);
            if (v >= 1 && v <= 3) g_prefs.ac_mode = v - 1;
        }
        else if (!strcmp(attr, "triggerFromNbChar"))  g_prefs.autocomplete_min_chars = atoi(val);
        else if (!strcmp(attr, "funcParams"))         g_prefs.func_params_hint       = is_yes(val);
        else if (!strcmp(attr, "briefList"))          g_prefs.ac_brief               = is_yes(val);
        else if (!strcmp(attr, "ignoreNumbers"))      g_prefs.ac_ignore_numbers      = is_yes(val);
        else if (!strcmp(attr, "insertSelectedItemUseTAB"))
            g_prefs.ac_insert_tab   = is_yes(val);
        else if (!strcmp(attr, "insertSelectedItemUseENTER"))
            g_prefs.ac_insert_enter = is_yes(val);
    }
    else if (!strcmp(group, "auto-insert")) {
        if      (!strcmp(attr, "parentheses"))   g_prefs.ai_parens   = is_yes(val);
        else if (!strcmp(attr, "brackets"))      g_prefs.ai_brackets = is_yes(val);
        else if (!strcmp(attr, "curlyBrackets")) g_prefs.ai_braces   = is_yes(val);
        else if (!strcmp(attr, "quotes"))        g_prefs.ai_quotes   = is_yes(val);
        else if (!strcmp(attr, "doubleQuotes"))  g_prefs.ai_dquotes  = is_yes(val);
        else if (!strcmp(attr, "htmlXmlTag"))    g_prefs.ai_html     = is_yes(val);
    }
    else if (!strcmp(group, "SmartHighLight")) {
        if      (!strcmp(attr, "matchCase"))          g_prefs.smart_hilite_case      = is_yes(val);
        else if (!strcmp(attr, "wholeWordOnly"))      g_prefs.smart_hilite_word      = is_yes(val);
    }
    else if (!strncmp(group, "FindHistory", 11)) {   /* GAP-141 */
        /* Attrs are e0..e19 in newest-first order; GMarkup delivers them
         * in document order, so a plain append reconstructs the list. */
        static const char *kinds[PREFS_HIST_N] =
            { "Find", "Replace", "Filter", "Dir" };
        if (attr[0] == 'e') {
            for (int k = 0; k < PREFS_HIST_N; k++) {
                if (!strcmp(group + 11, kinds[k])) {
                    GPtrArray *h = prefs_history((PrefsHistKind)k);
                    if (h->len < 20) g_ptr_array_add(h, g_strdup(val));
                    break;
                }
            }
        }
    }
    else if (!strcmp(group, "SearchResults")) {   /* GAP-143 */
        if      (!strcmp(attr, "wordWrap"))  g_prefs.sr_word_wrap = is_yes(val);
        else if (!strcmp(attr, "purge"))     g_prefs.sr_purge     = is_yes(val);
    }
    else if (!strcmp(group, "Searching")) {
        if      (!strcmp(attr, "monospacedFontFindDlg"))         g_prefs.mono_font_find         = is_yes(val);
        else if (!strcmp(attr, "fillFindFieldWithSelected"))     g_prefs.fill_find_with_selection = is_yes(val);
        else if (!strcmp(attr, "confirmReplaceInAllOpenDocs"))   g_prefs.confirm_replace_all    = is_yes(val);
        else if (!strcmp(attr, "replaceStopsWithoutFindingNext"))g_prefs.replace_and_stop       = is_yes(val);
        else if (!strcmp(attr, "useBoostRegex"))                 g_prefs.use_boost_regex        = is_yes(val);
        else if (!strcmp(attr, "inSelectionAutocheckThreshold")) g_prefs.in_sel_threshold       = atoi(val);
    }
    else if (!strcmp(group, "FindWindowTransparency")) {   /* GAP-53 */
        if      (!strcmp(attr, "enabled")) g_prefs.find_transp_enabled = is_yes(val);
        else if (!strcmp(attr, "always"))  g_prefs.find_transp_always  = is_yes(val);
        else if (!strcmp(attr, "alpha"))   g_prefs.find_transp_alpha   = CLAMP(atoi(val), 20, 90);
    }
    else if (!strcmp(group, "ClickableLink")) {            /* GAP-37 */
        if      (!strcmp(attr, "enable"))      g_prefs.clickable_link_enable = is_yes(val);
        else if (!strcmp(attr, "noUnderline")) g_prefs.clickable_link_no_underline = is_yes(val);
        else if (!strcmp(attr, "fullBox"))     g_prefs.clickable_link_fullbox = is_yes(val);
        else if (!strcmp(attr, "schemes"))
            strncpy(g_prefs.clickable_link_schemes, val,
                    sizeof(g_prefs.clickable_link_schemes) - 1);
    }
    else if (!strcmp(group, "ToolbarColor")) {             /* GAP-46/47 */
        if      (!strcmp(attr, "mode"))    g_prefs.toolbar_color_mode   = CLAMP(atoi(val), 0, 2);
        else if (!strcmp(attr, "choice"))  g_prefs.toolbar_color_choice = CLAMP(atoi(val), 0, 8);
        else if (!strcmp(attr, "custom"))
            g_strlcpy(g_prefs.toolbar_color_custom, val,
                      sizeof(g_prefs.toolbar_color_custom));
        else if (!strcmp(attr, "plugins"))  g_prefs.toolbar_color_plugins = is_yes(val);
        else if (!strcmp(attr, "standard")) g_prefs.toolbar_standard_icons = is_yes(val);
    }
    else if (!strcmp(group, "globalOverride")) {           /* GAP-43 */
        if      (!strcmp(attr, "fg"))        g_prefs.gov_fg        = is_yes(val);
        else if (!strcmp(attr, "bg"))        g_prefs.gov_bg        = is_yes(val);
        else if (!strcmp(attr, "font"))      g_prefs.gov_font      = is_yes(val);
        else if (!strcmp(attr, "fontSize"))  g_prefs.gov_font_size = is_yes(val);
        else if (!strcmp(attr, "bold"))      g_prefs.gov_bold      = is_yes(val);
        else if (!strcmp(attr, "italic"))    g_prefs.gov_italic    = is_yes(val);
        else if (!strcmp(attr, "underline")) g_prefs.gov_underline = is_yes(val);
    }
    else if (!strcmp(group, "AppearanceStyle")) {          /* GAP-70 */
        if (!strcmp(attr, "style"))
            g_prefs.appearance_style = (g_ascii_strcasecmp(val, "modern") == 0);
    }
    /* DarkMode is handled in a single-pass block in xml_start to avoid
     * attribute-order dependency — see below. Only theme="…" is per-attr. */
    else if (!strcmp(group, "DarkMode")) {
        if (!strcmp(attr, "theme")) {
            strncpy(g_prefs.theme_preset, val, sizeof(g_prefs.theme_preset) - 1);
            g_prefs.theme_preset[sizeof(g_prefs.theme_preset) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "Localization")) {
        if (!strcmp(attr, "language")) {
            /* Legacy/phantom value: the Windows translation TEMPLATE was
             * selectable in the picker until the build_lang_list skip —
             * anyone who picked it carries this stem in config. Normalize
             * to plain English (macOS NppLocalizer.mm:189-190 parity). */
            if (!strcmp(val, "english_customizable")) val = "english";
            strncpy(g_prefs.ui_language, val, sizeof(g_prefs.ui_language) - 1);
            g_prefs.ui_language[sizeof(g_prefs.ui_language) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "MISC")) {
        if      (!strcmp(attr, "muteSounds"))         g_prefs.mute_sounds            = is_yes(val);
        else if (!strcmp(attr, "disableTextDragDrop"))g_prefs.disable_text_drag_drop = is_yes(val);
        else if (!strcmp(attr, "spellCheck"))         g_prefs.spell_check            = is_yes(val);
        else if (!strcmp(attr, "panelKeepState"))     g_prefs.panel_keep_state       = is_yes(val);
        else if (!strcmp(attr, "funcListUseXML"))     g_prefs.funclist_use_xml       = is_yes(val);
        else if (!strcmp(attr, "fileStatusAutoDetection"))  g_prefs.file_auto_detect     = is_yes(val);
        else if (!strcmp(attr, "fileStatusUpdateSilently")) g_prefs.file_update_silently = is_yes(val);
        else if (!strcmp(attr, "pluginSplitViewRouting"))
            g_prefs.plugin_split_routing = is_yes(val);
        else if (!strcmp(attr, "scrollSpeedGain")) {
            /* GAP-159 — macOS kPrefScrollSpeedGain ("3" for 3x). Only
             * the six offered gains are accepted. */
            int gv = atoi(val);
            g_prefs.scroll_wheel_gain =
                (gv == 2 || gv == 3 || gv == 5 || gv == 8 || gv == 10)
                    ? gv : 1;
        }
    }
    else if (!strcmp(group, "NewDocDefaultSettings")) {
        if      (!strcmp(attr, "format"))             g_prefs.default_eol            = mac_eol_to_sc(atoi(val));
        else if (!strcmp(attr, "encoding")) {
            const char *enc = encoding_int_to_str(atoi(val));
            strncpy(g_prefs.default_encoding, enc, sizeof(g_prefs.default_encoding) - 1);
            g_prefs.default_encoding[sizeof(g_prefs.default_encoding) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "Backup")) {
        if      (!strcmp(attr, "action"))             g_prefs.backup_enabled         = (atoi(val) != 0);
        else if (!strcmp(attr, "snapshotBackupTiming"))g_prefs.backup_interval_secs  = atoi(val) / 1000;
        else if (!strcmp(attr, "dir")) {
            strncpy(g_prefs.backup_custom_dir, val,
                    sizeof(g_prefs.backup_custom_dir) - 1);
            g_prefs.backup_custom_dir[sizeof(g_prefs.backup_custom_dir) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "ScintillaPrimaryView")) {
        if      (!strcmp(attr, "lineNumberMargin"))   g_prefs.show_line_numbers      = is_show(val);
        else if (!strcmp(attr, "lineNumberDynamicWidth")) g_prefs.line_num_dyn_width = is_yes(val);
        else if (!strcmp(attr, "bookMarkMargin"))     g_prefs.show_bookmark_margin   = is_show(val);
        else if (!strcmp(attr, "folderMarkStyle"))    g_prefs.fold_style             = fold_str_to_int(val);
        else if (!strcmp(attr, "virtualSpace"))       g_prefs.virtual_space          = is_yes(val);
        /* GAP-165 — Notepad++'s own attribute names (Wrap / indentGuideLine)
         * so a config.xml stays readable across the ports. */
        else if (!strcmp(attr, "Wrap"))               g_prefs.word_wrap              = is_yes(val);
        else if (!strcmp(attr, "indentGuideLine"))    g_prefs.show_indent_guides     = is_show(val);
        else if (!strcmp(attr, "scrollBeyondLastLine"))g_prefs.scroll_beyond_last_line = is_yes(val);
        else if (!strcmp(attr, "cjkFriendlyWrap"))    g_prefs.cjk_wrap               = is_yes(val);
        else if (!strcmp(attr, "rightClickKeepsSelection")) g_prefs.right_click_keeps_sel = is_yes(val);
        else if (!strcmp(attr, "lineCopyCutWithoutSelection")) g_prefs.copy_line_no_selection = is_yes(val);
        else if (!strcmp(attr, "currentLineIndicator"))g_prefs.highlight_current_line= (atoi(val) != 0);
        else if (!strcmp(attr, "whiteSpaceShow"))     g_prefs.show_whitespace        = is_show(val);
        else if (!strcmp(attr, "eolShow"))            g_prefs.show_eol               = is_show(val);
        else if (!strcmp(attr, "eolMode"))            g_prefs.default_eol            = mac_eol_to_sc(atoi(val));
        else if (!strcmp(attr, "zoom"))               g_prefs.zoom_level             = atoi(val);
        else if (!strcmp(attr, "smoothFont"))         g_prefs.font_quality           = atoi(val);
        else if (!strcmp(attr, "paddingLeft"))        g_prefs.padding_left           = atoi(val);
        else if (!strcmp(attr, "paddingRight"))       g_prefs.padding_right          = atoi(val);
        else if (!strcmp(attr, "edgeMultiColumnPos")) g_prefs.edge_column            = (*val) ? atoi(val) : 0;
        else if (!strcmp(attr, "lineHeightMultiplier")) {
            /* GAP-161 — the macOS schema for line spacing (MWC:507:
             * lineHeightMultiplier="1.2"). Written by both ports now;
             * the legacy Linux <LineSpacing value="12"> group is still
             * read for old configs (last parsed wins — both are kept in
             * sync by the writer, so order never matters). */
            double m = g_ascii_strtod(val, NULL);
            if (m > 0) {
                int v10 = (int)(m * 10.0 + 0.5);
                if (v10 >= 10 && v10 <= 15) g_prefs.line_spacing10 = v10;
            }
        }
        else if (!strcmp(attr, "isEdgeBgMode")) {
            /* Final edge_mode decided in finalise step — store bg flag for now. */
            if (is_yes(val)) g_prefs.edge_mode = EDGE_BACKGROUND;
        }
        /* Linux-only attr (macOS doesn't write it). Lets us preserve the
         * OFF/LINE distinction that macOS loses in its save format. */
        else if (!strcmp(attr, "edgeMode"))           g_prefs.edge_mode              = atoi(val);
    }
    /* Linux-port additions — no equivalent in macOS schema today. */
    else if (!strcmp(group, "DelimiterSelection")) {
        if      (!strcmp(attr, "openSymbol")) {
            strncpy(g_prefs.delim_open, val, sizeof(g_prefs.delim_open) - 1);
            g_prefs.delim_open[sizeof(g_prefs.delim_open) - 1] = '\0';
        }
        else if (!strcmp(attr, "closeSymbol")) {
            strncpy(g_prefs.delim_close, val, sizeof(g_prefs.delim_close) - 1);
            g_prefs.delim_close[sizeof(g_prefs.delim_close) - 1] = '\0';
        }
        else if (!strcmp(attr, "entireDoc"))          g_prefs.delim_entire_doc       = is_yes(val);
    }
    else if (!strcmp(group, "WordCharsList")) {
        if      (!strcmp(attr, "useDefault"))         g_prefs.word_chars_use_default = is_yes(val);
        else if (!strcmp(attr, "addedChars")) {
            strncpy(g_prefs.word_chars, val, sizeof(g_prefs.word_chars) - 1);
            g_prefs.word_chars[sizeof(g_prefs.word_chars) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "LargeFileRestriction")) {
        if      (!strcmp(attr, "enabled"))            g_prefs.large_file_enabled     = is_yes(val);
        else if (!strcmp(attr, "fileSizeMB"))         g_prefs.large_file_size_mb     = atoi(val);
        else if (!strcmp(attr, "suppress2GB"))        g_prefs.large_file_suppress    = is_yes(val);
        else if (!strcmp(attr, "deactivateWrap"))     g_prefs.large_file_no_wrap     = is_yes(val);
        else if (!strcmp(attr, "allowAutoComplete"))  g_prefs.large_file_allow_autocomplete = is_yes(val);
        else if (!strcmp(attr, "allowSmartHilite"))   g_prefs.large_file_allow_smart_hilite = is_yes(val);
        else if (!strcmp(attr, "allowBraceMatch"))    g_prefs.large_file_allow_brace_match  = is_yes(val);
        else if (!strcmp(attr, "allowURLClick"))      g_prefs.large_file_allow_url_click    = is_yes(val);
    }
    else if (!strcmp(group, "NppToolbar")) {
        if      (!strcmp(attr, "iconSetSize"))        g_prefs.toolbar_icon_scale     = atoi(val);
        else if (!strcmp(attr, "hide"))               g_prefs.show_toolbar           = !is_yes(val);   /* GAP-170 */
    }
    else if (!strcmp(group, "SearchEngine")) {
        if      (!strcmp(attr, "url")) {
            strncpy(g_prefs.search_engine_url, val, sizeof(g_prefs.search_engine_url) - 1);
            g_prefs.search_engine_url[sizeof(g_prefs.search_engine_url) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "CustomBrowser")) {
        if (!strcmp(attr, "command")) {
            strncpy(g_prefs.custom_browser, val, sizeof(g_prefs.custom_browser) - 1);
            g_prefs.custom_browser[sizeof(g_prefs.custom_browser) - 1] = '\0';
        }
    }
    else if (!strcmp(group, "UpdateAutoCheck")) {          /* GAP-107 */
        if (!strcmp(attr, "name2")) g_prefs.auto_check_updates = is_show(val);
    }
    else if (!strcmp(group, "FileAssoc")) {                /* GAP-128 */
        if (!strcmp(attr, "customExts")) {
            strncpy(g_prefs.fileassoc_custom_exts, val,
                    sizeof(g_prefs.fileassoc_custom_exts) - 1);
            g_prefs.fileassoc_custom_exts[sizeof(g_prefs.fileassoc_custom_exts) - 1] = '\0';
        }
        else if (!strcmp(attr, "prevHandlers")) {
            strncpy(g_prefs.fileassoc_prev, val,
                    sizeof(g_prefs.fileassoc_prev) - 1);
            g_prefs.fileassoc_prev[sizeof(g_prefs.fileassoc_prev) - 1] = '\0';
        }
    }
}

static void apply_text(const char *group, const char *text) {
    if (!group || !text) return;
    /* trimmed copy */
    gchar *t = g_strstrip(g_strdup(text));
    if (!*t) { g_free(t); return; }

    if      (!strcmp(group, "StatusBar"))                    g_prefs.show_status_bar    = is_show(t);
    else if (!strcmp(group, "MaintainIndent"))               g_prefs.auto_indent        = atoi(t);
    else if (!strcmp(group, "BackspaceUnindent"))            g_prefs.backspace_unindent = is_yes(t);
    else if (!strcmp(group, "ColumnSel2MultiEdit"))          g_prefs.column_sel_to_multi_edit = is_yes(t);
    else if (!strcmp(group, "RememberLastSession"))          g_prefs.remember_session   = is_yes(t);
    else if (!strcmp(group, "KeepSessionAbsentFileEntries")) g_prefs.keep_absent_session= is_yes(t);
    else if (!strcmp(group, "SaveAllConfirm"))               g_prefs.save_all_confirm   = is_yes(t);
    else if (!strcmp(group, "SmartHighLight"))               g_prefs.smart_highlight    = is_yes(t);
    else if (!strcmp(group, "OpenSidePanels")) {
        g_strlcpy(g_prefs.open_side_panels, t,
                  sizeof(g_prefs.open_side_panels));
    }
    else if (!strcmp(group, "PanelZoom")) {
        /* GAP-162 — macOS persists PanelZoom_<Name> per panel. */
        g_strlcpy(g_prefs.panel_zoom, t, sizeof(g_prefs.panel_zoom));
    }
    else if (!strcmp(group, "SidePanelWidths")) {
        g_strlcpy(g_prefs.side_panel_widths, t,
                  sizeof(g_prefs.side_panel_widths));
    }
    else if (!strcmp(group, "FloatingPanels")) {
        g_strlcpy(g_prefs.floating_panels, t,
                  sizeof(g_prefs.floating_panels));
    }
    else if (!strcmp(group, "PanelDockSides")) {           /* GAP-123 */
        g_strlcpy(g_prefs.panel_dock_sides, t,
                  sizeof(g_prefs.panel_dock_sides));
    }
    else if (!strcmp(group, "PanelDockHeights")) {         /* GAP-184 */
        g_strlcpy(g_prefs.panel_dock_heights, t,
                  sizeof(g_prefs.panel_dock_heights));
    }
    else if (!strcmp(group, "NewDocDefaultLanguage")) {
        strncpy(g_prefs.default_language, t, sizeof(g_prefs.default_language) - 1);
        g_prefs.default_language[sizeof(g_prefs.default_language) - 1] = '\0';
    }
    g_free(t);
}

static void xml_start(GMarkupParseContext *ctx, const gchar *el,
                      const gchar **names, const gchar **vals,
                      gpointer ud, GError **err)
{
    (void)ctx; (void)err;
    ParseState *st = ud;
    /* P10 — Workspace group contains nested <Root path="..."/>. */
    if (st->group[0] && strcmp(st->group, "Workspace") == 0 &&
        strcmp(el, "Root") == 0) {
        if (!s_workspace_roots) s_workspace_roots = g_ptr_array_new();
        for (int i = 0; names[i]; i++) {
            if (!strcmp(names[i], "path")) {
                g_ptr_array_add(s_workspace_roots, g_strdup(vals[i]));
                break;
            }
        }
        return;
    }
    /* P14 — TabCustom contains nested <Language name= tabSize= useTabs=>. */
    if (st->group[0] && strcmp(st->group, "TabCustom") == 0 &&
        strcmp(el, "Language") == 0) {
        const char *lang = NULL;
        int   tab_size  = 4;
        int   use_tabs  = 0;
        for (int i = 0; names[i]; i++) {
            if      (!strcmp(names[i], "name"))    lang     = vals[i];
            else if (!strcmp(names[i], "tabSize")) tab_size = atoi(vals[i]);
            else if (!strcmp(names[i], "useTabs")) use_tabs = is_yes(vals[i]);
        }
        if (lang) prefs_tab_override_set(lang, tab_size, use_tabs);
        return;
    }
    /* <UserDefinePair open="NN" close="NN"/> — children of the
     * auto-insert GUIConfig (Windows matchedPairConf schema; ASCII
     * codes 0-127). Keep st->group: siblings may follow. */
    if (strcmp(el, "UserDefinePair") == 0) {
        if (strcmp(st->group, "auto-insert") == 0) {
            int open = -1, close = -1;
            for (int i = 0; names[i]; i++) {
                if      (!strcmp(names[i], "open"))  open  = atoi(vals[i]);
                else if (!strcmp(names[i], "close")) close = atoi(vals[i]);
            }
            if (open > 0 && open < 128 && close > 0 && close < 128) {
                for (int i = 0; i < 3; i++) {
                    if (g_prefs.ai_user_open[i]) continue;
                    g_prefs.ai_user_open[i]  = (char)open;
                    g_prefs.ai_user_close[i] = (char)close;
                    break;
                }
            }
        }
        return;
    }
    if (strcmp(el, "GUIConfig") != 0) { st->group[0] = '\0'; return; }

    const char *name = NULL;
    for (int i = 0; names[i]; i++) {
        if (!strcmp(names[i], "name")) { name = vals[i]; break; }
    }
    if (!name) return;
    g_strlcpy(st->group, name, sizeof(st->group));
    g_string_truncate(st->text, 0);

    /* User pairs are appended by <UserDefinePair> children — clear the
     * slots when their parent GUIConfig (re)opens so a reload cannot
     * duplicate them. */
    if (!strcmp(name, "auto-insert")) {
        memset(g_prefs.ai_user_open,  0, sizeof(g_prefs.ai_user_open));
        memset(g_prefs.ai_user_close, 0, sizeof(g_prefs.ai_user_close));
    }

    /* DarkMode needs a 2-pass over attrs since enable + darkModeAuto
     * together determine appearance and they can arrive in any order. */
    if (!strcmp(name, "DarkMode")) {
        int enable_yes = -1, auto_yes = -1;
        for (int i = 0; names[i]; i++) {
            if      (!strcmp(names[i], "enable"))       enable_yes = is_yes(vals[i]) ? 1 : 0;
            else if (!strcmp(names[i], "darkModeAuto")) auto_yes   = is_yes(vals[i]) ? 1 : 0;
        }
        if      (auto_yes   == 1) g_prefs.appearance = APPEAR_AUTO;
        else if (enable_yes == 1) g_prefs.appearance = APPEAR_DARK;
        else if (enable_yes == 0) g_prefs.appearance = APPEAR_LIGHT;
    }

    /* Apply each non-`name` attribute immediately (generic path). */
    for (int i = 0; names[i]; i++) {
        if (strcmp(names[i], "name") != 0)
            apply_attr(st->group, names[i], vals[i]);
    }
}

static void xml_text(GMarkupParseContext *ctx, const gchar *txt, gsize len,
                     gpointer ud, GError **err)
{
    (void)ctx; (void)err;
    ParseState *st = ud;
    if (!st->group[0]) return;
    g_string_append_len(st->text, txt, (gssize)len);
}

static void xml_end(GMarkupParseContext *ctx, const gchar *el,
                    gpointer ud, GError **err)
{
    (void)ctx; (void)err;
    ParseState *st = ud;
    if (strcmp(el, "GUIConfig") != 0) return;
    if (st->group[0] && st->text->len > 0)
        apply_text(st->group, st->text->str);
    st->group[0] = '\0';
    g_string_truncate(st->text, 0);
}

static GMarkupParser s_parser = { xml_start, xml_end, xml_text, NULL, NULL };

void prefs_load(void)
{
    /* Reset edge_mode each load; the attr handler can flip it to BACKGROUND. */
    g_prefs.edge_mode = EDGE_NONE;
    /* P10 — clear any prior workspace-root list before parsing. */
    if (s_workspace_roots) {
        for (guint i = 0; i < s_workspace_roots->len; i++)
            g_free(s_workspace_roots->pdata[i]);
        g_ptr_array_set_size(s_workspace_roots, 0);
    }

    gchar *path = npp_user_file(NULL, "config.xml");
    gchar *xml  = NULL;
    if (g_file_get_contents(path, &xml, NULL, NULL)) {
        ParseState st = { .text = g_string_new(NULL) };
        GMarkupParseContext *ctx = g_markup_parse_context_new(&s_parser, 0, &st, NULL);
        g_markup_parse_context_parse(ctx, xml, -1, NULL);
        g_markup_parse_context_free(ctx);
        g_string_free(st.text, TRUE);
        g_free(xml);
    }
    g_free(path);

    /* edge_mode resolution: attr handler may have flipped to BACKGROUND.
     * If we got a non-empty edgeMultiColumnPos and aren't in BACKGROUND,
     * promote to LINE. If column ended up empty, force OFF. */
    if (g_prefs.edge_column <= 0)
        g_prefs.edge_mode = EDGE_NONE;
    else if (g_prefs.edge_mode == EDGE_NONE)
        ; /* leave as configured (default OFF on a fresh load) */
    else if (g_prefs.edge_mode != EDGE_BACKGROUND)
        g_prefs.edge_mode = EDGE_LINE;

    if (g_prefs.default_encoding[0] == '\0')
        strncpy(g_prefs.default_encoding, "UTF-8", sizeof(g_prefs.default_encoding) - 1);
    if (g_prefs.search_engine_url[0] == '\0')
        strncpy(g_prefs.search_engine_url, "https://duckduckgo.com/?q=%s", sizeof(g_prefs.search_engine_url) - 1);
    if (g_prefs.theme_preset[0] == '\0')
        strncpy(g_prefs.theme_preset, "Default", sizeof(g_prefs.theme_preset) - 1);

    /* GAP-24 — hand the regex-engine choice to RegexBackendSelect.cxx.
     * Scintilla creates a Document's regex object lazily, so the toggle
     * applies to documents whose first regex search happens afterwards. */
    {
        extern bool gNppUseBoostRegex;
        gNppUseBoostRegex = g_prefs.use_boost_regex;
    }
}

/* ------------------------------------------------------------------ */
/* XML save — matches macOS writeConfigXML() byte-for-byte where      */
/* the prefs overlap. Linux-specific extensions are appended as       */
/* additional GUIConfig groups (DelimiterSelection, WordCharsList,    */
/* LargeFileRestriction, NppToolbar, SearchEngine, NewDocDefaultLanguage). */
/* ------------------------------------------------------------------ */

void prefs_save(void)
{
    gchar *dir = npp_user_dir();
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    gchar *path = npp_user_file(NULL, "config.xml");

    GString *b = g_string_new(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n"
        "<NotepadPlus>\n"
        "    <GUIConfigs>\n");

    /* StatusBar */
    g_string_append_printf(b, "        <GUIConfig name=\"StatusBar\">%s</GUIConfig>\n",
        b2sh(g_prefs.show_status_bar));

    /* TabBar */
    g_string_append_printf(b,
        "        <GUIConfig name=\"TabBar\" closeButton=\"%s\" doubleClick2Close=\"%s\" "
        "exitOnCloseLastTab=\"%s\" "
        "reduce=\"yes\" dragAndDrop=\"yes\" drawTopBar=\"yes\" drawInactiveTab=\"yes\" "
        "pinButton=\"yes\" multiLine=\"%s\" followZoom=\"%s\" tabCompactLabelLen=\"%d\" hide=\"%s\" />\n",
        b2yn(g_prefs.tab_close_button), b2yn(g_prefs.double_click_tab_close),
        b2yn(g_prefs.exit_on_close_last_tab),
        b2yn(g_prefs.tab_bar_wrap), b2yn(g_prefs.tab_follow_zoom),
g_prefs.tab_max_label_width,
        b2yn(g_prefs.hide_tab_bar));

    /* Line spacing (macOS #149) */
    g_string_append_printf(b,
        "        <GUIConfig name=\"LineSpacing\" value=\"%d\" />\n",
        g_prefs.line_spacing10);

    /* Document List panel columns */
    g_string_append_printf(b,
        "        <GUIConfig name=\"DocList\" showExt=\"%s\" showPath=\"%s\" />\n",
        b2yn(g_prefs.doclist_show_ext), b2yn(g_prefs.doclist_show_path));

    /* TabSetting */
    g_string_append_printf(b,
        "        <GUIConfig name=\"TabSetting\" replaceBySpace=\"%s\" size=\"%d\" />\n",
        b2yn(!g_prefs.use_tabs), g_prefs.tab_width);

    /* P14 — TabCustom: nested <Language> per override, alphabetised. */
    if (s_tab_overrides && g_hash_table_size(s_tab_overrides) > 0) {
        GList *keys = g_hash_table_get_keys(s_tab_overrides);
        keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
        g_string_append(b, "        <GUIConfig name=\"TabCustom\">\n");
        for (GList *l = keys; l; l = l->next) {
            const char *lang = (const char *)l->data;
            const TabOverride *o = prefs_tab_override_for(lang);
            if (!o) continue;
            gchar *esc = g_markup_escape_text(lang, -1);
            g_string_append_printf(b,
                "            <Language name=\"%s\" tabSize=\"%d\" useTabs=\"%s\" />\n",
                esc, o->tab_size, b2yn(o->use_tabs));
            g_free(esc);
        }
        g_string_append(b, "        </GUIConfig>\n");
        g_list_free(keys);
    }

    /* MaintainIndent / BackspaceUnindent / Session toggles */
    g_string_append_printf(b, "        <GUIConfig name=\"MaintainIndent\">%d</GUIConfig>\n", g_prefs.auto_indent);
    g_string_append_printf(b, "        <GUIConfig name=\"BackspaceUnindent\">%s</GUIConfig>\n", b2yn(g_prefs.backspace_unindent));
    g_string_append_printf(b, "        <GUIConfig name=\"ColumnSel2MultiEdit\">%s</GUIConfig>\n", b2yn(g_prefs.column_sel_to_multi_edit));
    g_string_append_printf(b, "        <GUIConfig name=\"RememberLastSession\">%s</GUIConfig>\n", b2yn(g_prefs.remember_session));
    g_string_append_printf(b, "        <GUIConfig name=\"KeepSessionAbsentFileEntries\">%s</GUIConfig>\n", b2yn(g_prefs.keep_absent_session));
    g_string_append_printf(b, "        <GUIConfig name=\"SaveAllConfirm\">%s</GUIConfig>\n", b2yn(g_prefs.save_all_confirm));

    /* NewDocDefaultSettings — `format` uses the macOS kPrefEOLType
     * convention (0=CRLF, 1=LF, 2=CR), not SC_EOL_*. Translate. */
    g_string_append_printf(b,
        "        <GUIConfig name=\"NewDocDefaultSettings\" format=\"%d\" encoding=\"%d\" openAnsiAsUTF8=\"yes\" />\n",
        sc_eol_to_mac(g_prefs.default_eol),
        encoding_str_to_int(g_prefs.default_encoding));

    /* Backup */
    {
        gchar *esc_bdir = g_markup_escape_text(g_prefs.backup_custom_dir, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"Backup\" action=\"%s\" isSnapshotMode=\"%s\" snapshotBackupTiming=\"%d\" dir=\"%s\" />\n",
            g_prefs.backup_enabled ? "2" : "0", b2yn(g_prefs.backup_enabled),
            g_prefs.backup_interval_secs * 1000, esc_bdir);
        g_free(esc_bdir);
    }

    /* Caret */
    g_string_append_printf(b,
        "        <GUIConfig name=\"Caret\" width=\"%d\" blinkRate=\"%d\" />\n",
        g_prefs.caret_width, g_prefs.caret_blink_rate);

    /* titleBar */
    g_string_append_printf(b, "        <GUIConfig name=\"titleBar\" short=\"%s\" />\n",
        b2yn(!g_prefs.show_full_path_in_title));

    /* insertDateTime */
    g_string_append_printf(b, "        <GUIConfig name=\"insertDateTime\" reverseDefaultOrder=\"%s\" />\n",
        b2yn(g_prefs.date_time_reverse));

    /* auto-completion */
    g_string_append_printf(b,
        "        <GUIConfig name=\"auto-completion\" autoCAction=\"%s\" triggerFromNbChar=\"%d\" funcParams=\"%s\" briefList=\"%s\" ignoreNumbers=\"%s\" insertSelectedItemUseTAB=\"%s\" insertSelectedItemUseENTER=\"%s\" />\n",
        !g_prefs.autocomplete_enabled ? "0"
            : g_prefs.ac_mode == 0 ? "1"
            : g_prefs.ac_mode == 1 ? "2" : "3",
        g_prefs.autocomplete_min_chars,
        b2yn(g_prefs.func_params_hint),
        b2yn(g_prefs.ac_brief), b2yn(g_prefs.ac_ignore_numbers),
        b2yn(g_prefs.ac_insert_tab), b2yn(g_prefs.ac_insert_enter));

    /* auto-insert (Windows matchedPairConf schema; user pairs as
     * <UserDefinePair open close> children, ASCII codes) */
    {
        gboolean any_pair = FALSE;
        for (int i = 0; i < 3; i++)
            if (g_prefs.ai_user_open[i] && g_prefs.ai_user_close[i])
                any_pair = TRUE;
        g_string_append_printf(b,
            "        <GUIConfig name=\"auto-insert\" parentheses=\"%s\" brackets=\"%s\" curlyBrackets=\"%s\" quotes=\"%s\" doubleQuotes=\"%s\" htmlXmlTag=\"%s\"%s\n",
            b2yn(g_prefs.ai_parens), b2yn(g_prefs.ai_brackets),
            b2yn(g_prefs.ai_braces), b2yn(g_prefs.ai_quotes),
            b2yn(g_prefs.ai_dquotes), b2yn(g_prefs.ai_html),
            any_pair ? ">" : " />");
        if (any_pair) {
            for (int i = 0; i < 3; i++)
                if (g_prefs.ai_user_open[i] && g_prefs.ai_user_close[i])
                    g_string_append_printf(b,
                        "            <UserDefinePair open=\"%d\" close=\"%d\" />\n",
                        (int)g_prefs.ai_user_open[i],
                        (int)g_prefs.ai_user_close[i]);
            g_string_append(b, "        </GUIConfig>\n");
        }
    }

    /* SmartHighLight */
    g_string_append_printf(b,
        "        <GUIConfig name=\"SmartHighLight\" matchCase=\"%s\" wholeWordOnly=\"%s\">%s</GUIConfig>\n",
        b2yn(g_prefs.smart_hilite_case), b2yn(g_prefs.smart_hilite_word), b2yn(g_prefs.smart_highlight));

    /* Searching */
    g_string_append_printf(b,
        "        <GUIConfig name=\"Searching\" monospacedFontFindDlg=\"%s\" "
        "fillFindFieldWithSelected=\"%s\" confirmReplaceInAllOpenDocs=\"%s\" "
        "replaceStopsWithoutFindingNext=\"%s\" useBoostRegex=\"%s\" "
        "inSelectionAutocheckThreshold=\"%d\" />\n",
        b2yn(g_prefs.mono_font_find), b2yn(g_prefs.fill_find_with_selection),
        b2yn(g_prefs.confirm_replace_all), b2yn(g_prefs.replace_and_stop),
        b2yn(g_prefs.use_boost_regex),
        g_prefs.in_sel_threshold);

    /* Search Results panel toggles (GAP-143). */
    g_string_append_printf(b,
        "        <GUIConfig name=\"SearchResults\" wordWrap=\"%s\" purge=\"%s\" />\n",
        b2yn(g_prefs.sr_word_wrap), b2yn(g_prefs.sr_purge));

    /* Find-window search histories (GAP-141). Skipped when empty. */
    {
        static const char *kinds[PREFS_HIST_N] =
            { "Find", "Replace", "Filter", "Dir" };
        for (int k = 0; k < PREFS_HIST_N; k++) {
            GPtrArray *h = s_hist[k];
            if (!h || h->len == 0) continue;
            g_string_append_printf(b,
                "        <GUIConfig name=\"FindHistory%s\"", kinds[k]);
            for (guint i = 0; i < h->len; i++) {
                gchar *esc = g_markup_escape_text(
                    (const char *)g_ptr_array_index(h, i), -1);
                g_string_append_printf(b, " e%u=\"%s\"", i, esc);
                g_free(esc);
            }
            g_string_append(b, " />\n");
        }
    }

    /* DarkMode + theme preset. Omit theme attr when at the default to
     * keep our output byte-compatible with macOS for the common case. */
    if (g_prefs.theme_preset[0] && strcmp(g_prefs.theme_preset, "Default") != 0) {
        gchar *theme_esc = g_markup_escape_text(g_prefs.theme_preset, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"DarkMode\" enable=\"%s\" darkModeAuto=\"%s\" theme=\"%s\" />\n",
            b2yn(g_prefs.appearance == APPEAR_DARK),
            b2yn(g_prefs.appearance == APPEAR_AUTO), theme_esc);
        g_free(theme_esc);
    } else {
        g_string_append_printf(b,
            "        <GUIConfig name=\"DarkMode\" enable=\"%s\" darkModeAuto=\"%s\" />\n",
            b2yn(g_prefs.appearance == APPEAR_DARK),
            b2yn(g_prefs.appearance == APPEAR_AUTO));
    }

    /* Localization — the UI language (empty = auto-detect from locale). */
    if (g_prefs.ui_language[0]) {
        gchar *lang_esc = g_markup_escape_text(g_prefs.ui_language, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"Localization\" language=\"%s\" />\n",
            lang_esc);
        g_free(lang_esc);
    }

    /* MISC — funcListUseXML is a REAL pref now (GAP-135); it used to be
     * written as a hardcoded "yes" with no engine behind it. */
    g_string_append_printf(b,
        "        <GUIConfig name=\"MISC\" muteSounds=\"%s\" disableTextDragDrop=\"%s\" "
        "spellCheck=\"%s\" panelKeepState=\"%s\" funcListUseXML=\"%s\" "
        "fileStatusAutoDetection=\"%s\" fileStatusUpdateSilently=\"%s\" "
        "scrollSpeedGain=\"%d\" pluginSplitViewRouting=\"%s\" />\n",
        b2yn(g_prefs.mute_sounds), b2yn(g_prefs.disable_text_drag_drop),
        b2yn(g_prefs.spell_check), b2yn(g_prefs.panel_keep_state),
        b2yn(g_prefs.funclist_use_xml),
        b2yn(g_prefs.file_auto_detect), b2yn(g_prefs.file_update_silently),
        g_prefs.scroll_wheel_gain, b2yn(g_prefs.plugin_split_routing));

    /* GAP-82/83 — panel persistence (panelstate.c formats; plain
     * [a-z0-9=x: ] tokens, no XML escaping needed). */
    g_string_append_printf(b,
        "        <GUIConfig name=\"OpenSidePanels\">%s</GUIConfig>\n",
        g_prefs.open_side_panels);
    g_string_append_printf(b,
        "        <GUIConfig name=\"PanelZoom\">%s</GUIConfig>\n",
        g_prefs.panel_zoom);
    g_string_append_printf(b,
        "        <GUIConfig name=\"SidePanelWidths\">%s</GUIConfig>\n",
        g_prefs.side_panel_widths);
    g_string_append_printf(b,
        "        <GUIConfig name=\"FloatingPanels\">%s</GUIConfig>\n",
        g_prefs.floating_panels);
    g_string_append_printf(b,
        "        <GUIConfig name=\"PanelDockSides\">%s</GUIConfig>\n",
        g_prefs.panel_dock_sides);
    g_string_append_printf(b,
        "        <GUIConfig name=\"PanelDockHeights\">%s</GUIConfig>\n",
        g_prefs.panel_dock_heights);

    /* ScintillaPrimaryView */
    char edgeCol[32], edgeModeAttr[32], lineMult[16];
    /* GAP-161 — macOS-schema line spacing ("1.2"-style, locale-safe). */
    g_ascii_formatd(lineMult, sizeof(lineMult), "%g",
                    g_prefs.line_spacing10 / 10.0);
    if (g_prefs.edge_mode != EDGE_NONE && g_prefs.edge_column > 0)
        g_snprintf(edgeCol, sizeof(edgeCol), "%d", g_prefs.edge_column);
    else
        edgeCol[0] = '\0';
    /* Linux-only edgeMode attr to disambiguate OFF vs LINE (macOS schema
     * loses this). Omit when OFF for byte-compat with macOS output. */
    if (g_prefs.edge_mode != EDGE_NONE)
        g_snprintf(edgeModeAttr, sizeof(edgeModeAttr), " edgeMode=\"%d\"", g_prefs.edge_mode);
    else
        edgeModeAttr[0] = '\0';
    g_string_append_printf(b,
        "        <GUIConfig name=\"ScintillaPrimaryView\" "
        "lineNumberMargin=\"%s\" lineNumberDynamicWidth=\"%s\" "
        "bookMarkMargin=\"%s\" folderMarkStyle=\"%s\" "
        "virtualSpace=\"%s\" scrollBeyondLastLine=\"%s\" cjkFriendlyWrap=\"%s\" "
        "Wrap=\"%s\" indentGuideLine=\"%s\" "
        "rightClickKeepsSelection=\"%s\" lineCopyCutWithoutSelection=\"%s\" "
        "currentLineIndicator=\"%s\" "
        "whiteSpaceShow=\"%s\" eolShow=\"%s\" eolMode=\"%d\" "
        "zoom=\"%d\" smoothFont=\"%d\" paddingLeft=\"%d\" paddingRight=\"%d\" "
        "edgeMultiColumnPos=\"%s\" isEdgeBgMode=\"%s\" "
        "lineHeightMultiplier=\"%s\"%s />\n",
        b2sh(g_prefs.show_line_numbers), b2yn(g_prefs.line_num_dyn_width),
        b2sh(g_prefs.show_bookmark_margin), fold_int_to_str(g_prefs.fold_style),
        b2yn(g_prefs.virtual_space), b2yn(g_prefs.scroll_beyond_last_line),
        b2yn(g_prefs.cjk_wrap),
        b2yn(g_prefs.word_wrap), b2sh(g_prefs.show_indent_guides),
        b2yn(g_prefs.right_click_keeps_sel), b2yn(g_prefs.copy_line_no_selection),
        g_prefs.highlight_current_line ? "1" : "0",
        b2sh(g_prefs.show_whitespace), b2sh(g_prefs.show_eol),
        sc_eol_to_mac(g_prefs.default_eol),
        g_prefs.zoom_level,
        g_prefs.font_quality, g_prefs.padding_left, g_prefs.padding_right,
        edgeCol, b2yn(g_prefs.edge_mode == EDGE_BACKGROUND),
        lineMult, edgeModeAttr);

    /* Linux-only additions — namespaced so a future macOS merge can pick
     * them up without colliding with existing macOS GUIConfig groups. */
    gchar *do_esc = g_markup_escape_text(g_prefs.delim_open,  -1);
    gchar *dc_esc = g_markup_escape_text(g_prefs.delim_close, -1);
    g_string_append_printf(b,
        "        <GUIConfig name=\"DelimiterSelection\" openSymbol=\"%s\" closeSymbol=\"%s\" entireDoc=\"%s\" />\n",
        do_esc, dc_esc, b2yn(g_prefs.delim_entire_doc));
    g_free(do_esc); g_free(dc_esc);

    gchar *wc_esc = g_markup_escape_text(g_prefs.word_chars, -1);
    g_string_append_printf(b,
        "        <GUIConfig name=\"WordCharsList\" useDefault=\"%s\" addedChars=\"%s\" />\n",
        b2yn(g_prefs.word_chars_use_default), wc_esc);
    g_free(wc_esc);

    g_string_append_printf(b,
        "        <GUIConfig name=\"LargeFileRestriction\" enabled=\"%s\" fileSizeMB=\"%d\" "
        "suppress2GB=\"%s\" deactivateWrap=\"%s\" allowAutoComplete=\"%s\" "
        "allowSmartHilite=\"%s\" allowBraceMatch=\"%s\" allowURLClick=\"%s\" />\n",
        b2yn(g_prefs.large_file_enabled), g_prefs.large_file_size_mb,
        b2yn(g_prefs.large_file_suppress), b2yn(g_prefs.large_file_no_wrap),
        b2yn(g_prefs.large_file_allow_autocomplete),
        b2yn(g_prefs.large_file_allow_smart_hilite),
        b2yn(g_prefs.large_file_allow_brace_match),
        b2yn(g_prefs.large_file_allow_url_click));

    g_string_append_printf(b,
        "        <GUIConfig name=\"NppToolbar\" iconSetSize=\"%d\" hide=\"%s\" />\n",
        g_prefs.toolbar_icon_scale, b2yn(!g_prefs.show_toolbar));   /* GAP-170 */

    gchar *se_esc = g_markup_escape_text(g_prefs.search_engine_url, -1);
    g_string_append_printf(b,
        "        <GUIConfig name=\"SearchEngine\" url=\"%s\" />\n", se_esc);
    g_free(se_esc);
    gchar *cb_esc = g_markup_escape_text(g_prefs.custom_browser, -1);
    g_string_append_printf(b,
        "        <GUIConfig name=\"CustomBrowser\" command=\"%s\" />\n", cb_esc);
    g_free(cb_esc);
    /* GAP-107 — automatic update checks (macOS NppUpdateAutoCheck). */
    g_string_append_printf(b,
        "        <GUIConfig name=\"UpdateAutoCheck\" name2=\"%s\" />\n",
        b2sh(g_prefs.auto_check_updates));
    /* GAP-128 — File Association customize list + previous handlers. */
    {
        gchar *ce = g_markup_escape_text(g_prefs.fileassoc_custom_exts, -1);
        gchar *ph = g_markup_escape_text(g_prefs.fileassoc_prev, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"FileAssoc\" customExts=\"%s\" prevHandlers=\"%s\" />\n",
            ce, ph);
        g_free(ce);
        g_free(ph);
    }

    /* GAP-53 — Find window transparency. */
    g_string_append_printf(b,
        "        <GUIConfig name=\"FindWindowTransparency\" enabled=\"%s\" "
        "always=\"%s\" alpha=\"%d\" />\n",
        b2yn(g_prefs.find_transp_enabled), b2yn(g_prefs.find_transp_always),
        g_prefs.find_transp_alpha);

    /* GAP-37 — clickable links. */
    {
        gchar *sch = g_markup_escape_text(g_prefs.clickable_link_schemes, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"ClickableLink\" enable=\"%s\" "
            "noUnderline=\"%s\" fullBox=\"%s\" schemes=\"%s\" />\n",
            b2yn(g_prefs.clickable_link_enable),
            b2yn(g_prefs.clickable_link_no_underline),
            b2yn(g_prefs.clickable_link_fullbox), sch);
        g_free(sch);
    }

    /* GAP-46/47 — toolbar colorization + standard icon set. */
    g_string_append_printf(b,
        "        <GUIConfig name=\"ToolbarColor\" mode=\"%d\" choice=\"%d\""
        " custom=\"%s\" plugins=\"%s\" standard=\"%s\" />\n",
        g_prefs.toolbar_color_mode, g_prefs.toolbar_color_choice,
        g_prefs.toolbar_color_custom, b2yn(g_prefs.toolbar_color_plugins),
        b2yn(g_prefs.toolbar_standard_icons));

    /* GAP-43 — Global override force flags. */
    g_string_append_printf(b,
        "        <GUIConfig name=\"globalOverride\" fg=\"%s\" bg=\"%s\""
        " font=\"%s\" fontSize=\"%s\" bold=\"%s\" italic=\"%s\""
        " underline=\"%s\" />\n",
        b2yn(g_prefs.gov_fg), b2yn(g_prefs.gov_bg), b2yn(g_prefs.gov_font),
        b2yn(g_prefs.gov_font_size), b2yn(g_prefs.gov_bold),
        b2yn(g_prefs.gov_italic), b2yn(g_prefs.gov_underline));

    /* GAP-70 — appearance style (Classic default / Modern opt-in). */
    g_string_append_printf(b,
        "        <GUIConfig name=\"AppearanceStyle\" style=\"%s\" />\n",
        g_prefs.appearance_style == 1 ? "modern" : "classic");

    if (g_prefs.default_language[0]) {
        gchar *dl_esc = g_markup_escape_text(g_prefs.default_language, -1);
        g_string_append_printf(b,
            "        <GUIConfig name=\"NewDocDefaultLanguage\">%s</GUIConfig>\n", dl_esc);
        g_free(dl_esc);
    }

    /* P10 — Workspace roots. Emit only when at least one root is registered. */
    if (s_workspace_roots && s_workspace_roots->len > 0) {
        g_string_append(b, "        <GUIConfig name=\"Workspace\">\n");
        for (guint i = 0; i < s_workspace_roots->len; i++) {
            const char *p = (const char *)s_workspace_roots->pdata[i];
            if (!p) continue;
            gchar *esc = g_markup_escape_text(p, -1);
            g_string_append_printf(b,
                "            <Root path=\"%s\" />\n", esc);
            g_free(esc);
        }
        g_string_append(b, "        </GUIConfig>\n");
    }

    g_string_append(b, "    </GUIConfigs>\n</NotepadPlus>\n");
    g_file_set_contents(path, b->str, (gssize)b->len, NULL);
    g_string_free(b, TRUE);
    g_free(path);
}

/* ------------------------------------------------------------------ */
/* Dialog — forward declarations to other modules                      */
/* ------------------------------------------------------------------ */

void editor_apply_prefs(void);
void editor_refresh_clickable_links(void);
void editor_refresh_all_tab_labels(void);
void editor_tabstrip_sync(void);   /* GAP-37 */
void main_refresh_title(void);
void statusbar_set_visible(gboolean v);   /* defined in statusbar.c */
void toolbar_apply_icon_scale(int scale); /* may be stubbed */
void toolbar_refresh_icon_sizes(void);    /* may be stubbed */
void main_chrome_update(void);            /* GAP-170 — main.c chrome_update */

/* Weak/optional hooks — provide stubs so the .c builds even when the
 * matching subsystem is not linked yet. */
__attribute__((weak)) void statusbar_set_visible(gboolean v)   { (void)v; }
__attribute__((weak)) void toolbar_apply_icon_scale(int scale) { (void)scale; }
__attribute__((weak)) void toolbar_refresh_icon_sizes(void)    {}
__attribute__((weak)) void main_chrome_update(void)            {}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static GtkWidget *row(GtkWidget *grid, int r, const char *label, GtkWidget *widget)
{
    /* Every row label runs through the macOS-style translator; unknown
     * strings pass through unchanged (identity for English). */
    GtkWidget *lbl = gtk_label_new(i18n_translate(label));
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_widget_set_margin_end(lbl, 12);
    gtk_grid_attach(GTK_GRID(grid), lbl, 0, r, 1, 1);
    gtk_widget_set_halign(widget, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), widget, 1, r, 1, 1);
    return widget;
}

/* Translated <b>…</b> section header (markup can't be used as a
 * translation key directly). */
static void prefs_markup_bold(GtkLabel *l, const char *en)
{
    gchar *esc = g_markup_escape_text(i18n_translate(en), -1);
    gchar *mk  = g_strdup_printf("<b>%s</b>", esc);
    gtk_label_set_markup(l, mk);
    g_free(mk); g_free(esc);
}

static GtkWidget *make_grid(void)
{
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g), 12);
    gtk_widget_set_margin_start(g, 12);
    gtk_widget_set_margin_end(g, 12);
    gtk_widget_set_margin_top(g, 12);
    gtk_widget_set_margin_bottom(g, 12);
    return g;
}

/* Wrap a tab in a scrolled window so tall tabs stay usable. */
static GtkWidget *scroll(GtkWidget *child)
{
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
        GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sw), child);
    gtk_widget_set_size_request(sw, 540, 380);
    return sw;
}

static GtkWidget *make_check(GtkWidget *grid, int r, const char *label, gboolean active, GCallback cb)
{
    GtkWidget *c = gtk_check_button_new_with_label(i18n_translate(label));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c), active);
    gtk_grid_attach(GTK_GRID(grid), c, 0, r, 2, 1);
    if (cb) g_signal_connect(c, "toggled", cb, NULL);
    return c;
}

/* ------------------------------------------------------------------ */
/* Generic toggle handlers — set bool field + save                     */
/* ------------------------------------------------------------------ */
#define CHK(name, field, post)                                               \
    static void on_##name(GtkToggleButton *b, gpointer d) {                  \
        (void)d;                                                             \
        g_prefs.field = gtk_toggle_button_get_active(b);                     \
        do { post; } while (0);                                              \
        prefs_save();                                                        \
    }

CHK(bs_unindent,       backspace_unindent,         (void)0)
CHK(colsel_medit,      column_sel_to_multi_edit,   (void)0)
CHK(file_silent,       file_update_silently,       (void)0)
/* GAP-37 — link style changes re-mark every open editor live. */
CHK(link_enable,       clickable_link_enable,       editor_refresh_clickable_links())
CHK(link_nounder,      clickable_link_no_underline, editor_refresh_clickable_links())
CHK(link_fullbox,      clickable_link_fullbox,      editor_refresh_clickable_links())

/* GAP-27 — parent toggle also greys the dependent "Update silently"
 * checkbox (widget stashed on the button; matches Windows/macOS). */
static void on_file_autodetect(GtkToggleButton *b, gpointer d)
{
    (void)d;
    g_prefs.file_auto_detect = gtk_toggle_button_get_active(b);
    GtkWidget *child = g_object_get_data(G_OBJECT(b), "npp-dependent");
    if (child) gtk_widget_set_sensitive(child, g_prefs.file_auto_detect);
    prefs_save();
}
CHK(ac_enable,         autocomplete_enabled,       (void)0)
CHK(hl_line,           highlight_current_line,     editor_apply_prefs())
CHK(scroll_past,       scroll_beyond_last_line,    editor_apply_prefs())
CHK(full_path,         show_full_path_in_title,    main_refresh_title())
CHK(copy_line,         copy_line_no_selection,     (void)0)
CHK(word_wrap,         word_wrap,                  editor_apply_prefs())
CHK(show_indent_guides,show_indent_guides,         editor_apply_prefs())
CHK(cjk_wrap,          cjk_wrap,                   editor_apply_prefs())
CHK(ac_brief,          ac_brief,                   (void)0)
CHK(ac_ignore_numbers, ac_ignore_numbers,          (void)0)
CHK(ac_insert_tab,     ac_insert_tab,              (void)0)
CHK(ac_insert_enter,   ac_insert_enter,            (void)0)
CHK(ai_parens,         ai_parens,                  (void)0)
CHK(ai_brackets,       ai_brackets,                (void)0)
CHK(ai_braces,         ai_braces,                  (void)0)
CHK(ai_quotes,         ai_quotes,                  (void)0)
CHK(ai_dquotes,        ai_dquotes,                 (void)0)
CHK(ai_html,           ai_html,                    (void)0)
/* GAP-134 — apply live on every open editor (re-mark, or clear when just
 * disabled) instead of waiting for each tab's next selection change. */
extern void main_smarthighlight_refresh_all(void);
/* GAP-135 — re-parse the visible Function List with the new engine. */
extern void funclist_reparse_current(void);
CHK(funclist_xml,      funclist_use_xml,           funclist_reparse_current())
CHK(smart_hilite,      smart_highlight,            main_smarthighlight_refresh_all())
CHK(smart_case,        smart_hilite_case,          main_smarthighlight_refresh_all())
CHK(smart_word,        smart_hilite_word,          main_smarthighlight_refresh_all())
CHK(virt_space,        virtual_space,              editor_apply_prefs())
CHK(no_drag,           disable_text_drag_drop,     editor_apply_prefs())
CHK(rmb_keep,          right_click_keeps_sel,      (void)0)
CHK(date_reverse,      date_time_reverse,          (void)0)
CHK(save_all_conf,     save_all_confirm,           (void)0)
CHK(mute,              mute_sounds,                (void)0)
CHK(show_ln,           show_line_numbers,          editor_apply_prefs())
CHK(ln_dyn,            line_num_dyn_width,         editor_apply_prefs())
CHK(show_bm,           show_bookmark_margin,       editor_apply_prefs())
CHK(show_ws,           show_whitespace,            editor_apply_prefs())
CHK(show_eol,          show_eol,                   editor_apply_prefs())
CHK(remember_sess,     remember_session,           (void)0)
CHK(keep_absent,       keep_absent_session,        (void)0)
CHK(panel_keep,        panel_keep_state,           (void)0)
CHK(fph,               func_params_hint,           (void)0)
CHK(spell,             spell_check,                (void)0)
CHK(fill_find,         fill_find_with_selection,   (void)0)
CHK(mono_find,         mono_font_find,             (void)0)
CHK(conf_rep,          confirm_replace_all,        (void)0)
CHK(rep_stop,          replace_and_stop,           (void)0)
/* GAP-24 — mirrored into the regex-backend selector (extern "C" bool in
 * regex/RegexBackendSelect.cxx). */
extern bool gNppUseBoostRegex;
CHK(boost_regex,       use_boost_regex,            gNppUseBoostRegex = g_prefs.use_boost_regex)

/* GAP-70 Phase 0 — appearance_style is an int (0 classic / 1 modern),
 * so the bool CHK macro doesn't fit. Restart-gated: persisted here,
 * then the macOS "Restart required" alert (PreferencesWC.mm
 * _tahoeLookToggled): Later (default, safe) / Quit Now. */
static void modern_do_quit(void)
{
    GApplication *app = g_application_get_default();
    if (app)
        g_action_group_activate_action(G_ACTION_GROUP(app), "quit", NULL);
}

#if GTK_CHECK_VERSION(4, 10, 0)
static void on_modern_restart_choice(GObject *src, GAsyncResult *res,
                                     gpointer d)
{
    (void)d;
    if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, NULL) == 1)
        modern_do_quit();
}
#else
static void on_modern_restart_response(GtkDialog *dlg, int resp, gpointer d)
{
    (void)d;
    gtk_window_destroy(GTK_WINDOW(dlg));
    if (resp == GTK_RESPONSE_ACCEPT) modern_do_quit();
}
#endif

static void modern_restart_alert(GtkWidget *anchor, gboolean on)
{
    const char *title = i18n_translate("Restart required");
    const char *body  = on
        ? i18n_translate("The new Tahoe look will be applied after you "
                         "restart Nextpad++.")
        : i18n_translate("The Classic look will be restored after you "
                         "restart Nextpad++.");
    GtkRoot *root = gtk_widget_get_root(anchor);
    GtkWindow *parent = GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL;
#if GTK_CHECK_VERSION(4, 10, 0)
    GtkAlertDialog *dlg = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(dlg, body);
    const char *btns[] = { i18n_translate("Later"),
                           i18n_translate("Quit Now"), NULL };
    gtk_alert_dialog_set_buttons(dlg, btns);
    gtk_alert_dialog_set_default_button(dlg, 0);   /* Later — safe */
    gtk_alert_dialog_set_cancel_button(dlg, 0);    /* Esc = Later   */
    gtk_alert_dialog_choose(dlg, parent, NULL,
                            on_modern_restart_choice, NULL);
    g_object_unref(dlg);
#else
    GtkWidget *dlg = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL,
        GTK_MESSAGE_INFO, GTK_BUTTONS_NONE, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                             "%s", body);
    gtk_dialog_add_button(GTK_DIALOG(dlg), i18n_translate("Later"),
                          GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(dlg), i18n_translate("Quit Now"),
                          GTK_RESPONSE_ACCEPT);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
    g_signal_connect(dlg, "response",
                     G_CALLBACK(on_modern_restart_response), NULL);
    gtk_window_present(GTK_WINDOW(dlg));
#endif
}

static void on_modern_style(GtkToggleButton *b, gpointer d)
{
    (void)d;
    gboolean on = gtk_toggle_button_get_active(b);
    g_prefs.appearance_style = on ? 1 : 0;
    prefs_save();
    modern_restart_alert(GTK_WIDGET(b), on);
}
CHK(delim_doc,         delim_entire_doc,           (void)0)
CHK(wc_default,        word_chars_use_default,     editor_apply_prefs())
CHK(lf_enable,         large_file_enabled,         (void)0)
CHK(lf_suppress,       large_file_suppress,        (void)0)
CHK(lf_nowrap,         large_file_no_wrap,         (void)0)
CHK(lf_allow_ac,       large_file_allow_autocomplete, (void)0)
CHK(lf_allow_sh,       large_file_allow_smart_hilite, (void)0)
CHK(lf_allow_bm,       large_file_allow_brace_match,  (void)0)
CHK(lf_allow_url,      large_file_allow_url_click,    (void)0)
CHK(tab_close_btn,     tab_close_button,           (void)0)
CHK(tab_dclose,        double_click_tab_close,     (void)0)
CHK(tab_last_exit,     exit_on_close_last_tab,     (void)0)
CHK(tab_wrap,          tab_bar_wrap,               editor_tabstrip_sync())   /* GAP-32 */
CHK(tab_follow_zoom,   tab_follow_zoom,            editor_refresh_all_tab_labels())   /* GAP-31 */
CHK(hide_tab_bar,      hide_tab_bar,               editor_apply_prefs())
CHK(status_visible,    show_status_bar,            statusbar_set_visible(g_prefs.show_status_bar))
CHK(auto_check_upd,    auto_check_updates,         (void)0)   /* GAP-107 */

/* GAP-158 — Indentation pane per-language override state (macOS
 * _indentLangPopupChanged / _useDefaultValueChanged,
 * PrefWC:1814-1939). Row 0 = [Default] (edits the globals), row 1 =
 * Normal text (override key ""), rows 2+ = languages from main.c's
 * kLangs table (override key = lexer key). */
extern const char *main_lang_entry(int i, const char **key);
static GtkWidget *s_ind_tw, *s_ind_rtabs, *s_ind_rsp, *s_ind_defchk;
static int        s_ind_row     = 0;      /* selected dropdown row     */
static gboolean   s_ind_loading = FALSE;  /* programmatic control fill */

static const char *ind_selected_key(void)
{
    if (s_ind_row <= 0) return NULL;          /* [Default] */
    if (s_ind_row == 1) return "";            /* Normal text */
    const char *key = NULL;
    main_lang_entry(s_ind_row - 2, &key);
    return key;
}

static void ind_set_controls_enabled(gboolean on)
{
    if (s_ind_tw)    gtk_widget_set_sensitive(s_ind_tw,    on);
    if (s_ind_rtabs) gtk_widget_set_sensitive(s_ind_rtabs, on);
    if (s_ind_rsp)   gtk_widget_set_sensitive(s_ind_rsp,   on);
}

static void ind_load_controls(int tab_size, gboolean use_tabs)
{
    s_ind_loading = TRUE;
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(s_ind_tw), tab_size);
    gtk_toggle_button_set_active(
        GTK_TOGGLE_BUTTON(use_tabs ? s_ind_rtabs : s_ind_rsp), TRUE);
    s_ind_loading = FALSE;
}

/* Write the CURRENT control values wherever the selection points. */
static void ind_store_from_controls(void)
{
    int      tw = (int)gtk_spin_button_get_value(GTK_SPIN_BUTTON(s_ind_tw));
    gboolean ut = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s_ind_rtabs));
    const char *key = ind_selected_key();
    if (!key) {                                /* [Default] → globals */
        g_prefs.tab_width = tw;
        g_prefs.use_tabs  = ut;
    } else {
        prefs_tab_override_set(key, tw, ut);
    }
    editor_apply_prefs();
    prefs_save();
}

static void on_tab_width(GtkSpinButton *s, gpointer d)
    { (void)s; (void)d; if (!s_ind_loading) ind_store_from_controls(); }
static void on_use_tabs(GtkToggleButton *b, gpointer d)
    { (void)d; if (!s_ind_loading && gtk_toggle_button_get_active(b)) ind_store_from_controls(); }
static void on_use_spaces(GtkToggleButton *b, gpointer d)
    { (void)d; if (!s_ind_loading && gtk_toggle_button_get_active(b)) ind_store_from_controls(); }

static void on_ind_lang_changed(GtkComboBox *c, gpointer d)
{
    (void)d;
    s_ind_row = gtk_combo_box_get_active(c);
    const char *key = ind_selected_key();
    if (!key) {                                /* [Default] */
        gtk_widget_set_visible(s_ind_defchk, FALSE);
        ind_load_controls(g_prefs.tab_width, g_prefs.use_tabs);
        ind_set_controls_enabled(TRUE);
        return;
    }
    const TabOverride *o = prefs_tab_override_for(key);
    gtk_widget_set_visible(s_ind_defchk, TRUE);
    s_ind_loading = TRUE;
    gtk_check_button_set_active(GTK_CHECK_BUTTON(s_ind_defchk), o == NULL);
    s_ind_loading = FALSE;
    ind_load_controls(o ? o->tab_size : g_prefs.tab_width,
                      o ? o->use_tabs : g_prefs.use_tabs);
    ind_set_controls_enabled(o != NULL);
}

static void on_ind_use_default(GtkCheckButton *b, gpointer d)
{
    (void)d;
    if (s_ind_loading) return;
    const char *key = ind_selected_key();
    if (!key) return;
    if (gtk_check_button_get_active(b)) {      /* checked → clear override */
        prefs_tab_override_clear(key);
        ind_load_controls(g_prefs.tab_width, g_prefs.use_tabs);
        ind_set_controls_enabled(FALSE);
        editor_apply_prefs();
        prefs_save();
    } else {                                   /* unchecked → create it */
        ind_set_controls_enabled(TRUE);
        ind_store_from_controls();
    }
}

static void on_ai_set(int v)                                      { g_prefs.auto_indent = v; prefs_save(); }
static void on_ai_none(GtkToggleButton *b, gpointer d)            { (void)d; if (gtk_toggle_button_get_active(b)) on_ai_set(AUTO_INDENT_NONE); }
static void on_ai_basic(GtkToggleButton *b, gpointer d)           { (void)d; if (gtk_toggle_button_get_active(b)) on_ai_set(AUTO_INDENT_BASIC); }
static void on_ai_adv(GtkToggleButton *b, gpointer d)             { (void)d; if (gtk_toggle_button_get_active(b)) on_ai_set(AUTO_INDENT_ADVANCED); }

static void on_ac_min(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.autocomplete_min_chars = (int)gtk_spin_button_get_value(s); prefs_save(); }
/* macOS _updateACModeControls: "brief" only matters for the function
 * list, "Ignore numbers" only for the word list. */
static GtkWidget *s_ac_brief_chk = NULL, *s_ac_ignnum_chk = NULL;
static void ac_mode_gate(void)
{
    if (s_ac_brief_chk)
        gtk_widget_set_sensitive(s_ac_brief_chk,
            g_prefs.ac_mode == 0 || g_prefs.ac_mode == 2);
    if (s_ac_ignnum_chk)
        gtk_widget_set_sensitive(s_ac_ignnum_chk,
            g_prefs.ac_mode == 1 || g_prefs.ac_mode == 2);
}

static void on_ac_mode_radio(GtkCheckButton *c, gpointer d)
{
    if (!gtk_check_button_get_active(c)) return;   /* only the new pick */
    g_prefs.ac_mode = GPOINTER_TO_INT(d);
    ac_mode_gate();
    prefs_save();
}

/* Compact matched-pair entries: stock GTK entries are ~34 px tall, a
 * head above a checkbox row — shrink them so the shared Auto-Insert
 * grid keeps checkbox-height rows. */
static void ensure_pair_entry_css(void)
{
    static gboolean done = FALSE;
    if (done) return;
    done = TRUE;
    static const char *css =
        "entry.npp-pair-entry { min-height: 20px;"
        "  padding-top: 2px; padding-bottom: 2px; }";
    GtkCssProvider *p = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(p, css);
#else
    gtk_css_provider_load_from_data(p, css, -1);   /* pre-4.12 API */
#endif
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(p), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);
}

/* Matched-pair Open/Close entries — user_data 0..2 = open, 3..5 = close.
 * A pair only takes effect when both slots are set (macOS
 * _collectAutoInsertUserPairs stores only complete pairs; here the
 * engine checks both, so partial input is simply inert). ASCII only,
 * first character used — matching Windows (< 0x80). */
static void on_ai_pair_changed(GtkEditable *e, gpointer d)
{
    int idx = GPOINTER_TO_INT(d);
    const char *t = gtk_editable_get_text(e);
    char c = (t && t[0] && !(t[0] & 0x80)) ? t[0] : 0;
    if (idx < 3) g_prefs.ai_user_open[idx]      = c;
    else         g_prefs.ai_user_close[idx - 3] = c;
    prefs_save();
}

static void on_caret_w(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.caret_width = gtk_combo_box_get_active(c) + 1; editor_apply_prefs(); prefs_save(); }
static void on_line_spacing(GtkComboBox *c, gpointer d)
{
    (void)d;
    static const int vals[] = { 10, 12, 13, 14, 15 };
    int i = gtk_combo_box_get_active(c);
    if (i < 0 || i > 4) i = 0;
    g_prefs.line_spacing10 = vals[i];
    editor_apply_prefs();
    prefs_save();
}
static void on_blink(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.caret_blink_rate = (int)gtk_spin_button_get_value(s); editor_apply_prefs(); prefs_save(); }
static void on_font_q(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.font_quality = gtk_combo_box_get_active(c); editor_apply_prefs(); prefs_save(); }

static void on_eol_set(int v)                                  { g_prefs.default_eol = v; prefs_save(); }
static void on_eol_lf(GtkToggleButton *b, gpointer d)          { (void)d; if (gtk_toggle_button_get_active(b)) on_eol_set(2); }
static void on_eol_crlf(GtkToggleButton *b, gpointer d)        { (void)d; if (gtk_toggle_button_get_active(b)) on_eol_set(0); }
static void on_eol_cr(GtkToggleButton *b, gpointer d)          { (void)d; if (gtk_toggle_button_get_active(b)) on_eol_set(1); }

static void on_enc_combo(GtkComboBox *c, gpointer d)
{
    (void)d;
    int idx = gtk_combo_box_get_active(c);
    if (idx >= 0 && idx < npp_encoding_count) {
        strncpy(g_prefs.default_encoding, npp_encodings[idx].display,
                sizeof(g_prefs.default_encoding) - 1);
        g_prefs.default_encoding[sizeof(g_prefs.default_encoding) - 1] = '\0';
    }
    prefs_save();
}

static void on_appear(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.appearance = gtk_combo_box_get_active(c); prefs_save(); }
static void on_plugin_split_routing(GtkCheckButton *b, gpointer d)
{
    (void)d;
    g_prefs.plugin_split_routing = npp_toggle_get_active(GTK_WIDGET(b));
    extern void plugin_refresh_handles(void);
    plugin_refresh_handles();          /* live: second handle on/off */
    prefs_save();
}

/* GAP-159 — six gains, same list as macOS (PrefWC:3139). */
static const int k_wheel_gains[] = { 1, 2, 3, 5, 8, 10 };
static void on_wheel_gain(GtkComboBox *c, gpointer d)
{
    (void)d;
    int i = gtk_combo_box_get_active(c);
    if (i >= 0 && i < 6) g_prefs.scroll_wheel_gain = k_wheel_gains[i];
    prefs_save();
}

static void on_toolbar_scale(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.toolbar_icon_scale = gtk_combo_box_get_active(c);
      toolbar_apply_icon_scale(g_prefs.toolbar_icon_scale);
      toolbar_refresh_icon_sizes();   /* live, like macOS */
      prefs_save(); }

static void on_edge_mode(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.edge_mode = gtk_combo_box_get_active(c); editor_apply_prefs(); prefs_save(); }
static void on_edge_col(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.edge_column = (int)gtk_spin_button_get_value(s); editor_apply_prefs(); prefs_save(); }
static void on_fold(GtkComboBox *c, gpointer d)
    { (void)d; g_prefs.fold_style = gtk_combo_box_get_active(c); editor_apply_prefs(); prefs_save(); }
static void on_pad_l(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.padding_left = (int)gtk_spin_button_get_value(s); editor_apply_prefs(); prefs_save(); }
static void on_pad_r(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.padding_right = (int)gtk_spin_button_get_value(s); editor_apply_prefs(); prefs_save(); }
static void on_max_label(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.tab_max_label_width = (int)gtk_spin_button_get_value(s); prefs_save(); }
static void on_lf_size(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.large_file_size_mb = (int)gtk_spin_button_get_value(s); prefs_save(); }
static void on_in_sel(GtkSpinButton *s, gpointer d)
    { (void)d; g_prefs.in_sel_threshold = (int)gtk_spin_button_get_value(s); prefs_save(); }

static void on_str_entry(GtkEntry *e, gpointer d)
{
    /* d is a pointer to one of the char[] fields with capacity stashed
     * in the entry's "buflen" data. */
    char *dst = (char *)d;
    size_t cap = (size_t)GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(e), "buflen"));
    if (!cap || !dst) return;
    const char *txt = gtk_entry_get_text(e);
    strncpy(dst, txt ? txt : "", cap - 1);
    dst[cap - 1] = '\0';
    prefs_save();
}

/* GAP-146 — trampoline: entry "changed" → re-apply editor prefs. */
static void on_word_chars_changed(GtkEntry *e, gpointer d)
{
    (void)e; (void)d;
    editor_apply_prefs();
}

static GtkWidget *str_row(GtkWidget *grid, int r, const char *label,
                          char *field, size_t cap)
{
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(e), field);
    gtk_entry_set_max_length(GTK_ENTRY(e), (int)(cap - 1));
    g_object_set_data(G_OBJECT(e), "buflen", GUINT_TO_POINTER((guint)cap));
    g_signal_connect(e, "changed", G_CALLBACK(on_str_entry), field);
    gtk_widget_set_hexpand(e, TRUE);
    GtkWidget *lbl = gtk_label_new(i18n_translate(label));
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), lbl, 0, r, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), e,   1, r, 1, 1);
    return e;
}

static GtkWidget *s_backup_interval_spin = NULL;

static void on_backup_enabled(GtkToggleButton *b, gpointer d)
{
    (void)d;
    g_prefs.backup_enabled = gtk_toggle_button_get_active(b);
    if (s_backup_interval_spin)
        gtk_widget_set_sensitive(s_backup_interval_spin, g_prefs.backup_enabled);
    backup_restart_timer();
    prefs_save();
}

static void on_backup_interval(GtkSpinButton *s, gpointer d)
{
    (void)d;
    g_prefs.backup_interval_secs = (int)gtk_spin_button_get_value(s);
    backup_restart_timer();
    prefs_save();
}

/* ------------------------------------------------------------------ */
/* Page builders                                                       */
/* ------------------------------------------------------------------ */

/* Localization — pick the UI language (Preferences > General). The
 * choice persists; i18n_set_language() reloads the translation tables so
 * dialogs opened afterwards use it (the menu bar updates on next launch). */
static gboolean prefs_rebuild_idle(gpointer u);   /* fwd — defined below */
static void on_ui_language(GtkComboBox *c, gpointer d)
{
    (void)d;
    int idx = gtk_combo_box_get_active(c);
    const char *stem = i18n_language_stem(idx);
    if (!stem) return;
    g_strlcpy(g_prefs.ui_language, stem, sizeof(g_prefs.ui_language));
    prefs_save();
    i18n_set_language(stem);
    /* Retranslate the menu bar in place — no restart needed (#7). */
    extern void main_retranslate_menu(void);
    main_retranslate_menu();
    /* The prefs dialog itself is a cached singleton built with the OLD
     * language — rebuild and re-present it (idle: we are inside a
     * handler of a widget that lives in that dialog). */
    g_idle_add(prefs_rebuild_idle, NULL);
}

static GtkWidget *page_general(void)
{
    /* Trimmed to match macOS General page: localization / title-bar /
     * status-bar / session memory. Tab Bar, Dark Mode, and the misc
     * toggles now have dedicated pages so the user can find them where
     * macOS users expect. */
    GtkWidget *g = make_grid();
    int r = 0;

    /* Localization: native names of every localization/*.xml file. */
    GtkWidget *lang = gtk_combo_box_text_new();
    int lsel = 0, lcount = i18n_language_count();
    for (int i = 0; i < lcount; i++) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(lang),
                                       i18n_language_name(i));
        if (g_prefs.ui_language[0] &&
            g_strcmp0(i18n_language_stem(i), g_prefs.ui_language) == 0)
            lsel = i;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(lang), lsel);
    g_signal_connect(lang, "changed", G_CALLBACK(on_ui_language), NULL);
    row(g, r++, "Language:", lang);

    make_check(g, r++, "Show status bar",                        g_prefs.show_status_bar,         G_CALLBACK(on_status_visible));
    make_check(g, r++, "Show full file path in title bar",       g_prefs.show_full_path_in_title, G_CALLBACK(on_full_path));
    make_check(g, r++, "Remember current session for next launch",               g_prefs.remember_session,        G_CALLBACK(on_remember_sess));

    /* GAP-70 — Tahoe-inspired section, mirroring the macOS General pane
     * layout. "-inspired" on Linux: there is no actual Tahoe/Liquid Glass
     * here, only our flat interpretation. Restart-gated. */
    GtkWidget *th = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(th), "Tahoe");
    gtk_widget_set_halign(th, GTK_ALIGN_START);
    gtk_widget_set_margin_top(th, 8);
    gtk_grid_attach(GTK_GRID(g), th, 0, r++, 2, 1);
    {   /* GAP-199(b) — macOS PreferencesWindowController.mm:1025:
         * translate the historical catalog literal so row 90362 still
         * resolves in every language, then strip the " (Beta)" tail
         * from the RESOLVED string for display. */
        char *tl =
            g_strdup(i18n_translate("Switch to the New Tahoe look (Beta)"));
        for (char *beta; (beta = strstr(tl, " (Beta)")) != NULL; )
            memmove(beta, beta + 7, strlen(beta + 7) + 1);
        GtkWidget *c = gtk_check_button_new_with_label(tl);
        g_free(tl);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c),
                                     g_prefs.appearance_style == 1);
        gtk_grid_attach(GTK_GRID(g), c, 0, r++, 2, 1);
        g_signal_connect(c, "toggled", G_CALLBACK(on_modern_style), NULL);
    }
    GtkWidget *tn = gtk_label_new(i18n_translate(
        "The new Tahoe look will be applied after you restart Nextpad++."));
    gtk_widget_set_halign(tn, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), tn, 0, r++, 2, 1);

    /* GAP-107 — Updates, mirroring the macOS General pane group
     * (PreferencesWindowController.mm:771). Off also silences the
     * automatic card; the menu command always checks regardless. */
    GtkWidget *uh = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(uh), "Updates");
    gtk_widget_set_halign(uh, GTK_ALIGN_START);
    gtk_widget_set_margin_top(uh, 8);
    gtk_grid_attach(GTK_GRID(g), uh, 0, r++, 2, 1);
    make_check(g, r++, "Automatically check for updates",
               g_prefs.auto_check_updates, G_CALLBACK(on_auto_check_upd));

    return g;
}

static GtkWidget *page_tab_bar(void)
{
    /* Tab Bar — checkboxes + Max tab label width spin (macOS Tab Bar
     * page, PreferencesWindowController.mm:1101). */
    GtkWidget *g = make_grid();
    int r = 0;
    make_check(g, r++, "Show close button on tabs",      g_prefs.tab_close_button,      G_CALLBACK(on_tab_close_btn));
    make_check(g, r++, "Double-click to close tab",      g_prefs.double_click_tab_close, G_CALLBACK(on_tab_dclose));
    /* y2m.9 — Windows IDC_CHECK_TAB_LAST_EXIT (row 6121), macOS 5ac183f. */
    make_check(g, r++, "Exit on close the last tab",     g_prefs.exit_on_close_last_tab, G_CALLBACK(on_tab_last_exit));
    make_check(g, r++, "Wrap tabs to multiple lines",    g_prefs.tab_bar_wrap,          G_CALLBACK(on_tab_wrap));
    make_check(g, r++, "Tab size follows document zoom", g_prefs.tab_follow_zoom,       G_CALLBACK(on_tab_follow_zoom));
    make_check(g, r++, "Hide tab bar",                   g_prefs.hide_tab_bar,          G_CALLBACK(on_hide_tab_bar));

    GtkWidget *ml = gtk_spin_button_new_with_range(40, 1000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(ml), g_prefs.tab_max_label_width);
    row(g, r++, "Max tab width (pixels):", ml);
    g_signal_connect(ml, "value-changed", G_CALLBACK(on_max_label), NULL);
    return g;
}

/* Dark Mode radio handlers — three buttons sharing one group. All three
 * route through theme_set_and_apply(), the single seam shared with the
 * Settings → Appearance menu (it persists the pref and re-applies the
 * WHOLE appearance: GtkSettings incl. the light-variant theme-name swap,
 * the user's theme preset, editors, Modern CSS, tab/toolbar chrome).
 * A local shortcut here once skipped the Modern CSS reload, leaving the
 * toolbar/tab-strip/status-bar in the old palette until restart.
 * Mirrors macOS _darkModeRadioChanged: at PreferencesWindowController.mm
 * lines 1242-1264.                                                       */
static void on_dm_auto (GtkToggleButton *b, gpointer d) { (void)d; if (gtk_toggle_button_get_active(b)) theme_set_and_apply(THEME_AUTO);  }
static void on_dm_light(GtkToggleButton *b, gpointer d) { (void)d; if (gtk_toggle_button_get_active(b)) theme_set_and_apply(THEME_LIGHT); }
static void on_dm_dark (GtkToggleButton *b, gpointer d) { (void)d; if (gtk_toggle_button_get_active(b)) theme_set_and_apply(THEME_DARK);  }

static GtkWidget *page_dark_mode(void)
{
    /* Dark Mode — 3 radios matching macOS PreferencesWindowController.mm:
     * 1218 (Auto/Light/Dark). Applies live via theme_set_and_apply. */
    GtkWidget *g = make_grid();
    int r = 0;
    GtkWidget *header = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(header), "Appearance");
    gtk_widget_set_halign(header, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), header, 0, r++, 2, 1);

    GtkWidget *a = gtk_radio_button_new_with_label(NULL, i18n_translate("Auto (Follow System)"));
    GtkWidget *l = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(a), i18n_translate("Light"));
    GtkWidget *d = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(a), i18n_translate("Dark"));
    if      (g_prefs.appearance == 0) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a), TRUE);
    else if (g_prefs.appearance == 1) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(l), TRUE);
    else                              gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d), TRUE);
    g_signal_connect(a, "toggled", G_CALLBACK(on_dm_auto),  NULL);
    g_signal_connect(l, "toggled", G_CALLBACK(on_dm_light), NULL);
    g_signal_connect(d, "toggled", G_CALLBACK(on_dm_dark),  NULL);
    gtk_grid_attach(GTK_GRID(g), a, 0, r++, 2, 1);
    gtk_grid_attach(GTK_GRID(g), l, 0, r++, 2, 1);
    gtk_grid_attach(GTK_GRID(g), d, 0, r++, 2, 1);

    GtkWidget *note = gtk_label_new(i18n_translate(
        "Applies immediately. Panels already open keep their old title-bar "
        "shade until reopened."));
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_widget_set_margin_top(note, 8);
    gtk_grid_attach(GTK_GRID(g), note, 0, r++, 2, 1);
    return g;
}

static GtkWidget *page_auto_completion(void)
{
    /* Auto-Completion — mirrors macOS _buildAutoCompletionPage: a
     * TWO-COLUMN top area (left: enable + mode radios + brief + func
     * params; right: From-N + Insert Selection + Ignore numbers) and a
     * two-column Auto-Insert area (checkbox pairs | 3 user-defined
     * matched pairs with Open/Close fields). Labels use the exact
     * macOS/Windows English so the GAP-182 harvest localizes them. */
    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(outer, 12);
    gtk_widget_set_margin_end(outer, 12);
    gtk_widget_set_margin_top(outer, 12);
    gtk_widget_set_margin_bottom(outer, 12);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 32);
    gtk_box_append(GTK_BOX(outer), top);

    /* ── top left ── */
    GtkWidget *gl = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(gl), 8);
    gtk_grid_set_column_spacing(GTK_GRID(gl), 12);
    gtk_box_append(GTK_BOX(top), gl);
    int rl = 0;
    make_check(gl, rl++, "Enable auto-completion on each input",
        g_prefs.autocomplete_enabled, G_CALLBACK(on_ac_enable));

    /* Completion mode — RADIOS like macOS/Windows (was a combo). */
    {
        static const char *kModes[3] = {
            "Function completion", "Word completion",
            "Function and word completion" };
        GtkWidget *first = NULL;
        int active = (g_prefs.ac_mode >= 0 && g_prefs.ac_mode <= 2)
                   ? g_prefs.ac_mode : 2;
        for (int i = 0; i < 3; i++) {
            GtkWidget *rb =
                gtk_check_button_new_with_label(i18n_translate(kModes[i]));
            if (first)
                gtk_check_button_set_group(GTK_CHECK_BUTTON(rb),
                                           GTK_CHECK_BUTTON(first));
            else first = rb;
            gtk_widget_set_margin_start(rb, 20);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(rb), i == active);
            gtk_grid_attach(GTK_GRID(gl), rb, 0, rl++, 2, 1);
            g_signal_connect(rb, "toggled",
                             G_CALLBACK(on_ac_mode_radio), GINT_TO_POINTER(i));
        }
    }
    s_ac_brief_chk = make_check(gl, rl++, "Make auto-completion list brief",
        g_prefs.ac_brief, G_CALLBACK(on_ac_brief));
    make_check(gl, rl++, "Function parameters hint on input",
        g_prefs.func_params_hint, G_CALLBACK(on_fph));

    /* ── top right ── */
    GtkWidget *gr = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(gr), 8);
    gtk_grid_set_column_spacing(GTK_GRID(gr), 6);
    gtk_box_append(GTK_BOX(top), gr);
    int rr = 0;
    {
        /* "From [N] th character" — one inline row (macOS/Windows split
         * strings 6811/6813, so both halves localize). */
        GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_box_append(GTK_BOX(hb), gtk_label_new(i18n_translate("From")));
        GtkWidget *m = gtk_spin_button_new_with_range(1, 9, 1);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(m),
                                  g_prefs.autocomplete_min_chars);
        g_signal_connect(m, "value-changed", G_CALLBACK(on_ac_min), NULL);
        gtk_box_append(GTK_BOX(hb), m);
        gtk_box_append(GTK_BOX(hb),
                       gtk_label_new(i18n_translate("th character")));
        gtk_grid_attach(GTK_GRID(gr), hb, 0, rr++, 2, 1);
    }
    GtkWidget *ins_hdr = gtk_label_new(i18n_translate("Insert Selection:"));
    gtk_widget_set_halign(ins_hdr, GTK_ALIGN_START);
    gtk_widget_set_margin_top(ins_hdr, 6);
    gtk_grid_attach(GTK_GRID(gr), ins_hdr, 0, rr++, 2, 1);
    {
        GtkWidget *c = make_check(gr, rr++, "TAB",
            g_prefs.ac_insert_tab,   G_CALLBACK(on_ac_insert_tab));
        gtk_widget_set_margin_start(c, 20);
        c = make_check(gr, rr++, "ENTER",
            g_prefs.ac_insert_enter, G_CALLBACK(on_ac_insert_enter));
        gtk_widget_set_margin_start(c, 20);
    }
    s_ac_ignnum_chk = make_check(gr, rr++, "Ignore numbers",
        g_prefs.ac_ignore_numbers, G_CALLBACK(on_ac_ignore_numbers));
    ac_mode_gate();

    /* ── Auto-Insert (bold header, macOS layout) ── */
    GtkWidget *hdr = gtk_label_new(NULL);
    {
        char *mk = g_markup_printf_escaped("<b>%s</b>",
                                           i18n_translate("Auto-Insert"));
        gtk_label_set_markup(GTK_LABEL(hdr), mk);
        g_free(mk);
    }
    gtk_widget_set_halign(hdr, GTK_ALIGN_START);
    gtk_widget_set_margin_top(hdr, 14);
    gtk_box_append(GTK_BOX(outer), hdr);

    /* ONE shared grid — side-by-side grids can never share row heights,
     * which left the checkbox rows floating between the taller entry
     * rows. Columns: check | check | pair label | Open | Close; row 0
     * holds the Open/Close headers, rows 1-3 pair a checkbox row with
     * its matched-pair row (the macOS layout). Entries get a compact
     * CSS class so a row stays checkbox-tall. */
    ensure_pair_entry_css();
    GtkWidget *ga = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(ga), 6);
    gtk_grid_set_column_spacing(GTK_GRID(ga), 24);
    gtk_widget_set_margin_top(ga, 8);
    gtk_box_append(GTK_BOX(outer), ga);
    {
        GtkWidget *oh = gtk_label_new(i18n_translate("Open"));
        GtkWidget *ohc = gtk_label_new(i18n_translate("Close"));
        gtk_grid_attach(GTK_GRID(ga), oh,  3, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(ga), ohc, 4, 0, 1, 1);

        struct { const char *lbl; gboolean on; GCallback cb; int col, row; }
        k[6] = {
            { "(",  g_prefs.ai_parens,   G_CALLBACK(on_ai_parens),   0, 1 },
            { "[",  g_prefs.ai_brackets, G_CALLBACK(on_ai_brackets), 0, 2 },
            { "{",  g_prefs.ai_braces,   G_CALLBACK(on_ai_braces),   0, 3 },
            { "\"", g_prefs.ai_dquotes,  G_CALLBACK(on_ai_dquotes),  1, 1 },
            { "'",  g_prefs.ai_quotes,   G_CALLBACK(on_ai_quotes),   1, 2 },
            { "html/xml close tag",
                    g_prefs.ai_html,     G_CALLBACK(on_ai_html),     1, 3 },
        };
        for (int i = 0; i < 6; i++) {
            GtkWidget *c =
                gtk_check_button_new_with_label(i18n_translate(k[i].lbl));
            gtk_check_button_set_active(GTK_CHECK_BUTTON(c), k[i].on);
            gtk_widget_set_valign(c, GTK_ALIGN_CENTER);
            g_signal_connect(c, "toggled", k[i].cb, NULL);
            gtk_grid_attach(GTK_GRID(ga), c, k[i].col, k[i].row, 1, 1);
        }

        static const char *kPair[3] =
            { "Matched pair 1:", "Matched pair 2:", "Matched pair 3:" };
        for (int i = 0; i < 3; i++) {
            GtkWidget *lbl = gtk_label_new(i18n_translate(kPair[i]));
            gtk_widget_set_halign(lbl, GTK_ALIGN_END);
            gtk_widget_set_margin_start(lbl, 32);
            gtk_grid_attach(GTK_GRID(ga), lbl, 2, i + 1, 1, 1);
            for (int oc = 0; oc < 2; oc++) {
                char cur = oc ? g_prefs.ai_user_close[i]
                              : g_prefs.ai_user_open[i];
                GtkWidget *e = gtk_entry_new();
                gtk_entry_set_max_length(GTK_ENTRY(e), 1);
                gtk_editable_set_width_chars(GTK_EDITABLE(e), 2);
                gtk_entry_set_alignment(GTK_ENTRY(e), 0.5f);
                gtk_widget_add_css_class(e, "npp-pair-entry");
                gtk_widget_set_valign(e, GTK_ALIGN_CENTER);
                if (cur) {
                    char s[2] = { cur, 0 };
                    gtk_editable_set_text(GTK_EDITABLE(e), s);
                }
                g_signal_connect(e, "changed",
                    G_CALLBACK(on_ai_pair_changed),
                    GINT_TO_POINTER(oc ? i + 3 : i));
                gtk_grid_attach(GTK_GRID(ga), e, oc + 3, i + 1, 1, 1);
            }
        }
    }
    return outer;
}

static GtkWidget *page_misc(void)
{
    /* MISC. — collects checkboxes that macOS groups here, plus the
     * toolbar-icon-size dropdown (PreferencesWindowController.mm:1620). */
    GtkWidget *g = make_grid();
    int r = 0;
    make_check(g, r++, "Mute all sounds",                        g_prefs.mute_sounds,           G_CALLBACK(on_mute));
    /* GAP-27 — labels match macOS for locale-string reuse. */
    GtkWidget *fad = make_check(g, r++, "File Status Auto-Detection", g_prefs.file_auto_detect,   G_CALLBACK(on_file_autodetect));
    GtkWidget *fus = make_check(g, r++, "Update silently",           g_prefs.file_update_silently,G_CALLBACK(on_file_silent));
    gtk_widget_set_margin_start(fus, 20);
    gtk_widget_set_sensitive(fus, g_prefs.file_auto_detect);
    g_object_set_data(G_OBJECT(fad), "npp-dependent", fus);
    make_check(g, r++, "Confirm before Save All",                g_prefs.save_all_confirm,      G_CALLBACK(on_save_all_conf));
    make_check(g, r++, "Reverse default date/time order",        g_prefs.date_time_reverse,     G_CALLBACK(on_date_reverse));
    make_check(g, r++, "Keep absent file entries in session",    g_prefs.keep_absent_session,   G_CALLBACK(on_keep_absent));
    make_check(g, r++, "Remember panel visibility across sessions", g_prefs.panel_keep_state,   G_CALLBACK(on_panel_keep));
    /* GAP-135 — label matches macOS (.mm:3072) for locale-string reuse. */
    make_check(g, r++, "Use XML-based function list parsers",    g_prefs.funclist_use_xml,      G_CALLBACK(on_funclist_xml));
    /* GAP-160 — macOS MISC (.mm:3073). */
    make_check(g, r++, "Route plugin messages to split view editors", g_prefs.plugin_split_routing, G_CALLBACK(on_plugin_split_routing));

    GtkWidget *tb = gtk_combo_box_text_new();
    /* 6-step % scale matching macOS PreferencesWindowController.mm:1656.
     * The persisted int is an index 0..5; toolbar.c maps each index to
     * a multiplier in pickScales[]. */
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("50%"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("75%"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("90%"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("100% (Default)"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("125%"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(tb), i18n_translate("150%"));
    int idx = g_prefs.toolbar_icon_scale;
    if (idx < 0 || idx > 5) idx = 3;   /* 100 % default if out of range */
    gtk_combo_box_set_active(GTK_COMBO_BOX(tb), idx);
    row(g, r++, "Toolbar icon size:", tb);
    g_signal_connect(tb, "changed", G_CALLBACK(on_toolbar_scale), NULL);

    /* GAP-159 — macOS MISC "Mouse wheel scroll speed" (PrefWC:3129). */
    GtkWidget *wg = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("1× (off)"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("2×"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("3×"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("5×"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("8×"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(wg), i18n_translate("10×"));
    int wi = 0;
    for (int k = 0; k < 6; k++)
        if (k_wheel_gains[k] == g_prefs.scroll_wheel_gain) { wi = k; break; }
    gtk_combo_box_set_active(GTK_COMBO_BOX(wg), wi);
    row(g, r++, "Mouse wheel scroll speed:", wg);
    g_signal_connect(wg, "changed", G_CALLBACK(on_wheel_gain), NULL);
    return g;
}

static GtkWidget *page_editor(void)
{
    /* Field placement now matches macOS PreferencesWindowController.mm
     * _buildEditorPage (line ~640). Line-number, EOL, whitespace and
     * bookmark margin toggles live on the Editor tab there, even though
     * the underlying margin code is shared with the Margins tab. */
    GtkWidget *g = make_grid();
    int r = 0;

    /* Top group — view checkboxes (mirrors macOS preferences02.png). */
    make_check(g, r++, "Show line numbers",                     g_prefs.show_line_numbers,      G_CALLBACK(on_show_ln));
    make_check(g, r++, "Word wrap",                             g_prefs.word_wrap,              G_CALLBACK(on_word_wrap));
    make_check(g, r++, "Show Indent Guide",                    g_prefs.show_indent_guides,     G_CALLBACK(on_show_indent_guides));
    /* GAP-119 — sits right under Word wrap, as on macOS. */
    make_check(g, r++, "CJK-friendly word wrap",                g_prefs.cjk_wrap,               G_CALLBACK(on_cjk_wrap));
    make_check(g, r++, "Highlight current line",                g_prefs.highlight_current_line, G_CALLBACK(on_hl_line));
    make_check(g, r++, "Enable virtual space",                  g_prefs.virtual_space,          G_CALLBACK(on_virt_space));
    make_check(g, r++, "Scroll beyond last line",               g_prefs.scroll_beyond_last_line,G_CALLBACK(on_scroll_past));
    make_check(g, r++, "Copy/cut line without selection",       g_prefs.copy_line_no_selection, G_CALLBACK(on_copy_line));
    make_check(g, r++, "Right-click keeps selection",           g_prefs.right_click_keeps_sel,  G_CALLBACK(on_rmb_keep));
    make_check(g, r++, "Disable selected text drag-drop",       g_prefs.disable_text_drag_drop, G_CALLBACK(on_no_drag));
    make_check(g, r++, "Show bookmark margin",                  g_prefs.show_bookmark_margin,   G_CALLBACK(on_show_bm));
    make_check(g, r++, "Show EOL markers",                      g_prefs.show_eol,               G_CALLBACK(on_show_eol));
    make_check(g, r++, "Show whitespace",                       g_prefs.show_whitespace,        G_CALLBACK(on_show_ws));

    /* Caret + font-quality group below (macOS preferences02.png bottom). */
    GtkWidget *cw = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cw), i18n_translate("Thin (1px)"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cw), i18n_translate("Medium (2px)"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cw), i18n_translate("Thick (3px)"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(cw), g_prefs.caret_width - 1);
    row(g, r++, "Caret width:", cw);

    /* Line spacing presets (macOS #149). */
    GtkWidget *ls = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ls), i18n_translate("1.0 (default)"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ls), i18n_translate("1.2"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ls), i18n_translate("1.3"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ls), i18n_translate("1.4"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ls), i18n_translate("1.5"));
    {
        int idx = 0;
        switch (g_prefs.line_spacing10) {
        case 12: idx = 1; break;
        case 13: idx = 2; break;
        case 14: idx = 3; break;
        case 15: idx = 4; break;
        }
        gtk_combo_box_set_active(GTK_COMBO_BOX(ls), idx);
    }
    row(g, r++, "Line spacing:", ls);
    g_signal_connect(ls, "changed", G_CALLBACK(on_line_spacing), NULL);
    g_signal_connect(cw, "changed", G_CALLBACK(on_caret_w), NULL);

    GtkWidget *bl = gtk_spin_button_new_with_range(0, 2000, 50);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(bl), g_prefs.caret_blink_rate);
    row(g, r++, "Caret blink rate (ms):", bl);
    g_signal_connect(bl, "value-changed", G_CALLBACK(on_blink), NULL);

    GtkWidget *fq = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fq), i18n_translate("Default"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fq), i18n_translate("None"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fq), i18n_translate("Antialiased"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fq), i18n_translate("LCD Optimized"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(fq), g_prefs.font_quality);
    row(g, r++, "Font rendering:", fq);
    g_signal_connect(fq, "changed", G_CALLBACK(on_font_q), NULL);

    /* Spell-check stays here — Auto-Completion has its own page. */
    GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_grid_attach(GTK_GRID(g), sep, 0, r++, 2, 1);
    make_check(g, r++, "Spell check while typing", g_prefs.spell_check, G_CALLBACK(on_spell));

    return g;
}

static GtkWidget *page_indentation(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    /* GAP-158 — per-language Indent Settings (macOS PrefWC:1624-1652).
     * [Default] edits the global pair; a language row edits its
     * TabCustom override, guarded by "Use default value". */
    GtkWidget *lc = gtk_combo_box_text_new();
    {   /* npplnx-5g7 — brackets composed around the catalog row (6248,
         * pinned in i18n.c): "[Default]" itself has no catalog row. */
        gchar *defrow = g_strdup_printf("[%s]", i18n_translate("Default"));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(lc), defrow);
        g_free(defrow);
    }
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(lc), i18n_translate("Normal text"));
    for (int i = 0; ; i++) {
        const char *disp = main_lang_entry(i, NULL);
        if (!disp) break;
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(lc), disp);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(lc), 0);
    row(g, r++, "Indent Settings:", lc);

    s_ind_defchk = make_check(g, r++, "Use default value", TRUE,
                              G_CALLBACK(on_ind_use_default));
    gtk_widget_set_visible(s_ind_defchk, FALSE);   /* hidden on [Default] */

    GtkWidget *tw = gtk_spin_button_new_with_range(1, 16, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(tw), g_prefs.tab_width);
    row(g, r++, "Indent size:", tw);
    g_signal_connect(tw, "value-changed", G_CALLBACK(on_tab_width), NULL);

    GtkWidget *rtabs = gtk_radio_button_new_with_label(NULL, i18n_translate("Tab character"));
    GtkWidget *rsp   = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(rtabs), i18n_translate("Space character(s)"));
    if (g_prefs.use_tabs) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(rtabs), TRUE);
    else                  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(rsp),   TRUE);
    s_ind_tw = tw; s_ind_rtabs = rtabs; s_ind_rsp = rsp;
    s_ind_row = 0;
    g_signal_connect(lc, "changed", G_CALLBACK(on_ind_lang_changed), NULL);
    GtkWidget *ibx = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_add(GTK_CONTAINER(ibx), rtabs);
    gtk_container_add(GTK_CONTAINER(ibx), rsp);
    row(g, r++, "Indent using:", ibx);
    g_signal_connect(rtabs, "toggled", G_CALLBACK(on_use_tabs),   NULL);
    g_signal_connect(rsp,   "toggled", G_CALLBACK(on_use_spaces), NULL);

    GtkWidget *an = gtk_radio_button_new_with_label(NULL, i18n_translate("None"));
    GtkWidget *ab = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(an), i18n_translate("Basic"));
    GtkWidget *aa = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(an), i18n_translate("Advanced (detect blocks)"));
    if      (g_prefs.auto_indent == AUTO_INDENT_NONE)     gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(an), TRUE);
    else if (g_prefs.auto_indent == AUTO_INDENT_ADVANCED) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(aa), TRUE);
    else                                                  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ab), TRUE);
    GtkWidget *abx = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_add(GTK_CONTAINER(abx), an);
    gtk_container_add(GTK_CONTAINER(abx), ab);
    gtk_container_add(GTK_CONTAINER(abx), aa);
    row(g, r++, "Auto-indent:", abx);
    g_signal_connect(an, "toggled", G_CALLBACK(on_ai_none),  NULL);
    g_signal_connect(ab, "toggled", G_CALLBACK(on_ai_basic), NULL);
    g_signal_connect(aa, "toggled", G_CALLBACK(on_ai_adv),   NULL);

    make_check(g, r++, "Backspace key removes one indent level", g_prefs.backspace_unindent, G_CALLBACK(on_bs_unindent));
    /* GAP-41 — label matches macOS for locale-string reuse. */
    make_check(g, r++, "Column selection switches to multi-editing", g_prefs.column_sel_to_multi_edit, G_CALLBACK(on_colsel_medit));

    return g;
}

static GtkWidget *page_margins(void)
{
    /* Margins tab now hosts only the numeric / dropdown controls — the
     * boolean "Show …" toggles moved to the Editor page to match macOS
     * (PreferencesWindowController.mm:1135). */
    GtkWidget *g = make_grid();
    int r = 0;

    make_check(g, r++, "Dynamic line number width", g_prefs.line_num_dyn_width, G_CALLBACK(on_ln_dyn));

    GtkWidget *em = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(em), i18n_translate("Off"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(em), i18n_translate("Line"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(em), i18n_translate("Background"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(em), g_prefs.edge_mode);
    row(g, r++, "Vertical edge:", em);
    g_signal_connect(em, "changed", G_CALLBACK(on_edge_mode), NULL);

    GtkWidget *ec = gtk_spin_button_new_with_range(1, 500, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(ec), g_prefs.edge_column);
    row(g, r++, "Edge column:", ec);
    g_signal_connect(ec, "value-changed", G_CALLBACK(on_edge_col), NULL);

    GtkWidget *fs = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fs), i18n_translate("Box tree"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fs), i18n_translate("Circle tree"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fs), i18n_translate("Arrow"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fs), i18n_translate("Simple +/-"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(fs), i18n_translate("None"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(fs), g_prefs.fold_style);
    row(g, r++, "Fold style:", fs);
    g_signal_connect(fs, "changed", G_CALLBACK(on_fold), NULL);

    GtkWidget *pl = gtk_spin_button_new_with_range(0, 50, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(pl), g_prefs.padding_left);
    row(g, r++, "Padding left (px):", pl);
    g_signal_connect(pl, "value-changed", G_CALLBACK(on_pad_l), NULL);

    GtkWidget *pr = gtk_spin_button_new_with_range(0, 50, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(pr), g_prefs.padding_right);
    row(g, r++, "Padding right (px):", pr);
    g_signal_connect(pr, "value-changed", G_CALLBACK(on_pad_r), NULL);

    return g;
}

static GtkWidget *page_new_document(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    GtkWidget *lf = gtk_radio_button_new_with_label(NULL, i18n_translate("Unix (LF)"));
    GtkWidget *cl = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(lf), i18n_translate("Windows (CRLF)"));
    GtkWidget *cr = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(lf), i18n_translate("Old Mac (CR)"));
    switch (g_prefs.default_eol) {
    case 0:  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cl), TRUE); break;
    case 1:  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cr), TRUE); break;
    default: gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(lf), TRUE); break;
    }
    GtkWidget *eb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_add(GTK_CONTAINER(eb), lf);
    gtk_container_add(GTK_CONTAINER(eb), cl);
    gtk_container_add(GTK_CONTAINER(eb), cr);
    row(g, r++, "Default line ending:", eb);
    g_signal_connect(lf, "toggled", G_CALLBACK(on_eol_lf),   NULL);
    g_signal_connect(cl, "toggled", G_CALLBACK(on_eol_crlf), NULL);
    g_signal_connect(cr, "toggled", G_CALLBACK(on_eol_cr),   NULL);

    GtkWidget *enc = gtk_combo_box_text_new();
    int active_enc = 0;
    for (int i = 0; i < npp_encoding_count; i++) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(enc), npp_encodings[i].display);
        if (strcmp(npp_encodings[i].display, g_prefs.default_encoding) == 0)
            active_enc = i;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(enc), active_enc);
    row(g, r++, "Default encoding:", enc);
    g_signal_connect(enc, "changed", G_CALLBACK(on_enc_combo), NULL);

    str_row(g, r++, "Default language (empty = none):",
            g_prefs.default_language, sizeof(g_prefs.default_language));

    return g;
}

static GtkWidget *page_searching(void)
{
    /* Field order matches macOS preferences10.png: smart-highlight
     * checkboxes at the top, then fill-find, mono-font, confirm/replace
     * flags, then in-selection threshold. */
    GtkWidget *g = make_grid();
    int r = 0;

    make_check(g, r++, "Enable smart highlighting",          g_prefs.smart_highlight,           G_CALLBACK(on_smart_hilite));
    make_check(g, r++, "Smart highlighting: match case",     g_prefs.smart_hilite_case,         G_CALLBACK(on_smart_case));
    make_check(g, r++, "Smart highlighting: whole word only",g_prefs.smart_hilite_word,         G_CALLBACK(on_smart_word));
    make_check(g, r++, "Fill find field with selected text", g_prefs.fill_find_with_selection,  G_CALLBACK(on_fill_find));
    make_check(g, r++, "Use monospaced font in Find dialog", g_prefs.mono_font_find,            G_CALLBACK(on_mono_find));
    make_check(g, r++, "Confirm Replace All in open documents", g_prefs.confirm_replace_all,    G_CALLBACK(on_conf_rep));
    make_check(g, r++, "Replace: don't move to next occurrence", g_prefs.replace_and_stop,      G_CALLBACK(on_rep_stop));
    /* GAP-24 — label matches macOS for locale-string reuse. */
    make_check(g, r++, "Use Boost Regex mode (multi-line; restart to apply)",
               g_prefs.use_boost_regex, G_CALLBACK(on_boost_regex));

    GtkWidget *is = gtk_spin_button_new_with_range(0, 1000000, 100);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(is), g_prefs.in_sel_threshold);
    row(g, r++, "In-selection auto-check threshold (bytes):", is);
    g_signal_connect(is, "value-changed", G_CALLBACK(on_in_sel), NULL);

    str_row(g, r++, "Set your search engine here:",
            g_prefs.search_engine_url, sizeof(g_prefs.search_engine_url));

    return g;
}

static GtkWidget *page_delimiter(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    str_row(g, r++, "Open",  g_prefs.delim_open,  sizeof(g_prefs.delim_open));
    str_row(g, r++, "Close", g_prefs.delim_close, sizeof(g_prefs.delim_close));
    make_check(g, r++, "Select across the entire document", g_prefs.delim_entire_doc, G_CALLBACK(on_delim_doc));

    GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_grid_attach(GTK_GRID(g), sep, 0, r++, 2, 1);
    GtkWidget *lb = gtk_label_new(i18n_translate("Word character list"));
    gtk_widget_set_halign(lb, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), lb, 0, r++, 2, 1);

    make_check(g, r++, "Use default Word character list as it is", g_prefs.word_chars_use_default, G_CALLBACK(on_wc_default));
    {
        GtkWidget *e = str_row(g, r++, "Extra word chars:",
                               g_prefs.word_chars, sizeof(g_prefs.word_chars));
        /* GAP-146 — re-apply live; runs after str_row's own handler has
         * copied the text into g_prefs.word_chars. */
        g_signal_connect_after(e, "changed",
                               G_CALLBACK(on_word_chars_changed), NULL);
    }

    return g;
}

/* GAP-37 — Cloud and Link page (Link half; the Cloud seam is GAP-17).
 * Layout and labels mirror macOS _buildCloudLinkPage. */
/* GAP-46/47 — Preferences ▸ Toolbar (macOS a2ee1ab / fbf4a86). */
static void toolbar_live_apply(void)
{
    prefs_save();
    toolbar_apply_theme();   /* reloads every icon through load_icon() */
}

static void on_tbc_mode(GtkToggleButton *b, gpointer mode)
{
    if (!npp_toggle_get_active(GTK_WIDGET(b))) return;
    g_prefs.toolbar_color_mode = GPOINTER_TO_INT(mode);
    toolbar_live_apply();
}

static void on_tbc_choice(GtkToggleButton *b, gpointer choice)
{
    if (!npp_toggle_get_active(GTK_WIDGET(b))) return;
    g_prefs.toolbar_color_choice = GPOINTER_TO_INT(choice);
    toolbar_live_apply();
}

static void on_tbc_custom(GtkColorButton *cb, gpointer u)
{
    (void)u;
    GdkRGBA c;
    gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(cb), &c);
    snprintf(g_prefs.toolbar_color_custom,
             sizeof(g_prefs.toolbar_color_custom), "#%02X%02X%02X",
             (int)(c.red * 255), (int)(c.green * 255), (int)(c.blue * 255));
    if (g_prefs.toolbar_color_choice == 8) toolbar_live_apply();
    else prefs_save();
}

static void on_tbc_plugins(GtkToggleButton *b, gpointer u)
{
    (void)u;
    g_prefs.toolbar_color_plugins = npp_toggle_get_active(GTK_WIDGET(b));
    toolbar_live_apply();
}

static void on_tbc_standard(GtkToggleButton *b, gpointer u)
{
    (void)u;
    g_prefs.toolbar_standard_icons = npp_toggle_get_active(GTK_WIDGET(b));
    toolbar_live_apply();
}

/* GAP-170 — Preferences ▸ Toolbar ▸ Hide (macOS 5c876f1, tag 905).
 * The checkbox reads "Hide", so checked means NOT shown; the live apply
 * goes through main.c's chrome_update so Post-It / Distraction Free
 * keep precedence and restore from the pref on exit. */
static void on_toolbar_hide(GtkToggleButton *b, gpointer u)
{
    (void)u;
    g_prefs.show_toolbar = !gtk_toggle_button_get_active(b);
    main_chrome_update();
    prefs_save();
}

static GtkWidget *page_toolbar(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    GtkWidget *h = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(h), "Colorization");
    gtk_widget_set_halign(h, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), h, 0, r++, 2, 1);

    static const char *kModes[3] = {
        "Off", "Partial (recolor accents only)", "Complete (mono silhouette)"
    };
    GtkWidget *mode_first = NULL;
    for (int i = 0; i < 3; i++) {
        GtkWidget *rb = npp_radio_new(mode_first, kModes[i]);
        if (!mode_first) mode_first = rb;
        if (g_prefs.toolbar_color_mode == i) npp_toggle_set_active(rb, TRUE);
        g_signal_connect(rb, "toggled", G_CALLBACK(on_tbc_mode),
                         GINT_TO_POINTER(i));
        gtk_grid_attach(GTK_GRID(g), rb, 0, r++, 2, 1);
    }

    GtkWidget *hc = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(hc), "Color");
    gtk_widget_set_halign(hc, GTK_ALIGN_START);
    gtk_widget_set_margin_top(hc, 8);
    gtk_grid_attach(GTK_GRID(g), hc, 0, r++, 2, 1);

    static const char *kColors[9] = {
        "Red", "Green", "Blue", "Purple", "Cyan", "Olive", "Yellow",
        "System Accent", "Custom"
    };
    GtkWidget *col_first = NULL;
    GtkWidget *flow = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(flow), 2);
    gtk_grid_set_column_spacing(GTK_GRID(flow), 16);
    for (int i = 0; i < 9; i++) {
        GtkWidget *rb = npp_radio_new(col_first, kColors[i]);
        if (!col_first) col_first = rb;
        if (g_prefs.toolbar_color_choice == i) npp_toggle_set_active(rb, TRUE);
        g_signal_connect(rb, "toggled", G_CALLBACK(on_tbc_choice),
                         GINT_TO_POINTER(i));
        gtk_grid_attach(GTK_GRID(flow), rb, i % 3, i / 3, 1, 1);
    }
    gtk_grid_attach(GTK_GRID(g), flow, 0, r++, 2, 1);

    GtkWidget *well = gtk_color_button_new();
    {
        GdkRGBA c;
        if (gdk_rgba_parse(&c, g_prefs.toolbar_color_custom))
            gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(well), &c);
    }
    g_signal_connect(well, "color-set", G_CALLBACK(on_tbc_custom), NULL);
    row(g, r++, "Custom color:", well);

    make_check(g, r++, "Apply to plugin toolbar icons",
               g_prefs.toolbar_color_plugins, G_CALLBACK(on_tbc_plugins));
    make_check(g, r++, "Standard icons (mode-agnostic classic set)",
               g_prefs.toolbar_standard_icons, G_CALLBACK(on_tbc_standard));
    /* GAP-170 — same "Hide" as Windows Preferences ▸ Toolbar (string id
     * 6102, so every shipped localization translates it). Last row. */
    make_check(g, r++, "Hide", !g_prefs.show_toolbar,
               G_CALLBACK(on_toolbar_hide));
    return g;
}

/* GAP-17 — "Settings on cloud" (Windows/macOS parity). The chosen path
 * lives in the LOCAL cloud/choice file, never in config.xml (which may
 * itself be cloud-redirected). Applies on next launch. */
static void cloud_choice_write(const char *path)
{
    const char *choice = npp_cloud_choice_file();
    if (path && *path) {
        gchar *dir = g_path_get_dirname(choice);
        g_mkdir_with_parents(dir, 0700);
        g_free(dir);
        g_file_set_contents(choice, path, -1, NULL);
    } else {
        g_unlink(choice);
    }
}

static void on_cloud_none(GtkToggleButton *b, gpointer entry)
{
    if (!npp_toggle_get_active(GTK_WIDGET(b))) return;
    gtk_widget_set_sensitive(GTK_WIDGET(entry), FALSE);
    cloud_choice_write(NULL);
}

static void on_cloud_path_radio(GtkToggleButton *b, gpointer entry)
{
    gboolean on = npp_toggle_get_active(GTK_WIDGET(b));
    gtk_widget_set_sensitive(GTK_WIDGET(entry), on);
    if (on)
        cloud_choice_write(gtk_editable_get_text(GTK_EDITABLE(entry)));
}

static void on_cloud_path_changed(GtkEditable *e, gpointer radio)
{
    if (npp_toggle_get_active(GTK_WIDGET(radio)))
        cloud_choice_write(gtk_editable_get_text(e));
}

/* GAP-160 — macOS cloud-pane affordances (PrefWC:2702-2852): a "…"
 * folder chooser and a live status line under the path field —
 * "" (no cloud / empty), gray restart prompt (usable dir), red
 * "Invalid path." (macOS _backupPathUsable = is/can-become a writable
 * directory). */
static GtkWidget *s_cloud_status;
static GtkWidget *s_cloud_entry;
static GtkWidget *s_cloud_rb_path;

static gboolean cloud_path_usable(const char *p)
{
    if (!p || !*p) return FALSE;
    if (g_file_test(p, G_FILE_TEST_IS_DIR))
        return g_access(p, W_OK) == 0;
    if (g_file_test(p, G_FILE_TEST_EXISTS)) return FALSE;  /* a file */
    gchar *parent = g_path_get_dirname(p);
    gboolean ok = g_file_test(parent, G_FILE_TEST_IS_DIR) &&
                  g_access(parent, W_OK) == 0;
    g_free(parent);
    return ok;
}

static void cloud_status_refresh(void)
{
    if (!s_cloud_status) return;
    const char *p = s_cloud_entry
        ? gtk_editable_get_text(GTK_EDITABLE(s_cloud_entry)) : "";
    if (!npp_toggle_get_active(s_cloud_rb_path) || !p || !*p) {
        gtk_label_set_text(GTK_LABEL(s_cloud_status), "");
    } else if (cloud_path_usable(p)) {
        gtk_label_set_markup(GTK_LABEL(s_cloud_status),
            "<small>Please restart Nextpad++ to take effect.</small>");
    } else {
        gtk_label_set_markup(GTK_LABEL(s_cloud_status),
            "<small><span foreground='#C01010'>Invalid path.</span></small>");
    }
}

static void on_cloud_status_any(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    cloud_status_refresh();
}

static void on_cloud_browse(GtkButton *b, gpointer entry)
{
    (void)b;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Choose Cloud Folder", NULL, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Select", GTK_RESPONSE_ACCEPT, NULL);
    char *chosen = NULL;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT)
        chosen = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
    gtk_widget_destroy(dlg);
    if (chosen) {
        npp_toggle_set_active(s_cloud_rb_path, TRUE);
        /* "changed" fires cloud_choice_write + status refresh. */
        gtk_editable_set_text(GTK_EDITABLE(entry), chosen);
        g_free(chosen);
    }
}

static GtkWidget *page_cloud_link(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    GtkWidget *hc = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(hc), "Settings on cloud");
    gtk_widget_set_halign(hc, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), hc, 0, r++, 2, 1);

    gchar *saved = NULL;
    g_file_get_contents(npp_cloud_choice_file(), &saved, NULL, NULL);
    if (saved) g_strstrip(saved);

    GtkWidget *rb_none = npp_radio_new(NULL, i18n_translate("No Cloud"));
    GtkWidget *rb_path = npp_radio_new(rb_none,
                                       i18n_translate("Set your cloud location path here:"));
    GtkWidget *path_entry = gtk_entry_new();
    gtk_widget_set_hexpand(path_entry, TRUE);
    if (saved && *saved)
        gtk_editable_set_text(GTK_EDITABLE(path_entry), saved);
    npp_toggle_set_active(saved && *saved ? rb_path : rb_none, TRUE);
    gtk_widget_set_sensitive(path_entry, saved && *saved);
    g_free(saved);

    gtk_grid_attach(GTK_GRID(g), rb_none, 0, r++, 2, 1);
    gtk_grid_attach(GTK_GRID(g), rb_path, 0, r++, 2, 1);
    {   /* GAP-160 — entry + "…" chooser side by side + status line. */
        GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *browse = gtk_button_new_with_label(i18n_translate("…"));
        gtk_widget_set_tooltip_text(browse, i18n_translate("Browse…"));
        npp_box_pack(GTK_BOX(hb), path_entry, TRUE, 0);
        npp_box_pack(GTK_BOX(hb), browse, FALSE, 0);
        gtk_grid_attach(GTK_GRID(g), hb, 0, r++, 2, 1);
        g_signal_connect(browse, "clicked",
                         G_CALLBACK(on_cloud_browse), path_entry);
        s_cloud_entry   = path_entry;
        s_cloud_rb_path = rb_path;
        s_cloud_status  = gtk_label_new("");
        gtk_widget_set_halign(s_cloud_status, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(g), s_cloud_status, 0, r++, 2, 1);
        g_signal_connect(path_entry, "changed",
                         G_CALLBACK(on_cloud_status_any), NULL);
        g_signal_connect(rb_none, "toggled",
                         G_CALLBACK(on_cloud_status_any), NULL);
        g_signal_connect(rb_path, "toggled",
                         G_CALLBACK(on_cloud_status_any), NULL);
        cloud_status_refresh();
    }
    GtkWidget *note = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(note),
        "<small>Settings (config, styles, shortcuts, user languages) move to "
        "the chosen folder on the next launch.\nSession, backups and plugins "
        "always stay on this computer.</small>");
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), note, 0, r++, 2, 1);

    g_signal_connect(rb_none, "toggled", G_CALLBACK(on_cloud_none), path_entry);
    g_signal_connect(rb_path, "toggled", G_CALLBACK(on_cloud_path_radio), path_entry);
    g_signal_connect(path_entry, "changed", G_CALLBACK(on_cloud_path_changed), rb_path);

    GtkWidget *h = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(h), "Clickable Link Settings");
    gtk_widget_set_halign(h, GTK_ALIGN_START);
    gtk_widget_set_margin_top(h, 12);
    gtk_grid_attach(GTK_GRID(g), h, 0, r++, 2, 1);
    make_check(g, r++, "Enable",              g_prefs.clickable_link_enable,       G_CALLBACK(on_link_enable));
    make_check(g, r++, "No underline",        g_prefs.clickable_link_no_underline, G_CALLBACK(on_link_nounder));
    make_check(g, r++, "Enable fullbox mode", g_prefs.clickable_link_fullbox,      G_CALLBACK(on_link_fullbox));
    str_row(g, r++, "URI customized schemes:",
            g_prefs.clickable_link_schemes, sizeof(g_prefs.clickable_link_schemes));
    return g;
}

static GtkWidget *page_performance(void)
{
    GtkWidget *g = make_grid();
    int r = 0;

    make_check(g, r++, "Enable Large File Restriction (no syntax highlighting)",             g_prefs.large_file_enabled, G_CALLBACK(on_lf_enable));

    GtkWidget *sz = gtk_spin_button_new_with_range(1, 100000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sz), g_prefs.large_file_size_mb);
    row(g, r++, "Define Large File Size:", sz);
    g_signal_connect(sz, "value-changed", G_CALLBACK(on_lf_size), NULL);

    make_check(g, r++, "Suppress large-file warning dialog", g_prefs.large_file_suppress, G_CALLBACK(on_lf_suppress));
    make_check(g, r++, "Deactivate Word Wrap globally",  g_prefs.large_file_no_wrap, G_CALLBACK(on_lf_nowrap));
    make_check(g, r++, "Allow Auto-Completion", g_prefs.large_file_allow_autocomplete, G_CALLBACK(on_lf_allow_ac));
    make_check(g, r++, "Allow Smart Highlighting", g_prefs.large_file_allow_smart_hilite, G_CALLBACK(on_lf_allow_sh));
    make_check(g, r++, "Allow Brace Match",  g_prefs.large_file_allow_brace_match,  G_CALLBACK(on_lf_allow_bm));
    make_check(g, r++, "Allow URL Clickable Link", g_prefs.large_file_allow_url_click, G_CALLBACK(on_lf_allow_url));

    return g;
}

static GtkWidget *s_backup_dir_entry  = NULL;
static GtkWidget *s_backup_dir_status = NULL;

/* Live validity feedback: empty = default; otherwise usable (created if
 * missing + writable) or falling back (macOS Backup pane parity). */
static void backup_dir_update_status(void)
{
    if (!s_backup_dir_status) return;
    const char *v = g_prefs.backup_custom_dir;
    if (!v[0]) {
        gtk_label_set_text(GTK_LABEL(s_backup_dir_status),
                           i18n_translate("Using the default backup folder."));
        return;
    }
    gchar *resolved = npp_backup_dir();
    gboolean ok = (strcmp(resolved, v) == 0);
    gtk_label_set_text(GTK_LABEL(s_backup_dir_status),
        ok ? "Custom folder is valid and will be used."
           : "Folder not usable — falling back to the default.");
    g_free(resolved);
}

/* The default backup folder, i.e. what npp_backup_dir() resolves to with no
 * custom dir set. Used both to prefill the field and to recognise "the user
 * left it at the default" (macOS: shownBak / "empty or the default string →
 * use the default"). */
static gchar *backup_default_dir(void)
{
    char saved[sizeof(g_prefs.backup_custom_dir)];
    g_strlcpy(saved, g_prefs.backup_custom_dir, sizeof(saved));
    g_prefs.backup_custom_dir[0] = '\0';
    gchar *dflt = npp_backup_dir();
    g_strlcpy(g_prefs.backup_custom_dir, saved, sizeof(g_prefs.backup_custom_dir));
    return dflt;
}

static void on_backup_dir_changed(GtkEditable *e, gpointer d)
{
    (void)d;
    const char *v = gtk_entry_get_text(GTK_ENTRY(e));
    if (!v) v = "";
    /* Storing the default path verbatim would pin the backups to today's
     * resolved location; store "" so the default keeps following the data
     * dir, exactly as macOS does. */
    gchar *dflt = backup_default_dir();
    const char *store = (g_strcmp0(v, dflt) == 0) ? "" : v;
    g_free(dflt);
    g_strlcpy(g_prefs.backup_custom_dir, store,
              sizeof(g_prefs.backup_custom_dir));
    prefs_save();
    backup_dir_update_status();
}

static void on_backup_dir_choose(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Choose Backup Folder", NULL, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Select", GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (path && s_backup_dir_entry)
            gtk_entry_set_text(GTK_ENTRY(s_backup_dir_entry), path);
        g_free(path);
    }
    gtk_widget_destroy(dlg);
}

static void on_backup_dir_reset(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    if (!s_backup_dir_entry) return;
    /* Show the resolved default (macOS resetBackupDir:); the "changed"
     * handler maps it back to "" so the pref stays on the default. */
    gchar *dflt = backup_default_dir();
    gtk_entry_set_text(GTK_ENTRY(s_backup_dir_entry), dflt);
    g_free(dflt);
}

static GtkWidget *page_backup(void)
{
    /* GAP-108 — laid out to mirror the macOS Backup pane
     * (_buildBackupPage): auto-backup toggle, interval row, then the backup
     * location as a FULL-WIDTH block — its own label line, the path field
     * below it, the Choose/Reset buttons, and the status line last. The old
     * grid put the path on a label+field row and then attached the trailing
     * info label at row 2 as well, so it collided with "Backup path:" and
     * the page was unreadable. */
    GtkWidget *g = make_grid();
    int r = 0;

    GtkWidget *chk = gtk_check_button_new_with_label(i18n_translate("Enable auto-backup"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk), g_prefs.backup_enabled);
    gtk_grid_attach(GTK_GRID(g), chk, 0, r++, 2, 1);
    g_signal_connect(chk, "toggled", G_CALLBACK(on_backup_enabled), NULL);

    s_backup_interval_spin = gtk_spin_button_new_with_range(10, 3600, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(s_backup_interval_spin),
                              g_prefs.backup_interval_secs);
    gtk_widget_set_sensitive(s_backup_interval_spin, g_prefs.backup_enabled);
    row(g, r++, "Backup interval (seconds):", s_backup_interval_spin);
    g_signal_connect(s_backup_interval_spin, "value-changed",
                     G_CALLBACK(on_backup_interval), NULL);

    /* Custom backup location (macOS 7670433 / GAP-16). */
    GtkWidget *loc = gtk_label_new(i18n_translate("Backup location:"));
    gtk_widget_set_halign(loc, GTK_ALIGN_START);
    gtk_widget_set_margin_top(loc, 6);
    gtk_grid_attach(GTK_GRID(g), loc, 0, r++, 2, 1);

    /* macOS shows the RESOLVED default path rather than an empty field, and
     * treats "equals the default" as "use the default" on the way back in. */
    s_backup_dir_entry = gtk_entry_new();
    {
        gchar *shown = g_prefs.backup_custom_dir[0]
                     ? g_strdup(g_prefs.backup_custom_dir)
                     : npp_backup_dir();
        gtk_entry_set_text(GTK_ENTRY(s_backup_dir_entry), shown);
        /* Scroll to the end so the actual folder stays visible on long
         * paths (macOS uses NSLineBreakByTruncatingHead for the same). */
        gtk_editable_set_position(GTK_EDITABLE(s_backup_dir_entry), -1);
        g_free(shown);
    }
    gtk_widget_set_hexpand(s_backup_dir_entry, TRUE);
    gtk_widget_set_halign(s_backup_dir_entry, GTK_ALIGN_FILL);
    /* Long paths: keep the tail (the actual folder) visible, like macOS's
     * NSLineBreakByTruncatingHead. */
    gtk_entry_set_alignment(GTK_ENTRY(s_backup_dir_entry), 0.0f);
    gtk_widget_add_css_class(s_backup_dir_entry, "monospace");
    g_signal_connect(s_backup_dir_entry, "changed",
                     G_CALLBACK(on_backup_dir_changed), NULL);
    gtk_grid_attach(GTK_GRID(g), s_backup_dir_entry, 0, r++, 2, 1);

    GtkWidget *bbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *bchoose = gtk_button_new_with_label(i18n_translate("Choose…"));
    GtkWidget *breset  = gtk_button_new_with_label(i18n_translate("Reset to Default"));
    gtk_box_append(GTK_BOX(bbox), bchoose);
    gtk_box_append(GTK_BOX(bbox), breset);
    gtk_widget_set_halign(bbox, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), bbox, 0, r++, 2, 1);
    g_signal_connect(bchoose, "clicked", G_CALLBACK(on_backup_dir_choose), NULL);
    g_signal_connect(breset,  "clicked", G_CALLBACK(on_backup_dir_reset),  NULL);

    s_backup_dir_status = gtk_label_new("");
    gtk_widget_set_halign(s_backup_dir_status, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(s_backup_dir_status), PANGO_ELLIPSIZE_END);
    gtk_grid_attach(GTK_GRID(g), s_backup_dir_status, 0, r++, 2, 1);
    backup_dir_update_status();

    GtkWidget *info = gtk_label_new(i18n_translate(
        "Backups are removed when the file is saved or closed."));
    gtk_widget_set_halign(info, GTK_ALIGN_START);
    gtk_widget_set_margin_top(info, 8);
    gtk_label_set_line_wrap(GTK_LABEL(info), TRUE);
    gtk_grid_attach(GTK_GRID(g), info, 0, r++, 2, 1);

    return g;
}

/* ------------------------------------------------------------------ */
/* Dialog                                                              */
/* ------------------------------------------------------------------ */

static GtkWidget *s_prefs_dlg = NULL;
/* GAP-i18n — destroy + rebuild the dialog after a UI-language switch. */
static gboolean prefs_rebuild_idle(gpointer u)
{
    (void)u;
    if (!s_prefs_dlg) return G_SOURCE_REMOVE;
    GtkWidget *parent = GTK_WIDGET(
        gtk_window_get_transient_for(GTK_WINDOW(s_prefs_dlg)));
    gtk_widget_destroy(s_prefs_dlg);
    s_prefs_dlg = NULL;
    extern void prefs_dialog_show(GtkWidget *);
    prefs_dialog_show(parent);
    return G_SOURCE_REMOVE;
}

static void on_prefs_response(GtkDialog *dlg, gint r, gpointer d)
{
    (void)r; (void)d;
    gtk_widget_hide(GTK_WIDGET(dlg));
}

/* Tab label for the vertical (left-side) prefs notebook strip. The label
 * fills the tab width and right-aligns its text, so the titles sit flush
 * against the page content rather than ragged on the left. */
/* ── GAP-90 — Preferences ▸ Tahoe: Toolbar Groups editor ────────────── */
/* macOS PreferencesWindowController _buildTahoePage: per-button
 * Placement (capsule / overflow ▾ / hidden) for the Tahoe toolbar.
 * The sidebar row exists ONLY under the Modern appearance — Classic
 * Preferences is unchanged (macOS gates identically). */

static GPtrArray *s_tahoe_combos;   /* GtkComboBoxText*, for Reset refresh */

/* GAP-200 (macOS eb39484 #358) — deliberate all-hidden still works, but
 * is never silent: when every LIVE plugin button is Hidden, an orange
 * note beside Reset to Defaults says the capsule won't appear. Stale
 * conf rows don't count — hiding dead names must not trigger it. */
static GtkWidget *s_tahoe_allhidden_note;

static void tahoe_allhidden_note_refresh(void)
{
    if (!s_tahoe_allhidden_note) return;
    int n = toolbar_tahoe_item_count();
    int live = 0, hidden = 0;
    for (int i = 0; i < n; i++) {
        const char *gname, *iname; int place;
        toolbar_tahoe_item_get(i, &gname, &iname, &place);
        if (!gname || strcmp(gname, "Plugins") != 0) continue;
        if (toolbar_tahoe_item_stale(i)) continue;
        live++;
        if (place == NPP_TB_PLACE_HIDDEN) hidden++;
    }
    gtk_widget_set_visible(s_tahoe_allhidden_note,
                           live > 0 && hidden == live);
}

static void on_tahoe_place_changed(GtkComboBox *c, gpointer d)
{
    (void)d;
    const char *group = g_object_get_data(G_OBJECT(c), "tb-group");
    const char *name  = g_object_get_data(G_OBJECT(c), "tb-name");
    int place = gtk_combo_box_get_active(c);
    if (group && name && place >= 0)
        toolbar_tahoe_set_placement(group, name, place);
    tahoe_allhidden_note_refresh();
}

static void tahoe_page_refresh_combos(void)
{
    if (!s_tahoe_combos) return;
    int n = toolbar_tahoe_item_count();
    for (guint i = 0; i < s_tahoe_combos->len; i++) {
        GtkWidget *c = g_ptr_array_index(s_tahoe_combos, i);
        const char *cg = g_object_get_data(G_OBJECT(c), "tb-group");
        const char *cn = g_object_get_data(G_OBJECT(c), "tb-name");
        for (int j = 0; j < n; j++) {
            const char *gname, *iname; int place;
            toolbar_tahoe_item_get(j, &gname, &iname, &place);
            if (strcmp(gname, cg) == 0 && strcmp(iname, cn) == 0) {
                g_signal_handlers_block_by_func(c,
                    G_CALLBACK(on_tahoe_place_changed), NULL);
                gtk_combo_box_set_active(GTK_COMBO_BOX(c), place);
                g_signal_handlers_unblock_by_func(c,
                    G_CALLBACK(on_tahoe_place_changed), NULL);
                break;
            }
        }
    }
}

static void on_tahoe_reset(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    toolbar_tahoe_reset();
    tahoe_page_refresh_combos();
    tahoe_allhidden_note_refresh();
}

static GtkWidget *page_tahoe(void)
{
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(v), 12);

    GtkWidget *title = gtk_label_new(NULL);
    prefs_markup_bold(GTK_LABEL(title), "Toolbar Groups");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_container_add(GTK_CONTAINER(v), title);

    /* Translates through the macOS sentence (MacStrings 90457) via a
     * kAliases entry — the English wording stays Linux's own. */
    GtkWidget *help = gtk_label_new(i18n_translate(
        "Choose where each button appears in the Tahoe-inspired toolbar: "
        "on the group capsule (Toolbar), in the group's \xE2\x96\xBE "
        "overflow menu, or Hidden."));
    gtk_label_set_xalign(GTK_LABEL(help), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(help), TRUE);
    gtk_widget_add_css_class(help, "dim-label");
    gtk_container_add(GTK_CONTAINER(v), help);

    if (s_tahoe_combos) g_ptr_array_free(s_tahoe_combos, TRUE);
    s_tahoe_combos = g_ptr_array_new();

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 24);
    int row = 0, n = toolbar_tahoe_item_count();
    const char *cur_group = NULL;
    for (int i = 0; i < n; i++) {
        const char *gname, *iname; int place;
        toolbar_tahoe_item_get(i, &gname, &iname, &place);
        if (!cur_group || strcmp(cur_group, gname) != 0) {
            GtkWidget *gh = gtk_label_new(NULL);
            /* Display copy only — cur_group and the "tb-group" data must
             * stay raw English, they key the toolbar config. */
            gchar *esc = g_markup_escape_text(i18n_translate(gname), -1);
            gchar *mk = g_strdup_printf("<b>%s</b>", esc);
            gtk_label_set_markup(GTK_LABEL(gh), mk);
            g_free(mk); g_free(esc);
            gtk_label_set_xalign(GTK_LABEL(gh), 0.0f);
            gtk_widget_set_margin_top(gh, row ? 10 : 0);
            gtk_grid_attach(GTK_GRID(grid), gh, 0, row++, 2, 1);
            cur_group = gname;
        }
        GtkWidget *lbl;
        if (toolbar_tahoe_item_stale(i)) {
            /* GAP-200 — conf-file leftover no live plugin registers
             * (renamed tooltip, uninstalled plugin, tooltip captured
             * under another UI language): greyed with "(not loaded)"
             * so users don't arrange dead rows (macOS eb39484, 90471). */
            char *txt = g_strdup_printf("%s (%s)", iname,
                                        i18n_translate("not loaded"));
            lbl = gtk_label_new(txt);
            g_free(txt);
            gtk_widget_add_css_class(lbl, "dim-label");
        } else {
            lbl = gtk_label_new(iname);
        }
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_widget_set_margin_start(lbl, 16);
        gtk_widget_set_hexpand(lbl, TRUE);
        GtkWidget *combo = gtk_combo_box_text_new();
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), i18n_translate("Toolbar"));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo),
                                       i18n_translate("Overflow menu"));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), i18n_translate("Hidden"));
        gtk_combo_box_set_active(GTK_COMBO_BOX(combo), place);
        /* The snapshot strings die on the next item_count() — copy. */
        g_object_set_data_full(G_OBJECT(combo), "tb-group",
                               g_strdup(gname), g_free);
        g_object_set_data_full(G_OBJECT(combo), "tb-name",
                               g_strdup(iname), g_free);
        g_signal_connect(combo, "changed",
                         G_CALLBACK(on_tahoe_place_changed), NULL);
        gtk_grid_attach(GTK_GRID(grid), lbl,   0, row,   1, 1);
        gtk_grid_attach(GTK_GRID(grid), combo, 1, row++, 1, 1);
        g_ptr_array_add(s_tahoe_combos, combo);
    }
    gtk_container_add(GTK_CONTAINER(v), grid);

    /* Reset + the GAP-200 all-hidden note side by side (macOS: "an
     * orange note beside Reset to Defaults"). */
    GtkWidget *rrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(rrow, 8);
    GtkWidget *reset = gtk_button_new_with_label(i18n_translate("Reset to Defaults"));
    g_signal_connect(reset, "clicked", G_CALLBACK(on_tahoe_reset), NULL);
    npp_box_pack(GTK_BOX(rrow), reset, FALSE, 0);
    {
        GtkWidget *warn = gtk_label_new(NULL);
        gchar *esc = g_markup_escape_text(i18n_translate(
            "All plugin buttons are hidden, so the Plugins capsule is "
            "not shown in the toolbar."), -1);
        gchar *mk = g_strdup_printf(
            "<span foreground=\"#e66100\">%s</span>", esc);
        gtk_label_set_markup(GTK_LABEL(warn), mk);
        g_free(mk); g_free(esc);
        gtk_label_set_xalign(GTK_LABEL(warn), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(warn), TRUE);
        gtk_widget_set_valign(warn, GTK_ALIGN_CENTER);
        npp_box_pack(GTK_BOX(rrow), warn, TRUE, 0);
        s_tahoe_allhidden_note = warn;
    }
    gtk_container_add(GTK_CONTAINER(v), rrow);

    GtkWidget *note = gtk_label_new(i18n_translate(
        "Capsule changes apply after restart; the Plugins group updates "
        "immediately."));
    gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_container_add(GTK_CONTAINER(v), note);
    tahoe_allhidden_note_refresh();
    return v;
}

/* ══ GAP-128 — File Association page (macOS pane / Windows regExtDlg).
 * Three lists: categories, the selected category's extensions, and every
 * extension currently registered to us. Linux associations are per-MIME-
 * type (see fileassoc.h), so registering one extension covers its type
 * siblings — the status line says so when an extension is selected. ══ */

static GtkWidget *fa_cat_list, *fa_ext_list, *fa_reg_list;
static GtkWidget *fa_custom_row, *fa_custom_entry, *fa_status;

static void fa_list_clear(GtkWidget *lb)
{
    GtkListBoxRow *row;
    while ((row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(lb), 0)))
        gtk_list_box_remove(GTK_LIST_BOX(lb), GTK_WIDGET(row));
}

static void fa_list_add(GtkWidget *lb, const char *text)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    gtk_widget_set_margin_start(l, 6);
    gtk_widget_set_margin_end(l, 6);
    GtkWidget *row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), l);
    g_object_set_data_full(G_OBJECT(row), "fa-ext", g_strdup(text), g_free);
    gtk_list_box_append(GTK_LIST_BOX(lb), row);
}

static const char *fa_row_ext(GtkListBoxRow *row)
{
    return row ? g_object_get_data(G_OBJECT(row), "fa-ext") : NULL;
}

static void fa_refresh_registered(void)
{
    fa_list_clear(fa_reg_list);
    gchar **regs = fileassoc_registered_list();
    for (int i = 0; regs[i]; i++) fa_list_add(fa_reg_list, regs[i]);
    g_strfreev(regs);
}

static void fa_refresh_exts(void)
{
    fa_list_clear(fa_ext_list);
    GtkListBoxRow *cr =
        gtk_list_box_get_selected_row(GTK_LIST_BOX(fa_cat_list));
    int idx = cr ? gtk_list_box_row_get_index(cr) : 0;
    gboolean customize = fileassoc_category_is_customize(idx);
    gtk_widget_set_visible(fa_custom_row, customize);
    if (customize) {
        gchar **customs = fileassoc_custom_list();
        for (int i = 0; customs[i]; i++) fa_list_add(fa_ext_list, customs[i]);
        g_strfreev(customs);
    } else {
        int n = 0;
        const char *const *exts = fileassoc_category_exts(idx, &n);
        for (int i = 0; i < n; i++) fa_list_add(fa_ext_list, exts[i]);
    }
}

static void on_fa_cat_selected(GtkListBox *lb, GtkListBoxRow *row, gpointer u)
{
    (void)lb; (void)row; (void)u;
    fa_refresh_exts();
    gtk_label_set_text(GTK_LABEL(fa_status), "");
}

static void on_fa_ext_selected(GtkListBox *lb, GtkListBoxRow *row, gpointer u)
{
    (void)lb; (void)u;
    const char *ext = fa_row_ext(row);
    if (!ext) { gtk_label_set_text(GTK_LABEL(fa_status), ""); return; }
    char *mime = fileassoc_ext_to_mime(ext);
    char *msg = mime
        ? g_strdup_printf("%s → %s  (registering covers every %s extension)",
                          ext, mime, mime)
        : g_strdup_printf("%s has no known MIME type — registering is a "
                          "no-op for now", ext);
    gtk_label_set_text(GTK_LABEL(fa_status), msg);
    g_free(msg);
    g_free(mime);
}

static void on_fa_register(GtkButton *b, gpointer u)
{
    (void)b; (void)u;
    const char *ext = fa_row_ext(
        gtk_list_box_get_selected_row(GTK_LIST_BOX(fa_ext_list)));
    if (!ext) return;
    char *err = NULL;
    if (fileassoc_register(ext, &err)) {
        char *m = g_strdup_printf("%s is now registered to Nextpad++", ext);
        gtk_label_set_text(GTK_LABEL(fa_status), m);
        g_free(m);
    } else {
        gtk_label_set_text(GTK_LABEL(fa_status),
                           err ? err : "Registration failed");
    }
    g_free(err);
    fa_refresh_registered();
}

static void on_fa_unregister(GtkButton *b, gpointer u)
{
    (void)b; (void)u;
    const char *ext = fa_row_ext(
        gtk_list_box_get_selected_row(GTK_LIST_BOX(fa_reg_list)));
    if (!ext) return;
    char *err = NULL;
    if (fileassoc_unregister(ext, &err)) {
        char *m = g_strdup_printf("%s unregistered (previous handler "
                                  "restored when one was remembered)", ext);
        gtk_label_set_text(GTK_LABEL(fa_status), m);
        g_free(m);
    } else {
        gtk_label_set_text(GTK_LABEL(fa_status),
                           err ? err : "Unregister failed");
    }
    g_free(err);
    fa_refresh_registered();
}

static void on_fa_add_custom(GtkButton *b, gpointer u)
{
    (void)b; (void)u;
    const char *raw = gtk_editable_get_text(GTK_EDITABLE(fa_custom_entry));
    char *norm = fileassoc_normalize_input(raw);
    if (!norm) {
        gtk_label_set_text(GTK_LABEL(fa_status),
                           i18n_translate("Not a valid extension — use e.g. \".foo\""));
        return;
    }
    if (fileassoc_custom_add(norm)) {
        gtk_editable_set_text(GTK_EDITABLE(fa_custom_entry), "");
        fa_refresh_exts();
        char *mime = fileassoc_ext_to_mime(norm);
        char *m = mime
            ? g_strdup_printf("%s added (%s)", norm, mime)
            : g_strdup_printf("%s added — no known MIME type yet, so "
                              "registering it is a no-op for now", norm);
        gtk_label_set_text(GTK_LABEL(fa_status), m);
        g_free(m);
        g_free(mime);
    } else {
        gtk_label_set_text(GTK_LABEL(fa_status),
                           i18n_translate("Already in the extension table"));
    }
    g_free(norm);
}

static GtkWidget *fa_scrolled(GtkWidget *list, int w)
{
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
        GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(sw), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), list);
    gtk_widget_set_size_request(sw, w, 330);
    gtk_widget_set_vexpand(sw, TRUE);
    return sw;
}

static GtkWidget *page_file_association(void)
{
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    gtk_grid_set_row_spacing(GTK_GRID(g), 6);

    GtkWidget *hl = gtk_label_new(i18n_translate("Supported extensions:"));
    gtk_widget_set_halign(hl, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), hl, 0, 0, 2, 1);
    GtkWidget *hr = gtk_label_new(i18n_translate("Registered"));
    gtk_widget_set_halign(hr, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(g), hr, 3, 0, 1, 1);

    fa_cat_list = gtk_list_box_new();
    fa_ext_list = gtk_list_box_new();
    fa_reg_list = gtk_list_box_new();
    for (int i = 0; i < fileassoc_category_count(); i++)
        fa_list_add(fa_cat_list, fileassoc_category_name(i));

    gtk_grid_attach(GTK_GRID(g), fa_scrolled(fa_cat_list, 160), 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(g), fa_scrolled(fa_ext_list, 120), 1, 1, 1, 1);

    GtkWidget *bb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_valign(bb, GTK_ALIGN_CENTER);
    GtkWidget *reg = gtk_button_new_with_label(i18n_translate(">"));
    GtkWidget *unr = gtk_button_new_with_label(i18n_translate("<"));
    g_signal_connect(reg, "clicked", G_CALLBACK(on_fa_register), NULL);
    g_signal_connect(unr, "clicked", G_CALLBACK(on_fa_unregister), NULL);
    gtk_box_append(GTK_BOX(bb), reg);
    gtk_box_append(GTK_BOX(bb), unr);
    gtk_grid_attach(GTK_GRID(g), bb, 2, 1, 1, 1);

    gtk_grid_attach(GTK_GRID(g), fa_scrolled(fa_reg_list, 160), 3, 1, 1, 1);

    /* customize row — visible only for the customize category */
    fa_custom_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    fa_custom_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(fa_custom_entry), i18n_translate(".ext"));
    gtk_widget_set_hexpand(fa_custom_entry, TRUE);
    GtkWidget *add = gtk_button_new_with_label(i18n_translate("Add"));
    g_signal_connect(add, "clicked", G_CALLBACK(on_fa_add_custom), NULL);
    gtk_box_append(GTK_BOX(fa_custom_row), fa_custom_entry);
    gtk_box_append(GTK_BOX(fa_custom_row), add);
    gtk_grid_attach(GTK_GRID(g), fa_custom_row, 0, 2, 2, 1);

    fa_status = gtk_label_new("");
    gtk_widget_set_halign(fa_status, GTK_ALIGN_START);
    gtk_label_set_wrap(GTK_LABEL(fa_status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(fa_status), 0.0f);
    gtk_widget_add_css_class(fa_status, "dim-label");
    gtk_grid_attach(GTK_GRID(g), fa_status, 0, 3, 4, 1);

    /* Signals AFTER construction so the initial population can't fire
     * callbacks against half-built widgets. */
    g_signal_connect(fa_cat_list, "row-selected",
                     G_CALLBACK(on_fa_cat_selected), NULL);
    g_signal_connect(fa_ext_list, "row-selected",
                     G_CALLBACK(on_fa_ext_selected), NULL);

    gtk_list_box_select_row(GTK_LIST_BOX(fa_cat_list),
        gtk_list_box_get_row_at_index(GTK_LIST_BOX(fa_cat_list), 0));
    fa_refresh_exts();
    fa_refresh_registered();
    gtk_widget_set_visible(fa_custom_row, FALSE);
    return g;
}

static GtkWidget *prefs_tab_label(const char *text)
{
    GtkWidget *lbl = gtk_label_new(i18n_translate(text));
    gtk_label_set_xalign(GTK_LABEL(lbl), 1.0f);
    gtk_widget_set_halign(lbl, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(lbl, TRUE);
    return lbl;
}

void prefs_dialog_show(GtkWidget *parent)
{
    if (s_prefs_dlg) {
        gtk_window_set_transient_for(GTK_WINDOW(s_prefs_dlg), GTK_WINDOW(parent));
        gtk_window_present(GTK_WINDOW(s_prefs_dlg));
        return;
    }

    s_prefs_dlg = gtk_dialog_new_with_buttons(
        i18n_translate("Preferences"),
        GTK_WINDOW(parent),
        GTK_DIALOG_DESTROY_WITH_PARENT,
        i18n_translate("_Close"), GTK_RESPONSE_CLOSE,
        NULL);
    /* GH #11/#9 — the titlebar X sends close-request, whose GTK4 default
     * DESTROYS the window; s_prefs_dlg then dangled and the next open
     * presented freed memory (no-op with Gtk-CRITICALs, the Style
     * Configurator when its allocation reused the slab, or a crash).
     * hide-on-close makes X behave like the Close button — the dialog
     * hides and the singleton stays valid (styleeditor.c precedent;
     * same class as the plugin DIALOG RULE). */
    gtk_window_set_hide_on_close(GTK_WINDOW(s_prefs_dlg), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(s_prefs_dlg), 600, 500);

    /* Nudge the Close button 5px up and 10px left of its default
     * action-area position (margin-bottom lifts it, margin-end pulls
     * it left in LTR). */
    GtkWidget *close_btn =
        gtk_dialog_get_widget_for_response(GTK_DIALOG(s_prefs_dlg),
                                           GTK_RESPONSE_CLOSE);
    if (close_btn) {
        gtk_widget_set_margin_bottom(close_btn, 5);
        gtk_widget_set_margin_end(close_btn, 10);
    }

    GtkWidget *nb = gtk_notebook_new();
    /* Vertical tab strip down the left edge — there are 13 pages, which
     * overflow a horizontal strip; a left-side list matches the macOS
     * Preferences sidebar too. */
    gtk_notebook_set_tab_pos(GTK_NOTEBOOK(nb), GTK_POS_LEFT);
    /* GAP-108 — sidebar row spacing. Theme margins are zeroed, so the blank
     * gap between two labels is 2*padding + ~8px of line-box leading (which
     * padding cannot remove). 6px padding therefore lands the gap on the
     * requested 20px, down from the 30px the old 7px-padding-plus-margins
     * rows produced. */
    gtk_widget_add_css_class(nb, "npp-prefs-nb");
    {
        static GtkCssProvider *prov = NULL;
        if (!prov) {
            prov = gtk_css_provider_new();
            gtk_css_provider_load_from_data(prov,
                "notebook.npp-prefs-nb > header tab {"
                "  padding-top: 6px; padding-bottom: 6px;"
                "  margin-top: 0; margin-bottom: 0; min-height: 0;"
                "}", -1);
            gtk_style_context_add_provider_for_display(
                gdk_display_get_default(),
                GTK_STYLE_PROVIDER(prov),
                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 5);
        }
    }
    /* Page order matches macOS PreferencesWindowController.mm:310-324
     * (the sidebar layout) so users moving between platforms find the
     * same tab in the same slot. */
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_general()),         prefs_tab_label("General"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_editor()),          prefs_tab_label("Editor"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_indentation()),     prefs_tab_label("Indentation"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_tab_bar()),         prefs_tab_label("Tab Bar"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_dark_mode()),       prefs_tab_label("Dark Mode"));
    /* GAP-90 — Tahoe toolbar-group editor: Modern appearance only
     * (macOS gates its Tahoe pane identically; Classic unchanged). */
    if (g_prefs.appearance_style == 1)
        gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_tahoe()),       prefs_tab_label("Tahoe"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_toolbar()),          prefs_tab_label("Toolbar"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_margins()),         prefs_tab_label("Margins"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_new_document()),    prefs_tab_label("New Document"));
    /* GAP-128 — File Association sits between New Document and Backup,
     * matching the macOS sidebar slot. */
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_file_association()), prefs_tab_label("File Association"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_backup()),          prefs_tab_label("Backup"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_auto_completion()), prefs_tab_label("Auto-Completion"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_searching()),       prefs_tab_label("Searching"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_cloud_link()),       prefs_tab_label("Cloud & Link"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_delimiter()),       prefs_tab_label("Delimiter"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_performance()),     prefs_tab_label("Performance"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scroll(page_misc()),            prefs_tab_label("MISC."));

    GtkWidget *ca = gtk_dialog_get_content_area(GTK_DIALOG(s_prefs_dlg));
    gtk_container_set_border_width(GTK_CONTAINER(ca), 8);
    gtk_container_add(GTK_CONTAINER(ca), nb);

    g_signal_connect(s_prefs_dlg, "response", G_CALLBACK(on_prefs_response), NULL);
    gtk_widget_show_all(s_prefs_dlg);
}

void npp_beep(void)
{
    if (g_prefs.mute_sounds) return;
    GdkDisplay *d = gdk_display_get_default();
    if (d) gdk_display_beep(d);
}
