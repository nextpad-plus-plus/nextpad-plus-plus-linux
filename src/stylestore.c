/* stylestore.c — Syntax highlighting style store for the Linux GTK3 port.
 * Ports NPPStyleStore / applyDefaultTheme / applyGlobalStyleColors /
 * applyLexerColors from StyleConfiguratorWindowController.mm + EditorView.mm.
 *
 * Parses stylers.model.xml (same XML the macOS port uses) with GLib's
 * GMarkupParser. Config override at $HOME/" APP_CONFIG_DIR "/stylers.xml.
 */
#include "stylestore.h"
#include "prefs.h"
#include "paths.h"
#include "gtk_compat.h"
#include "branding.h"
#include "sci_c.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

#ifndef RESOURCES_DIR
#define RESOURCES_DIR "../../resources"
#endif

/* ------------------------------------------------------------------ */
/* Internal data model (superset of public NppStyleEntry)             */
/* ------------------------------------------------------------------ */

typedef NppStyleEntry StyleEntry;  /* same layout */

typedef struct {
    char        id[64];     /* "cpp", "python", "global", etc. */
    StyleEntry *entries;
    int         count;
    int         cap;
} LexerBlock;

static LexerBlock *s_blocks      = NULL;
static int         s_block_count = 0;
static int         s_block_cap   = 0;
static gboolean    s_loaded      = FALSE;

/* npplnx-y2m.1 — the XML file the store currently holds: "" for the
 * composed Default (model + user stylers.xml), else the theme path given
 * to stylestore_load_theme. The Style Configurator selects its theme row
 * from this, so Save targets the file actually on screen. */
static char        s_active_path[1024] = "";

/* ------------------------------------------------------------------ */
/* Color helpers — RRGGBB → Scintilla BGR (same as macOS sciColor())  */
/* ------------------------------------------------------------------ */

static int parse_rrggbb(const char *hex)
{
    if (!hex || !*hex) return -1;
    if (*hex == '#') hex++;
    size_t l = strlen(hex);
    if (l != 6) return -1;
    unsigned long v = strtoul(hex, NULL, 16);
    int r = (int)((v >> 16) & 0xFF);
    int g = (int)((v >>  8) & 0xFF);
    int b = (int)( v        & 0xFF);
    return r | (g << 8) | (b << 16);   /* Scintilla BGR / Windows COLORREF */
}

/* Scintilla BGR → RRGGBB string (for XML serialisation) */
static void bgr_to_rrggbb(int bgr, char out[7])
{
    int r = bgr & 0xFF;
    int g = (bgr >> 8)  & 0xFF;
    int b = (bgr >> 16) & 0xFF;
    snprintf(out, 7, "%02X%02X%02X", r, g, b);
}

/* ------------------------------------------------------------------ */
/* Block management                                                    */
/* ------------------------------------------------------------------ */

static void free_blocks(void)
{
    for (int i = 0; i < s_block_count; i++)
        g_free(s_blocks[i].entries);
    g_free(s_blocks);
    s_blocks      = NULL;
    s_block_count = 0;
    s_block_cap   = 0;
}

static LexerBlock *get_or_create_block(const char *id)
{
    for (int i = 0; i < s_block_count; i++)
        if (strcmp(s_blocks[i].id, id) == 0)
            return &s_blocks[i];

    if (s_block_count >= s_block_cap) {
        s_block_cap = s_block_cap ? s_block_cap * 2 : 64;
        s_blocks = g_realloc(s_blocks, (gsize)(s_block_cap * (int)sizeof(LexerBlock)));
    }
    LexerBlock *b = &s_blocks[s_block_count++];
    memset(b, 0, sizeof(*b));
    g_strlcpy(b->id, id, sizeof(b->id));
    return b;
}

static void block_add(LexerBlock *b, const StyleEntry *e)
{
    if (b->count >= b->cap) {
        b->cap = b->cap ? b->cap * 2 : 16;
        b->entries = g_realloc(b->entries, (gsize)(b->cap * (int)sizeof(StyleEntry)));
    }
    b->entries[b->count++] = *e;
}

/* Overwrite an existing entry by name, or append. */
static void block_upsert(LexerBlock *b, const StyleEntry *e)
{
    for (int i = 0; i < b->count; i++) {
        if (strcmp(b->entries[i].name, e->name) == 0 &&
            b->entries[i].style_id == e->style_id) {
            b->entries[i] = *e;
            return;
        }
    }
    block_add(b, e);
}

/* ------------------------------------------------------------------ */
/* System monospace font detection                                     */
/* ------------------------------------------------------------------ */

/* Returns a newly-allocated string (caller must g_free).
 * Tries GSettings first; falls back to "Monospace 10" conventions. */
static char *detect_monospace_font(int *size_out)
{
    char *name = NULL;
    int   size = 10;

#if defined(HAVE_GSETTINGS) || !defined(NO_GSETTINGS)
    GSettingsSchemaSource *src =
        g_settings_schema_source_get_default();
    GSettingsSchema *schema = src ?
        g_settings_schema_source_lookup(src,
            "org.gnome.desktop.interface", TRUE) : NULL;
    if (schema) {
        g_settings_schema_unref(schema);
        GSettings *gs = g_settings_new("org.gnome.desktop.interface");
        gchar *val = g_settings_get_string(gs, "monospace-font-name");
        g_object_unref(gs);
        if (val && *val) {
            /* Format is "Font Name SIZE", e.g. "Monospace 10" */
            gchar *last_space = strrchr(val, ' ');
            if (last_space && *(last_space + 1)) {
                int sz = atoi(last_space + 1);
                if (sz > 4 && sz < 100) {
                    size = sz;
                    *last_space = '\0';
                }
            }
            name = g_strdup(val);
        }
        g_free(val);
    }
#endif

    if (!name || !*name) {
        g_free(name);
        name = g_strdup("Monospace");
    }
    if (size_out) *size_out = size;
    return name;
}

/* ------------------------------------------------------------------ */
/* Installed-font check — npplnx-y2m.2 (macOS 0f19c61                 */
/* installedEditorFont). Theme/stylers XMLs carry font family names,  */
/* and Windows/macOS-sourced ones name fonts a stock Linux doesn't    */
/* have — fontconfig then silently resolves Monaco, Menlo, Source     */
/* Code Pro etc. to Noto Sans, a PROPORTIONAL face, and columns stop  */
/* aligning. Unknown names fall back at the SCI boundary; the store   */
/* keeps the XML's own value, exactly like macOS.                     */
/* ------------------------------------------------------------------ */

#ifndef NPP_TUI
#include <pango/pangocairo.h>

/* Cached case-insensitive set of installed family names. */
static GHashTable *installed_font_set(void)
{
    static GHashTable *set = NULL;
    if (set) return set;
    set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    PangoFontFamily **fams = NULL;
    int n = 0;
    pango_font_map_list_families(pango_cairo_font_map_get_default(),
                                 &fams, &n);
    for (int i = 0; i < n; i++)
        g_hash_table_add(set,
            g_utf8_strdown(pango_font_family_get_name(fams[i]), -1));
    g_free(fams);
    /* fontconfig generics always resolve sensibly — keep deliberate
     * choices like "Sans" or "Serif" even if Pango lists no family of
     * that exact name. */
    static const char *generics[] = { "sans", "serif", "sans-serif",
                                      "monospace", NULL };
    for (int i = 0; generics[i]; i++)
        if (!g_hash_table_contains(set, generics[i]))
            g_hash_table_add(set, g_strdup(generics[i]));
    return set;
}
#endif /* !NPP_TUI */

gboolean stylestore_font_installed(const char *name)
{
#ifdef NPP_TUI
    (void)name;
    return TRUE;          /* curses: fonts are the terminal's business */
#else
    if (!name || !*name) return TRUE;
    char *lower = g_utf8_strdown(name, -1);
    gboolean ok = g_hash_table_contains(installed_font_set(), lower);
    g_free(lower);
    return ok;
#endif
}

const char *stylestore_resolve_font(const char *name)
{
    /* Empty passes through: the store-level Default Style fallback
     * already covers it (macOS: "the style store's Menlo/11 fallback"). */
    if (!name || !*name) return name;
    if (stylestore_font_installed(name)) return name;
    /* Model-default face first (macOS falls back to Menlo, ITS model
     * default; ours is DejaVu Sans Mono), then the desktop monospace. */
    static char fallback[128] = "";
    if (!fallback[0]) {
        if (stylestore_font_installed("DejaVu Sans Mono")) {
            g_strlcpy(fallback, "DejaVu Sans Mono", sizeof(fallback));
        } else {
            char *f = detect_monospace_font(NULL);
            g_strlcpy(fallback, f, sizeof(fallback));
            g_free(f);
        }
    }
    return fallback;
}

/* ------------------------------------------------------------------ */
/* GMarkupParser callbacks (SAX-style)                                */
/* ------------------------------------------------------------------ */

typedef struct {
    gboolean in_global;
    char     current_lexer[64];
} PCtx;

static const char *attr_val(const gchar **names, const gchar **vals,
                             const char *key)
{
    for (int i = 0; names[i]; i++)
        if (strcmp(names[i], key) == 0)
            return vals[i];
    return NULL;
}

static void on_start(GMarkupParseContext *ctx,
                     const gchar *el,
                     const gchar **names,
                     const gchar **vals,
                     gpointer ud,
                     GError **err)
{
    (void)ctx; (void)err;
    PCtx *pc = (PCtx *)ud;

    if (strcmp(el, "GlobalStyles") == 0) {
        pc->in_global = TRUE;
        g_strlcpy(pc->current_lexer, "global", sizeof(pc->current_lexer));
        return;
    }
    if (strcmp(el, "LexerType") == 0) {
        pc->in_global = FALSE;
        const char *n = attr_val(names, vals, "name");
        if (n)
            g_strlcpy(pc->current_lexer, n, sizeof(pc->current_lexer));
        else
            pc->current_lexer[0] = '\0';
        return;
    }

    gboolean is_widget = (strcmp(el, "WidgetStyle") == 0);
    gboolean is_words  = (strcmp(el, "WordsStyle")  == 0);

    if (!((is_widget && pc->in_global) || (is_words && !pc->in_global)))
        return;
    if (!pc->current_lexer[0]) return;

    StyleEntry e;
    memset(&e, 0, sizeof(e));
    e.fg = e.bg = e.bold = e.italic = e.underline = -1;
    e.font_size = 0;

    const char *v;
    if ((v = attr_val(names, vals, "name")))
        g_strlcpy(e.name, v, sizeof(e.name));
    if ((v = attr_val(names, vals, "styleID")))
        e.style_id = atoi(v);
    if ((v = attr_val(names, vals, "fgColor")) && strlen(v) == 6)
        e.fg = parse_rrggbb(v);
    if ((v = attr_val(names, vals, "bgColor")) && strlen(v) == 6)
        e.bg = parse_rrggbb(v);
    if ((v = attr_val(names, vals, "fontStyle"))) {
        int fs = atoi(v);
        e.bold      = (fs & 1) ? 1 : 0;
        e.italic    = (fs & 2) ? 1 : 0;
        e.underline = (fs & 4) ? 1 : 0;
    }
    if ((v = attr_val(names, vals, "fontName")) && *v)
        g_strlcpy(e.font_name, v, sizeof(e.font_name));
    if ((v = attr_val(names, vals, "fontSize")) && *v)
        e.font_size = atoi(v);

    LexerBlock *b = get_or_create_block(pc->current_lexer);
    block_upsert(b, &e);
}

static void on_end(GMarkupParseContext *ctx,
                   const gchar *el,
                   gpointer ud,
                   GError **err)
{
    (void)ctx; (void)err;
    PCtx *pc = (PCtx *)ud;
    if (strcmp(el, "GlobalStyles") == 0) pc->in_global = FALSE;
}

/* Escape bare & characters that are not part of a valid XML entity.
   NPP theme files sometimes contain unescaped & in attribute values. */
static gchar *fix_bare_ampersands(const gchar *src, gsize len)
{
    GString *out = g_string_sized_new(len + 64);
    for (gsize i = 0; i < len; i++) {
        if (src[i] != '&') { g_string_append_c(out, src[i]); continue; }
        /* Look ahead: valid entity = &#…; or &name; */
        gboolean valid = FALSE;
        if (i + 1 < len) {
            if (src[i+1] == '#') {
                valid = TRUE;
            } else {
                gsize j = i + 1;
                while (j < len && j < i + 20 && (g_ascii_isalnum(src[j]) || src[j] == '_'))
                    j++;
                if (j < len && src[j] == ';' && j > i + 1)
                    valid = TRUE;
            }
        }
        g_string_append(out, valid ? "&" : "&amp;");
    }
    return g_string_free(out, FALSE);
}

/* Parse a single XML file, merging into s_blocks. */
static void parse_file(const char *path)
{
    gchar  *contents = NULL;
    gsize   len      = 0;
    GError *err      = NULL;

    if (!g_file_get_contents(path, &contents, &len, &err)) {
        if (err) { g_warning("stylestore: %s", err->message); g_error_free(err); }
        return;
    }

    gchar *fixed = fix_bare_ampersands(contents, len);
    g_free(contents);
    gsize fixed_len = strlen(fixed);

    GMarkupParser parser = { on_start, on_end, NULL, NULL, NULL };
    PCtx pc = { FALSE, "" };
    GMarkupParseContext *ctx =
        g_markup_parse_context_new(&parser, G_MARKUP_DEFAULT_FLAGS, &pc, NULL);

    err = NULL;
    if (!g_markup_parse_context_parse(ctx, fixed, (gssize)fixed_len, &err))
        g_warning("stylestore: parse error in %s: %s", path,
                  err ? err->message : "?");
    if (err) g_error_free(err);
    g_markup_parse_context_free(ctx);
    g_free(fixed);
}

/* ------------------------------------------------------------------ */
/* Empty-font fallback for Default Style — npplnx-y2m.3 decision      */
/* ------------------------------------------------------------------ */

/* Give an empty Default Style a concrete face and size so the inherit
 * cascade has a base: DejaVu Sans Mono 10, the model values (macOS
 * inherits globalFontName -> Menlo, globalFontSize -> 11 the same way),
 * with the desktop monospace as the no-DejaVu fallback. Every bundled
 * theme ships with an emptied Default Style since macOS 13c303d, so
 * this IS the face themes render in. Named fonts stay in the store
 * whether installed or not — stylestore_resolve_font substitutes at
 * the SCI boundary (npplnx-y2m.2); the old Courier New/Lucida Console
 * store rewrite is folded into that. */
static void fix_default_font(void)
{
    for (int i = 0; i < s_block_count; i++) {
        if (strcmp(s_blocks[i].id, "global") != 0) continue;
        LexerBlock *b = &s_blocks[i];
        for (int j = 0; j < b->count; j++) {
            StyleEntry *e = &b->entries[j];
            if (strcmp(e->name, "Default Style") != 0) continue;
            if (e->font_name[0] == '\0') {
                if (stylestore_font_installed("DejaVu Sans Mono")) {
                    g_strlcpy(e->font_name, "DejaVu Sans Mono",
                              sizeof(e->font_name));
                } else {
                    char *font = detect_monospace_font(NULL);
                    g_strlcpy(e->font_name, font, sizeof(e->font_name));
                    g_free(font);
                }
            }
            if (e->font_size <= 0) e->font_size = 10;
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public: init / load / save                                         */
/* ------------------------------------------------------------------ */

void stylestore_init(const char *xml_path)
{
    if (s_loaded) return;
    s_loaded = TRUE;

    char model_path[512];
    if (xml_path)
        g_strlcpy(model_path, xml_path, sizeof(model_path));
    else
        snprintf(model_path, sizeof(model_path),
                 RESOURCES_DIR "/stylers.model.xml");

    parse_file(model_path);
    fix_default_font();
    s_active_path[0] = '\0';

    /* Overlay user overrides from the user data dir's stylers.xml */
    {
        gchar *user_path = npp_user_file(NULL, "stylers.xml");
        if (g_file_test(user_path, G_FILE_TEST_EXISTS))
            parse_file(user_path);
        g_free(user_path);
    }
}

const char *stylestore_active_theme_path(void)
{
    return s_active_path;
}

void stylestore_load_theme(const char *path)
{
    free_blocks();
    s_loaded = FALSE;

    if (path && *path) {
        /* Load theme file as the sole source */
        parse_file(path);
        fix_default_font();
        g_strlcpy(s_active_path, path, sizeof(s_active_path));
        s_loaded = TRUE;
    } else {
        /* "Default" = the user's stylers.xml when it exists, else the
         * pristine model — macOS reads the user file first
         * (StyleConfiguratorWindowController.mm:155). The old model-only
         * load erased saved customizations at every light-mode startup
         * (theme.c reloads "Default" on appearance resolution). The #6
         * concern (stale theme content leaking through stylers.xml) is
         * addressed at the SAVE side: edits made while a named theme is
         * active are written to the user's copy of that theme, never to
         * stylers.xml. */
        gchar *user_path = npp_user_file(NULL, "stylers.xml");
        if (g_file_test(user_path, G_FILE_TEST_EXISTS)) {
            parse_file(user_path);
        } else {
            parse_file(RESOURCES_DIR "/stylers.model.xml");
        }
        g_free(user_path);
        fix_default_font();
        s_active_path[0] = '\0';
        s_loaded = TRUE;
    }
}

void stylestore_save_user(void)
{
    stylestore_save_active(NULL);
}

/* Write the current store to the ACTIVE style file — the user's
 * stylers.xml for the Default theme, or the user's copy of the named
 * theme (macOS _writeOverridesToXML picks the target the same way).
 * Keeping theme edits out of stylers.xml is what lets "Default" load
 * the user file without resurrecting stale theme colours (#6). */
void stylestore_save_active(const char *theme_name)
{
    gchar *dir = npp_user_dir();
    g_mkdir_with_parents(dir, 0755);

    char path[1024];
    if (theme_name && *theme_name && strcmp(theme_name, "Default") != 0) {
        snprintf(path, sizeof(path), "%s/themes", dir);
        g_mkdir_with_parents(path, 0755);
        snprintf(path, sizeof(path), "%s/themes/%s.xml", dir, theme_name);
    } else {
        snprintf(path, sizeof(path), "%s/stylers.xml", dir);
    }
    g_free(dir);

    FILE *f = fopen(path, "w");
    if (!f) { g_warning("stylestore: cannot write %s", path); return; }

    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n");
    fprintf(f, "<NotepadPlus>\n");

    /* Global styles */
    fprintf(f, "    <GlobalStyles>\n");
    for (int i = 0; i < s_block_count; i++) {
        if (strcmp(s_blocks[i].id, "global") != 0) continue;
        LexerBlock *b = &s_blocks[i];
        for (int j = 0; j < b->count; j++) {
            StyleEntry *e = &b->entries[j];
            char fg_s[8] = "", bg_s[8] = "";
            char fsz_s[8] = "";
            if (e->fg >= 0) bgr_to_rrggbb(e->fg, fg_s);
            if (e->bg >= 0) bgr_to_rrggbb(e->bg, bg_s);
            if (e->font_size > 0) snprintf(fsz_s, sizeof(fsz_s), "%d", e->font_size);
            int fs = 0;
            if (e->bold > 0) fs |= 1;
            if (e->italic > 0) fs |= 2;
            if (e->underline > 0) fs |= 4;
            fprintf(f, "        <WidgetStyle name=\"%s\" styleID=\"%d\""
                    " fgColor=\"%s\" bgColor=\"%s\""
                    " fontName=\"%s\" fontSize=\"%s\""
                    " fontStyle=\"%d\" />\n",
                    e->name, e->style_id,
                    fg_s, bg_s,
                    e->font_name,
                    fsz_s,
                    fs);
        }
        break;
    }
    fprintf(f, "    </GlobalStyles>\n");

    /* Lexer styles */
    fprintf(f, "    <LexerStyles>\n");
    for (int i = 0; i < s_block_count; i++) {
        if (strcmp(s_blocks[i].id, "global") == 0) continue;
        LexerBlock *b = &s_blocks[i];
        fprintf(f, "        <LexerType name=\"%s\" desc=\"\" excluded=\"no\">\n",
                b->id);
        for (int j = 0; j < b->count; j++) {
            StyleEntry *e = &b->entries[j];
            char fg_s[8] = "", bg_s[8] = "";
            if (e->fg >= 0) bgr_to_rrggbb(e->fg, fg_s);
            if (e->bg >= 0) bgr_to_rrggbb(e->bg, bg_s);
            int fs = 0;
            if (e->bold > 0) fs |= 1;
            if (e->italic > 0) fs |= 2;
            if (e->underline > 0) fs |= 4;
            fprintf(f, "            <WordsStyle name=\"%s\" styleID=\"%d\""
                    " fgColor=\"%s\" bgColor=\"%s\""
                    " fontName=\"%s\" fontSize=\"%d\""
                    " fontStyle=\"%d\" />\n",
                    e->name, e->style_id,
                    fg_s, bg_s,
                    e->font_name,
                    e->font_size,
                    fs);
        }
        fprintf(f, "        </LexerType>\n");
    }
    fprintf(f, "    </LexerStyles>\n");
    fprintf(f, "</NotepadPlus>\n");
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* SCI helper                                                          */
/* ------------------------------------------------------------------ */

static sptr_t sci_msg(GtkWidget *sci, unsigned int m, uptr_t w, sptr_t l)
{
    return scintilla_send_message(SCINTILLA(sci), m, w, l);
}

static const StyleEntry *find_global(const char *name);

static void apply_entry(GtkWidget *sci, int sid, const StyleEntry *e)
{
    /* GAP-43 — Global override (macOS d713bbc / Windows parity): each
     * checked "Force ... for all styles" flag substitutes that attribute
     * from the "Global override" entry into EVERY style, STYLE_DEFAULT
     * included. */
    StyleEntry eff = *e;
    if (g_prefs.gov_fg || g_prefs.gov_bg || g_prefs.gov_font ||
        g_prefs.gov_font_size || g_prefs.gov_bold || g_prefs.gov_italic ||
        g_prefs.gov_underline) {
        const StyleEntry *gov = find_global("Global override");
        if (gov) {
            if (g_prefs.gov_fg && gov->fg >= 0)   eff.fg = gov->fg;
            if (g_prefs.gov_bg && gov->bg >= 0)   eff.bg = gov->bg;
            if (g_prefs.gov_font && gov->font_name[0])
                g_strlcpy(eff.font_name, gov->font_name,
                          sizeof(eff.font_name));
            if (g_prefs.gov_font_size && gov->font_size > 0)
                eff.font_size = gov->font_size;
            /* Flag-only substitution mirrors macOS: the override's state
             * wins outright (absent attr counts as "off"). */
            if (g_prefs.gov_bold)      eff.bold      = gov->bold > 0;
            if (g_prefs.gov_italic)    eff.italic    = gov->italic > 0;
            if (g_prefs.gov_underline) eff.underline = gov->underline > 0;
        }
    }

    if (eff.fg >= 0) sci_msg(sci, SCI_STYLESETFORE, (uptr_t)sid, eff.fg);
    if (eff.bg >= 0) sci_msg(sci, SCI_STYLESETBACK, (uptr_t)sid, eff.bg);
    if (eff.bold      >= 0) sci_msg(sci, SCI_STYLESETBOLD,      (uptr_t)sid, eff.bold);
    if (eff.italic    >= 0) sci_msg(sci, SCI_STYLESETITALIC,    (uptr_t)sid, eff.italic);
    if (eff.underline >= 0) sci_msg(sci, SCI_STYLESETUNDERLINE, (uptr_t)sid, eff.underline);
    if (eff.font_name[0])
        sci_msg(sci, SCI_STYLESETFONT, (uptr_t)sid,
                (sptr_t)stylestore_resolve_font(eff.font_name));
    if (eff.font_size > 0)
        sci_msg(sci, SCI_STYLESETSIZE, (uptr_t)sid, eff.font_size);
}

static const StyleEntry *find_global(const char *name)
{
    for (int i = 0; i < s_block_count; i++) {
        if (strcmp(s_blocks[i].id, "global") != 0) continue;
        LexerBlock *b = &s_blocks[i];
        for (int j = 0; j < b->count; j++)
            if (strcmp(b->entries[j].name, name) == 0)
                return &b->entries[j];
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public: apply functions                                             */
/* ------------------------------------------------------------------ */

void stylestore_apply_default(GtkWidget *sci)
{
    const StyleEntry *def = find_global("Default Style");
    if (!def) return;
    apply_entry(sci, STYLE_DEFAULT, def);
    if (def->fg >= 0)
        sci_msg(sci, SCI_SETCARETFORE, (uptr_t)def->fg, 0);
}

void stylestore_apply_global(GtkWidget *sci)
{
    const StyleEntry *ln = find_global("Line number margin");
    if (ln) apply_entry(sci, STYLE_LINENUMBER, ln);

    const StyleEntry *ig = find_global("Indent guideline style");
    if (ig) apply_entry(sci, 37, ig);

    const StyleEntry *bh = find_global("Brace highlight style");
    if (bh) apply_entry(sci, STYLE_BRACELIGHT, bh);

    const StyleEntry *bb = find_global("Bad brace colour");
    if (bb) apply_entry(sci, STYLE_BRACEBAD, bb);

    const StyleEntry *cc = find_global("Caret colour");
    if (cc && cc->fg >= 0)
        sci_msg(sci, SCI_SETCARETFORE, (uptr_t)cc->fg, 0);

    const StyleEntry *cl = find_global("Current line background colour");
    if (cl && cl->bg >= 0) {
        sci_msg(sci, SCI_SETCARETLINEVISIBLE, 1, 0);
        sci_msg(sci, SCI_SETCARETLINEBACK,    (uptr_t)cl->bg, 0);
    }

    const StyleEntry *sel = find_global("Selected text colour");
    if (sel && sel->bg >= 0)
        sci_msg(sci, SCI_SETSELBACK, 1, sel->bg);

    const StyleEntry *ws = find_global("White space symbol");
    if (ws && ws->fg >= 0)
        sci_msg(sci, SCI_SETWHITESPACEFORE, 1, ws->fg);

    stylestore_apply_fold_marks(sci);
}

/* Fold-margin colour plus the 7 fold-marker glyph colours. Factored out so
 * the Search Results panel's fold marks match the editor's exactly. Safe to
 * call before a theme is loaded — find_global() then yields the fallbacks. */
/* Public lookup of a GlobalStyles entry by name (macOS
 * globalStyleNamed:) — GAP-43/44 consumers outside this file. */
gboolean stylestore_get_global_entry(const char *name, NppStyleEntry *out)
{
    const StyleEntry *e = find_global(name);
    if (!e || !out) return FALSE;
    g_strlcpy(out->name, e->name, sizeof(out->name));
    out->style_id  = e->style_id;
    out->fg        = e->fg;
    out->bg        = e->bg;
    out->bold      = e->bold;
    out->italic    = e->italic;
    out->underline = e->underline;
    g_strlcpy(out->font_name, e->font_name, sizeof(out->font_name));
    out->font_size = e->font_size;
    return TRUE;
}

void stylestore_apply_fold_marks(GtkWidget *sci)
{
    const StyleEntry *fm = find_global("Fold margin");
    int fmbg = (fm && fm->bg >= 0) ? fm->bg : 0xE9E9E9;
    sci_msg(sci, SCI_SETFOLDMARGINCOLOUR,   1, fmbg);
    sci_msg(sci, SCI_SETFOLDMARGINHICOLOUR, 1, fmbg);

    const StyleEntry *fold        = find_global("Fold");
    const StyleEntry *fold_active = find_global("Fold active");
    int fold_fg     = (fold && fold->fg >= 0) ? fold->fg : 0x808080;
    int fold_bg     = (fold && fold->bg >= 0) ? fold->bg : 0xF3F3F3;
    /* SCI_MARKERSETBACKSELECTED highlights the fold block under the
     * caret. macOS defaults to red (0x0000CC BGR == #CC0000) when no
     * "Fold active" entry is set. */
    int fold_active_fg = (fold_active && fold_active->fg >= 0)
                         ? fold_active->fg : 0x0000CC;
    /* All 7 fold markers: FOLDEREND .. FOLDEROPEN (25..31) — covers the
     * box/circle/arrow glyphs plus the connector lines (FOLDERSUB,
     * TCORNER, LCORNER). Mirrors macOS EditorView.mm:1555-1569 which
     * iterates the same range and calls FORE/BACK/BACKSELECTED for each. */
    for (int mn = SC_MARKNUM_FOLDEREND; mn <= SC_MARKNUM_FOLDEROPEN; mn++) {
        sci_msg(sci, SCI_MARKERSETFORE,         (uptr_t)mn, fold_fg);
        sci_msg(sci, SCI_MARKERSETBACK,         (uptr_t)mn, fold_bg);
        sci_msg(sci, SCI_MARKERSETBACKSELECTED, (uptr_t)mn, fold_active_fg);
    }
    sci_msg(sci, SCI_MARKERENABLEHIGHLIGHT, 1, 0);
}

void stylestore_apply_lexer(GtkWidget *sci, const char *lexer_id)
{
    if (!s_loaded || !lexer_id || !*lexer_id) return;

    char lid[64];
    g_strlcpy(lid, lexer_id, sizeof(lid));
    for (int i = 0; lid[i]; i++) lid[i] = (char)tolower((unsigned char)lid[i]);

    LexerBlock *b = NULL;
    for (int i = 0; i < s_block_count; i++) {
        if (strcmp(s_blocks[i].id, lid) == 0) { b = &s_blocks[i]; break; }
    }
    if (!b || !b->count) return;

    for (int j = 0; j < b->count; j++)
        apply_entry(sci, b->entries[j].style_id, &b->entries[j]);
}

/* ------------------------------------------------------------------ */
/* Public: read / edit access                                         */
/* ------------------------------------------------------------------ */

int stylestore_block_count(void)
{
    return s_block_count;
}

const char *stylestore_block_id(int idx)
{
    if (idx < 0 || idx >= s_block_count) return NULL;
    return s_blocks[idx].id;
}

int stylestore_entry_count(int block_idx)
{
    if (block_idx < 0 || block_idx >= s_block_count) return 0;
    return s_blocks[block_idx].count;
}

gboolean stylestore_get_entry(int block_idx, int entry_idx,
                               NppStyleEntry *out)
{
    if (block_idx < 0 || block_idx >= s_block_count) return FALSE;
    LexerBlock *b = &s_blocks[block_idx];
    if (entry_idx < 0 || entry_idx >= b->count) return FALSE;
    *out = b->entries[entry_idx];
    return TRUE;
}

gboolean stylestore_set_entry(int block_idx, int entry_idx,
                               const NppStyleEntry *in)
{
    if (block_idx < 0 || block_idx >= s_block_count) return FALSE;
    LexerBlock *b = &s_blocks[block_idx];
    if (entry_idx < 0 || entry_idx >= b->count) return FALSE;
    b->entries[entry_idx] = *in;
    return TRUE;
}
