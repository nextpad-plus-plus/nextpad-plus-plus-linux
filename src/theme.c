/* theme.c — Dark / Light / Auto appearance manager.
 *
 * Wires three layers together:
 *
 *   1. GTK chrome:           gtk-application-prefer-dark-theme via GtkSettings.
 *   2. Desktop "Auto" sense: org.gnome.desktop.interface / color-scheme.
 *   3. Scintilla colors:     load the matching stylers XML into stylestore,
 *                            seed STYLE_DEFAULT fg/bg on every open editor,
 *                            then trigger editor_reapply_styles() so the
 *                            common path (default → STYLECLEARALL → global →
 *                            lexer) re-runs identically to a tab open.
 *
 * Theme-XML resolution order, for current mode m ∈ {dark, light}:
 *
 *   ~/.nextpad++/themes/<preset>-<m>.xml
 *   <resources>/themes/<preset>-<m>.xml
 *   ~/.nextpad++/themes/<preset>.xml
 *   <resources>/themes/<preset>.xml
 *
 * When preset == "Default" / empty:
 *   dark  -> DarkModeDefault.xml (user dir, then bundle)
 *   light -> reload stylers.model.xml via stylestore_load_theme(NULL)
 *
 * The "auto" mode resolves to dark/light via the GNOME color-scheme key;
 * if GIO can't open the schema (older or non-GNOME desktops), we fall
 * back to light — matching the macOS port's behavior when system
 * appearance is unavailable.
 */
#include "theme.h"
#include "gtk_compat.h"
#include "prefs.h"
#include "paths.h"
#include "stylestore.h"
#include "editor.h"
#include "sci_c.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Baseline STYLE_DEFAULT colors                                       */
/* ------------------------------------------------------------------ */

/* Scintilla COLORREF is BGR. Both endpoints here are gray so the byte
 * order doesn't matter, but spelling it out keeps the convention clear. */
#define BGR(r,g,b)   ( (int)((r) & 0xFF) | ((int)((g) & 0xFF) << 8) | ((int)((b) & 0xFF) << 16) )

#define DARK_BG   BGR(0x1E, 0x1E, 0x1E)
#define DARK_FG   BGR(0xD4, 0xD4, 0xD4)
#define LIGHT_BG  BGR(0xFF, 0xFF, 0xFF)
#define LIGHT_FG  BGR(0x00, 0x00, 0x00)

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* Resolve "auto" to a concrete dark/light using the GNOME color-scheme.
 * Returns TRUE for dark. */
static gboolean auto_is_dark(void)
{
    gboolean dark = FALSE;
    /* g_settings_schema_source_lookup avoids the abort GSettings would
     * trigger if the schema is missing (non-GNOME, minimal install). */
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (!src) return FALSE;
    GSettingsSchema *schema = g_settings_schema_source_lookup(
        src, "org.gnome.desktop.interface", TRUE);
    if (!schema) return FALSE;

    /* The "color-scheme" key was added in GNOME 42 (2022). Older schemas
     * lack it; check before reading so we don't trip g_settings_get_string's
     * fatal "no such key" path. */
    if (g_settings_schema_has_key(schema, "color-scheme")) {
        GSettings *s = g_settings_new("org.gnome.desktop.interface");
        if (s) {
            gchar *v = g_settings_get_string(s, "color-scheme");
            if (v && strcmp(v, "prefer-dark") == 0) dark = TRUE;
            g_free(v);
            g_object_unref(s);
        }
    }
    g_settings_schema_unref(schema);
    return dark;
}

/* Try to locate "<preset>-<suffix>.xml" first in the user themes dir,
 * then in the bundled themes dir. Returns NULL if nothing matches; caller
 * owns the returned string. Pass suffix == NULL for the plain "<preset>.xml"
 * shape. */
static gchar *find_theme_xml(const char *preset, const char *suffix)
{
    if (!preset || !*preset) return NULL;
    gchar *fname = suffix
        ? g_strdup_printf("%s-%s.xml", preset, suffix)
        : g_strdup_printf("%s.xml", preset);

    gchar *user = npp_user_file("themes", fname);
    if (user && g_file_test(user, G_FILE_TEST_EXISTS)) { g_free(fname); return user; }
    g_free(user);

    gchar *bundle = npp_bundle_file("themes", fname);
    if (bundle && g_file_test(bundle, G_FILE_TEST_EXISTS)) { g_free(fname); return bundle; }
    g_free(bundle);

    g_free(fname);
    return NULL;
}

/* Seed STYLE_DEFAULT fg+bg on a single Scintilla so the editor body is
 * always at the right baseline before the lexer re-applies. We deliberately
 * do NOT send SCI_STYLECLEARALL here — editor_reapply_styles() does that
 * right after, and we'd otherwise wipe the per-style entries we just set. */
static void seed_default_style(GtkWidget *sci, int fg, int bg)
{
    if (!sci || !SCINTILLA_IS_OBJECT(sci)) return;
    scintilla_send_message(SCINTILLA(sci), SCI_STYLESETFORE,
                           (uptr_t)STYLE_DEFAULT, (sptr_t)fg);
    scintilla_send_message(SCINTILLA(sci), SCI_STYLESETBACK,
                           (uptr_t)STYLE_DEFAULT, (sptr_t)bg);
}

/* Walk every open editor tab and seed STYLE_DEFAULT. editor.c is the only
 * notebook owner; we reach pages through the public getter to avoid taking
 * a copy of its file-scope s_notebook here. */
static void seed_all_editors(int fg, int bg)
{
    GtkWidget *nb = editor_get_notebook();
    if (!nb) return;
    int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
    for (int i = 0; i < n; i++) {
        GtkWidget *sci = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), i);
        seed_default_style(sci, fg, bg);
    }
}

/* Pick & load the right Scintilla theme XML for `dark` mode given the
 * current g_prefs.theme_preset. Returns TRUE if a theme file was loaded
 * (caller can skip the baseline seed in that case — the theme's own
 * "Default Style" entry will provide colors). FALSE means we fell back to
 * the bundled model and the caller must seed STYLE_DEFAULT manually. */
static gboolean load_theme_for_mode(gboolean dark)
{
    const char *preset = g_prefs.theme_preset;
    const gboolean is_default = (!preset[0] || strcmp(preset, "Default") == 0);

    /* "Default" preset: dark → DarkModeDefault, light → bundled model. */
    if (is_default) {
        if (dark) {
            gchar *p = find_theme_xml("DarkModeDefault", NULL);
            if (p) { stylestore_load_theme(p); g_free(p); return TRUE; }
            return FALSE;  /* dark requested but no DarkModeDefault — seed only */
        }
        stylestore_load_theme(NULL);   /* light = stylers.model.xml */
        return TRUE;
    }

    /* Named preset: try the mode-specific variant first, fall through to
     * the plain "<preset>.xml" so themes that ship without dark/light
     * splits still work. */
    const char *suffix = dark ? "dark" : "light";
    gchar *p = find_theme_xml(preset, suffix);
    if (!p) p = find_theme_xml(preset, NULL);
    if (p) { stylestore_load_theme(p); g_free(p); return TRUE; }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* Effective dark/light of the last theme_apply — the Modern CSS follows
 * it (GAP-70). */
static gboolean s_effective_dark = FALSE;

gboolean theme_effective_dark(void)
{
    return s_effective_dark;
}

gboolean theme_resolve_is_dark(ThemeMode mode)
{
    switch (mode) {
        case THEME_DARK:  return TRUE;
        case THEME_LIGHT: return FALSE;
        case THEME_AUTO:
        default:          return auto_is_dark();
    }
}

/* Does `name` provide a gtk-4.0 stylesheet in any of GTK's theme search
 * locations? (GTK also accepts gtk.gresource-only themes, but every theme
 * that ships one — Yaru, Adwaita — ships gtk.css alongside it.) */
static gboolean theme_css_exists(const char *name)
{
    gchar *p = g_build_filename(g_get_user_data_dir(), "themes",
                                name, "gtk-4.0", "gtk.css", NULL);
    gboolean ok = g_file_test(p, G_FILE_TEST_EXISTS);
    g_free(p);
    if (ok) return TRUE;

    p = g_build_filename(g_get_home_dir(), ".themes",
                         name, "gtk-4.0", "gtk.css", NULL);
    ok = g_file_test(p, G_FILE_TEST_EXISTS);
    g_free(p);
    if (ok) return TRUE;

    const char *const *dirs = g_get_system_data_dirs();
    for (int i = 0; dirs && dirs[i]; i++) {
        p = g_build_filename(dirs[i], "themes",
                             name, "gtk-4.0", "gtk.css", NULL);
        ok = g_file_test(p, G_FILE_TEST_EXISTS);
        g_free(p);
        if (ok) return TRUE;
    }
    return FALSE;
}

void theme_apply_gtk_settings(gboolean dark)
{
    GtkSettings *s = gtk_settings_get_default();
    if (!s) return;

    /* gtk-application-prefer-dark-theme selects the DARK VARIANT of the
     * current theme; it cannot select a lighter one. When the desktop is
     * in dark mode Ubuntu hands GTK "Yaru-dark" as the theme itself, so
     * forcing Light must also swap gtk-theme-name to the light sibling
     * ("Yaru-dark" → "Yaru") or menu/status-bar text stays white on our
     * light chrome. The dark direction needs no name change — the flag
     * picks the theme's own gtk-dark.css. */
    if (!dark) {
        gchar *cur = NULL;
        g_object_get(s, "gtk-theme-name", &cur, NULL);
        size_t len = cur ? strlen(cur) : 0;
        if (len > 5 && g_ascii_strcasecmp(cur + len - 5, "-dark") == 0) {
            gchar *light = g_strndup(cur, len - 5);
            /* GTK's built-in "Default" is compiled in — always a safe
             * light fallback when the stripped sibling isn't installed. */
            g_object_set(s, "gtk-theme-name",
                         theme_css_exists(light) ? light : "Default", NULL);
            g_free(light);
        }
        g_free(cur);
    }
    g_object_set(s, "gtk-application-prefer-dark-theme", dark, NULL);
}

/* Round the BOTTOM window corners to match the top (user request,
 * 2026-08-12). GTK themes deliberately ship top-only rounding for
 * plain-GTK4 apps (Yaru: `window.csd { border-radius: 12px 12px 0 0 }`,
 * GTK's built-in Default: `8px 8px 0 0`) while libadwaita apps round
 * all four — that mismatch is why System Monitor has round bottoms and
 * we did not. 12px = Yaru's top radius, so top and bottom agree on
 * Ubuntu and every window (main, floating panels, dialogs) gets the
 * uniform libadwaita-style outline. GtkWindow clips its content to the
 * CSS box (verified: opaque children render with the corner cut), so
 * the status bar / panel bodies need no changes. Maximized, fullscreen
 * and tiled states keep square corners — GTK sorts providers by
 * priority before specificity, so without the :not() guards this rule
 * would defeat the theme's `window.maximized { border-radius: 0 }`.
 * `.solid-csd` (non-composited X11) stays square like every other app
 * there; NPP_ROUND_TEST extends the rule to it so a compositor-less
 * Xvfb can render the corners for the test battery. */
static GtkCssProvider *s_corner_css = NULL;

static void theme_install_corner_css(void)
{
    if (s_corner_css) return;
    s_corner_css = gtk_css_provider_new();
    GString *css = g_string_new(
        "window.csd:not(.maximized):not(.fullscreen):not(.tiled)"
        ":not(.tiled-top):not(.tiled-bottom):not(.tiled-left)"
        ":not(.tiled-right) {\n"
        "  border-radius: 12px;\n"
        "}\n");
    if (g_getenv("NPP_ROUND_TEST"))
        /* Headless X11 without a compositor gets NO csd/solid-csd class
         * at all — match bare `window` so the Xvfb battery can render
         * the rounding. Never set outside tests. */
        g_string_append(css,
            "window {\n  border-radius: 12px;\n}\n");
    gtk_css_provider_load_from_data(s_corner_css, css->str, -1);
    g_string_free(css, TRUE);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(s_corner_css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
}

/* Tooltips: GTK themes ship DARK tooltips in BOTH variants (Adwaita and
 * Yaru alike), while macOS pairs the tooltip with the mode — light grey
 * with near-black text in light mode (user request 2026-09-29, macOS
 * screenshots). Dark mode keeps the theme's own dark tooltip untouched;
 * light mode swaps in the macOS-like palette. Provider priority beats
 * theme specificity (GTK sorts providers before selectors), so plain
 * `tooltip` reliably overrides the theme's `tooltip.background`. */
static GtkCssProvider *s_tooltip_css = NULL;

static void theme_install_tooltip_css(gboolean dark)
{
    if (!s_tooltip_css) {
        s_tooltip_css = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(), GTK_STYLE_PROVIDER(s_tooltip_css),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
    }
    gtk_css_provider_load_from_data(s_tooltip_css,
        dark ? "" :
        "tooltip, tooltip.background {\n"
        "  background-color: #ececec;\n"
        "  color: rgba(0,0,0,0.92);\n"
        "  border: 1px solid rgba(0,0,0,0.18);\n"
        "}\n", -1);
}

void theme_apply(ThemeMode mode)
{
    theme_install_corner_css();

    /* 1) Resolve effective dark/light. */
    gboolean dark = theme_resolve_is_dark(mode);
    s_effective_dark = dark;

    /* 2) Flip GtkSettings so all GTK chrome (menus, dialogs, scrollbars,
     *    headerbars, etc.) repaints into the right palette — including the
     *    light-variant gtk-theme-name swap when the desktop theme is dark. */
    theme_apply_gtk_settings(dark);

    /* 2b) Mode-matched tooltip palette (macOS parity, 2026-09-29). */
    theme_install_tooltip_css(dark);

    /* 3) Load matching Scintilla theme. */
    gboolean theme_loaded = load_theme_for_mode(dark);

    /* 4) Seed STYLE_DEFAULT on every open editor whenever the loaded theme
     *    didn't already carry a "Default Style" entry — keeps the editor
     *    body from rendering on a white background while in dark mode. The
     *    theme's own entries still take precedence, because the next call
     *    to editor_reapply_styles() runs stylestore_apply_default() first. */
    if (!theme_loaded) {
        seed_all_editors(dark ? DARK_FG : LIGHT_FG,
                         dark ? DARK_BG : LIGHT_BG);
    }

    /* 5) Re-run the standard styling pipeline on every tab. */
    editor_reapply_styles();

    /* 6) Keep the Modern appearance CSS (if active) in the right palette. */
    theme_modern_reload();

    /* 7) Refresh the theme-dependent chrome that lives outside this file:
     *    tab-strip CSS, toolbar icons (icons/dark vs light), tab glyphs.
     *    All three helpers no-op before their widgets exist, so the
     *    startup-time call is safe. */
    extern void main_refresh_theme_chrome(void);
    main_refresh_theme_chrome();

    /* 8) GAP-143 — panel-frame title bars (shared CSS provider + baked
     *    per-palette icons) and the Search Results palette. Both no-op
     *    before their widgets exist. */
    extern void panel_frame_retheme(void);
    panel_frame_retheme();
    extern void searchresults_apply_theme(void);
    searchresults_apply_theme();

    /* GAP-157g — plugin toolbar icons re-resolve their light/dark
     * variant against the new theme (no-op before any were added). */
    extern void toolbar_retheme_plugin_icons(void);
    toolbar_retheme_plugin_icons();
}

/* ================================================================== */
/* GAP-70 — Tahoe-inspired "Modern" appearance (CSS side).             */
/*                                                                     */
/* Restart-gated: nothing here runs unless appearance_style == 1, so   */
/* Classic stays byte-for-byte untouched. Matches the macOS Tahoe      */
/* screenshot: FLAT light-gray chrome (no gradient), the toolbar as    */
/* white capsule cards per group with a label-▾ overflow underneath    */
/* (built by toolbar.c), a flat tab strip with rounded-top tabs and a  */
/* warm active-tab tint, and an edge-to-edge editor. Colored tabs get  */
/* the full-tab tint instead of Classic's 3px stripe.                  */
/* ================================================================== */

static GtkCssProvider *s_modern_css = NULL;

/* The macOS tab-colour palette (also used by the Classic 3px stripes). */
static const char *const kTabTint[5] =
    { "#FCE386", "#A9F08C", "#7AC9F5", "#F5B67A", "#F08CF0" };

void theme_modern_reload(void)
{
    if (!s_modern_css) return;   /* Classic, or not initialised yet */
    const gboolean dark = s_effective_dark;

    /* Flat Tahoe palette. */
    const char *win_bg      = dark ? "#242427" : "#f2f2f4";
    const char *capsule_bg  = dark ? "#333338" : "#ffffff";
    const char *capsule_bd  = dark ? "alpha(#ffffff, 0.09)" : "alpha(#1a2233, 0.08)";
    const char *shadow      = dark ? "alpha(#000000, 0.35)" : "alpha(#1a2233, 0.10)";
    const char *label_fg    = dark ? "alpha(#e8eaf2, 0.70)" : "alpha(#3c3c43, 0.75)";
    const char *tab_bg      = dark ? "alpha(#ffffff, 0.05)" : "alpha(#ffffff, 0.55)";
    const char *tab_active  = dark ? "#5c4a33"              : "#f6e0c6";
    double      tint_alpha  = dark ? 0.35 : 0.55;

    GString *css = g_string_new(NULL);

    /* Flat window chrome — scoped to the main window only. */
    g_string_append_printf(css,
        "window.npp-modern { background: %s; }\n", win_bg);

    /* Toolbar container: transparent, just spacing — the capsules carry
     * the chrome. Kills Classic's bottom hairline via provider priority. */
    g_string_append(css,
        ".npp-modern .npp-toolbar {\n"
        "  background: transparent; border: none; box-shadow: none;\n"
        "  padding: 6px 8px 4px 8px;\n"
        "}\n");

    /* Capsule cards. */
    g_string_append_printf(css,
        ".npp-modern .npp-capsule {\n"
        "  background: %s;\n"
        "  border: 1px solid %s;\n"
        "  border-radius: 10px;\n"
        "  box-shadow: 0 1px 2px %s;\n"
        "  margin: 0 3px;\n"
        "  padding: 2px 6px 0px 6px;\n"
        "}\n"
        ".npp-modern .npp-capsule button {\n"
        "  padding: 2px 5px; margin: 0 1px; border-radius: 6px;\n"
        "  background: none; border: none; box-shadow: none;\n"
        "}\n"
        ".npp-modern .npp-capsule button:hover { background: alpha(%s, 0.5); }\n"
        ".npp-modern .npp-capsule button:checked { background: alpha(%s, 0.9); }\n",
        capsule_bg, capsule_bd, shadow,
        dark ? "#ffffff" : "#d8dce6",
        dark ? "#5a5a66" : "#d0d8ea");

    /* Capsule group label (plain GtkLabel, or the label-▾ GtkMenuButton). */
    g_string_append_printf(css,
        ".npp-modern .npp-capsule-label,\n"
        ".npp-modern menubutton.npp-capsule-label > button {\n"
        "  font-size: 10.5px;\n"
        "  color: %s;\n"
        "  min-height: 14px;\n"
        "  padding: 0 2px; margin: 0;\n"
        "  background: none; border: none; box-shadow: none;\n"
        "}\n"
        ".npp-modern menubutton.npp-capsule-label arrow {\n"
        "  min-height: 8px; min-width: 8px; -gtk-icon-size: 8px;\n"
        "}\n",
        label_fg);

    /* Flat tab strip: rounded-top tabs on the flat chrome, warm tint on
     * the active tab (screenshot's peach), hairline borders. */
    /* GH #16 — the wrapped multi-row strip must look IDENTICAL to the docked
     * Tahoe tabs (flat, 8px-rounded, warm-tint active, NO orange stripe), in
     * both light and dark. install_tab_color_css() gives the strip the CLASSIC
     * tab look via shared selectors; here each Tahoe tab rule ALSO lists the
     * strip equivalents (this provider is APPLICATION+10, so it wins), making
     * a wrapped Tahoe tab share the exact Tahoe styling. The strip container
     * (.npp-tabstrip) also takes the Tahoe window background. */
    g_string_append_printf(css,
        ".npp-modern notebook.npp-editor-tabs > header,\n"
        ".npp-modern .npp-tabstrip {\n"
        "  background: %s; border: none; box-shadow: none;\n"
        "}\n"
        /* Inactive tabs sit 3px lower than the active one — macOS
         * NppTabBar kActiveBoost = 3.0 (active tab is slightly taller).
         * Bottoms stay flush (margin-bottom 0); the boost comes off the
         * top edge, exactly like the macOS drawing. */
        ".npp-modern notebook.npp-editor-tabs > header > tabs > tab,\n"
        ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab {\n"
        "  background: %s;\n"
        "  background-image: none;\n"           /* kill Classic's gradient */
        "  border: 1px solid %s;\n"
        "  border-bottom: none;\n"
        "  border-radius: 8px 8px 0 0;\n"
        "  margin: 6px 1px 0 1px;\n"
        "  padding: 1px 10px;\n"
        "}\n"
        ".npp-modern notebook.npp-editor-tabs > header > tabs > tab:hover,\n"
        ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab:hover {\n"
        "  background-image: none;\n"
        "  background-color: alpha(%s, 0.75);\n"
        "}\n"
        /* Active tab: FULL warm tint, no stripe (the orange top line was
         * Classic's inset box-shadow leaking through), and 3px taller. */
        ".npp-modern notebook.npp-editor-tabs > header > tabs > tab:checked,\n"
        ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab.active-tab {\n"
        "  background: %s;\n"
        "  background-image: none;\n"
        "  box-shadow: none;\n"
        "  margin-top: 3px;\n"
        "}\n",
        win_bg, tab_bg, capsule_bd,
        dark ? "#4a4a52" : "#ffffff",
        tab_active);

    /* GH #16 — tighten the inter-ROW spacing for the WRAPPED Tahoe strip
     * only. The 6px top margin that lifts a single-row tab off the chrome
     * becomes a big gap once rows stack (row_spacing 2px + 6px = ~8px). Halve
     * it to ~4px (2px here + the 2px flowbox row_spacing); a 2px active boost
     * is kept. Strip-only + same-selector-later, so it overrides the shared
     * rule above without touching the docked single-row tabs (which keep 6px). */
    g_string_append(css,
        ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab {\n"
        "  margin-top: 2px;\n"
        "}\n"
        ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab.active-tab {\n"
        "  margin-top: 0;\n"
        "}\n");

    /* Side-panel title bars: +1px over Classic's 25px so the hairline
     * under the panel title aligns flawlessly with the Tahoe-inspired
     * tab strip's bottom edge (user-reported 1px seam mismatch). */
    g_string_append(css,
        /* Tahoe-only panel title height. This number is COUPLED to the tab
         * strip: a side panel sits beside the editor, so the title bar's
         * bottom hairline and the tab strip's base line must land on the
         * same row or the join shows a seam (macOS PanelFrame holds the
         * same invariant). 33px is measured, not guessed — it puts both on
         * the same pixel given the 30px Tahoe tabs from GAP-105. Earlier
         * values tracked the strip as it changed: 26 → 31 → 34 → 36 (that
         * last one for the era when the +/\u25be/\u2715 controls still lived
         * inside the tab bar and inflated it, GAP-70/102). If either the
         * tab height or this one moves again, re-measure both. Classic
         * keeps the 25px base. */
        ".npp-modern .nextpad-panel-frame-titlebar { min-height: 33px; }\n");

    /* Full-tab colour tint (Tahoe) instead of Classic's 3px stripe. The
     * selectors out-specify the stripe rules from install_tab_color_css. */
    for (int i = 0; i < 5; i++) {
        g_string_append_printf(css,
            ".npp-modern notebook.npp-editor-tabs > header > tabs > tab.tab-color-%d,\n"
            ".npp-modern notebook.npp-editor-tabs > header > tabs > tab.tab-color-%d:checked,\n"
            /* GH #16 — same full-tint on the wrapped strip's coloured tabs. */
            ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab.tab-color-%d,\n"
            ".npp-modern .npp-tabstrip flowboxchild.npp-strip-tab.tab-color-%d.active-tab {\n"
            "  box-shadow: none;\n"
            "  background: alpha(%s, %.2f);\n"
            "}\n",
            i + 1, i + 1, i + 1, i + 1, kTabTint[i], tint_alpha);
    }

    gtk_css_provider_load_from_data(s_modern_css, css->str, -1);
    g_string_free(css, TRUE);
}

void theme_modern_init(GtkWidget *main_window)
{
    if (g_prefs.appearance_style != 1) return;   /* Classic — do nothing */

    if (main_window)
        gtk_widget_add_css_class(main_window, "npp-modern");

    s_modern_css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(s_modern_css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
    theme_modern_reload();
    /* g_debug: visible only with G_MESSAGES_DEBUG=all — the launch
     * console stays clean in normal use. */
    g_debug("theme: Modern appearance active (Tahoe capsules)");
}

ThemeMode theme_mode_from_prefs(void)
{
    /* g_prefs.appearance is the existing int (APPEAR_AUTO/LIGHT/DARK).
     * The enum values line up by design — keep the explicit switch so a
     * future renumber of either side breaks the build, not the runtime. */
    switch (g_prefs.appearance) {
        case APPEAR_DARK:  return THEME_DARK;
        case APPEAR_LIGHT: return THEME_LIGHT;
        case APPEAR_AUTO:
        default:           return THEME_AUTO;
    }
}

void theme_set_and_apply(ThemeMode mode)
{
    switch (mode) {
        case THEME_DARK:  g_prefs.appearance = APPEAR_DARK;  break;
        case THEME_LIGHT: g_prefs.appearance = APPEAR_LIGHT; break;
        case THEME_AUTO:
        default:          g_prefs.appearance = APPEAR_AUTO;  break;
    }
    prefs_save();
    theme_apply(mode);
}
