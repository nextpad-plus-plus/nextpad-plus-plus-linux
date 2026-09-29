/*
 * panel_frame.c — uniform side-panel chrome wrapper.
 *
 * GTK3 port of src/PanelFrame.mm. Builds a vertical GtkBox:
 *
 *   ┌────────────────────────────────────────────┐
 *   │ Title              [pop_out]   [ × ]       │  25-px title bar
 *   ├────────────────────────────────────────────┤  1-px separator
 *   │                                            │
 *   │              content widget                │  fills the rest
 *   │                                            │
 *   └────────────────────────────────────────────┘
 *
 * Theme: a per-frame GtkCssProvider paints the title bar with a tab-bar
 * style background (hardcoded #f0f0f0 light / #2F2F2F dark — we currently
 * have no central NppThemeManager equivalent, so each panel reads the
 * GtkSettings "gtk-application-prefer-dark-theme" hint).
 *
 * Pop-out: the [pop_out] button calls floating_toggle(name). Pop-out is
 * exclusively floating.c's responsibility; we just dispatch. The button's
 * icon swaps between pop_out / pop_in based on floating_is_floating(name).
 *
 * Show / hide: panel modules historically called gtk_widget_show/hide on
 * their own content widget. To keep those call-sites working without
 * touching every module, the frame mirrors the content's visibility via
 * "show" / "hide" signal handlers — show the content, the wrapper shows;
 * hide the content, the wrapper hides. Net effect: workspace_set_visible
 * etc. continue to work transparently after wrapping.
 */
#include "panel_frame.h"
#include "prefs.h"
#include "gtk_compat.h"
#include "floating.h"

#include <string.h>
#include <gdk/gdkkeysyms.h>
#include "i18n.h"

/* ─────────────────────────────────────────────────────────────────────── */
/* Per-frame state                                                        */
/* ─────────────────────────────────────────────────────────────────────── */

typedef struct {
    char       name[64];
    GtkWidget *title_bar;     /* GtkBox horizontal */
    GtkWidget *title_label;
    GtkWidget *pop_button;
    GtkWidget *pop_image;     /* GtkImage inside pop_button */
    GtkWidget *move_button;   /* GAP-123/184 — target-carrying dock button */
    GtkWidget *move_image;
    GtkWidget *dock2_button;  /* GAP-184 — the second dock button          */
    GtkWidget *dock2_image;
    NppDockSide side;         /* GAP-184 — current dock region            */
    GtkWidget *close_button;
    GtkWidget *separator;
    GtkWidget *content;
    void     (*on_close)(GtkWidget *frame, gpointer user);
    gpointer   on_close_user;
    int             zoom;       /* per-panel zoom level, steps from 0     */
    GtkCssProvider *zoom_css;   /* font-size scaler, scoped to content    */
} PanelFrameState;

/* GAP-123 — main.c installs the actual host-move logic; the frame only
 * owns the button + icon. */
static void (*s_move_hook)(GtkWidget *frame, NppDockSide target);

#define PF_STATE_KEY "nextpad-panel-frame-state"

static void pf_state_free(gpointer p) {
    PanelFrameState *st = p;
    if (st->zoom_css) g_object_unref(st->zoom_css);
    g_free(st);
}

static PanelFrameState *pf_state(GtkWidget *frame) {
    return (PanelFrameState *)g_object_get_data(G_OBJECT(frame), PF_STATE_KEY);
}

/* ─────────────────────────────────────────────────────────────────────── */
/* Theme                                                                  */
/* ─────────────────────────────────────────────────────────────────────── */

/* Hardcoded tab-bar colours from PanelFrame.mm comment block. We avoid a
 * single global provider and instead scope CSS per-frame so future panels
 * can override per-instance without leaking into the global style cascade. */
static const char *kFrameCssLight =
    ".nextpad-panel-frame-titlebar { "
    "  background-color: #f0f0f0; "   /* matches the main toolbar background */
    "  border: none; "
    "  min-height: 25px; "
    "}\n"
    ".nextpad-panel-frame-title { "
    "  font-size: 11pt; "
    "  margin-left: 6px; "
    "  color: @theme_fg_color; "
    "}\n"
    ".nextpad-panel-frame-button { "
    "  padding: 0px; "
    "  margin: 0px; "
    "  min-width: 13px; "
    "  min-height: 13px; "
    "  border: none; "
    "  border-radius: 0px; "
    "  background: transparent; "
    "}\n"
    ".nextpad-panel-frame-button:hover { "
    "  background-color: #E5F3FF; "
    "}\n"
    ".nextpad-panel-frame-button:active { "
    "  background-color: #CCE8FF; "
    "}\n"
    /* Close X button: a permanent 1px square grey border (macOS
     * _PFCloseButton uses colorWithWhite:0.75), turning toolbar-blue on
     * hover/press. Declared after -button so its border wins. */
    ".nextpad-panel-frame-close { "
    "  border: 1px solid #bfbfbf; "
    "}\n"
    ".nextpad-panel-frame-close:hover, .nextpad-panel-frame-close:active { "
    "  border-color: #d0eaff; "
    "}\n"
    /* Hairline dividing the panel title bar from the toolbar/content. */
    ".nextpad-panel-frame-separator { "
    "  background-color: #cccccc; "
    "  min-height: 1px; "
    "}\n";

static const char *kFrameCssDark =
    ".nextpad-panel-frame-titlebar { "
    "  background-color: #2F2F2F; "
    "  border: none; "
    "  min-height: 25px; "
    "}\n"
    ".nextpad-panel-frame-title { "
    "  font-size: 11pt; "
    "  margin-left: 6px; "
    "  color: @theme_fg_color; "
    "}\n"
    ".nextpad-panel-frame-button { "
    "  padding: 0px; "
    "  margin: 0px; "
    "  min-width: 13px; "
    "  min-height: 13px; "
    "  border: none; "
    "  border-radius: 0px; "
    "  background: transparent; "
    "}\n"
    ".nextpad-panel-frame-button:hover { "
    "  background-color: rgba(255,255,255,0.10); "
    "}\n"
    ".nextpad-panel-frame-button:active { "
    "  background-color: rgba(255,255,255,0.18); "
    "}\n"
    /* Close X button: permanent 1px square border (dark-mode grey). */
    ".nextpad-panel-frame-close { "
    "  border: 1px solid #555555; "
    "}\n"
    ".nextpad-panel-frame-close:hover, .nextpad-panel-frame-close:active { "
    "  border-color: #6f8fb0; "
    "}\n"
    /* Hairline dividing the panel title bar from the toolbar/content. */
    ".nextpad-panel-frame-separator { "
    "  background-color: #444444; "
    "  min-height: 1px; "
    "}\n";

static gboolean pf_is_dark(void) {
    gboolean dark = FALSE;
    GtkSettings *s = gtk_settings_get_default();
    if (s) g_object_get(s, "gtk-application-prefer-dark-theme", &dark, NULL);
    return dark;
}

/* ONE shared provider for the whole frame chrome (GAP-143 follow-up):
 * reloading its data live-restyles every attached widget, which is what
 * lets a runtime dark/light switch retheme the title bars — the old
 * per-widget throwaway providers froze the palette chosen at
 * construction time. APPLICATION priority: overrides theme defaults,
 * stays below USER. */
static GtkCssProvider *s_pf_provider = NULL;

static GtkCssProvider *pf_provider(void) {
    if (!s_pf_provider) {
        s_pf_provider = gtk_css_provider_new();
        gtk_css_provider_load_from_data(s_pf_provider,
            pf_is_dark() ? kFrameCssDark : kFrameCssLight, -1);
    }
    return s_pf_provider;
}

static void pf_apply_css(GtkWidget *target) {
    gtk_style_context_add_provider(gtk_widget_get_style_context(target),
                                   GTK_STYLE_PROVIDER(pf_provider()),
                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

/* Live frames — for icon refresh on retheme. */
static GPtrArray *s_pf_frames = NULL;

static void pf_frame_gone(gpointer data, GObject *dead) {
    (void)data;
    if (s_pf_frames) g_ptr_array_remove(s_pf_frames, dead);
}

/* ─────────────────────────────────────────────────────────────────────── */
/* Pop-out / close button helpers                                         */
/* ─────────────────────────────────────────────────────────────────────── */

/* Try to load the project-shipped pop_out / pop_in PNGs. Falls back to
 * stock icons if the asset is missing (e.g. when running from a stripped
 * install). The pop button is 16×16 with a 12px icon — matching the
 * macOS PanelFrame _PFPopButton (16×16 button, ~13px icon). */
#ifndef RESOURCES_DIR
#  define RESOURCES_DIR "resources"
#endif

/* GAP-123 chrome sizes — the title-bar tool buttons (move-dock, detach)
 * match the close ✕ button exactly per design: 17×17 button, 14px icon. */
/* 15 px (user request 2026-08-13): the earlier 16px was to keep the old
 * SF-symbol art crisp — its 100-unit viewBox strokes landed on
 * fractional pixels below 16 — but the detach / dock-back SVGs were
 * redrawn to rasterize cleanly at the smaller size. */
#define PF_POP_ICON_PX 15
/* The move-side pictogram is denser art (frame + arrow) — rendered a
 * step larger so its hairlines survive; the button grows with it. */
/* 14, not PF_POP_ICON_PX: the sidebar-* family is full-bleed while the
 * arrow.*.square art keeps ~5% padding inside a 100-unit canvas — at 15 px
 * the arrow GLYPH is ~13.5 px, so full-bleed icons must render at 14 px
 * for all four title-bar glyphs to appear the same size (measured from
 * the rasterized alpha bounds, 2026-09-08; dropped to 13 the same day —
 * the user matched it against the pop-out glyph on a real desktop and
 * 13 reads as the equal size). */
#define PF_MOVE_ICON_PX 13
#define PF_POP_BTN_PX  17
/* Margins around the title-bar tool buttons: horizontal spacing is the
 * user-tuned 5px; vertical stays 4px so the 17px buttons keep the
 * title bar at its seam-tuned 25px. */
#define PF_POP_BTN_MARGIN_H 5
#define PF_POP_BTN_MARGIN_V 4

/* GAP-123 — SF Symbol PNG loader. The macOS 2ccf0d9 chrome uses SF
 * Symbols; the author exported them as PNGs under
 * resources/icons/<light|dark>/sfsymbols/<symbol name>.png (note: this
 * icon set uses "light", not the "standard" dir the other assets use).
 * Pre-scaled to the target size (sharp 1:1 blit, aspect preserved — the
 * inset.* rectangles are wider than tall). */
static GtkWidget *pf_sfsymbol_image(const char *symbol, int px,
                                    const char *fallback_icon) {
    char path[1024];

    /* 2026-08-11 — chrome icons are neutral SVGs named *-symbolic.svg
     * (resources/icons/standard/panels/toolbar/). Handing them to
     * GtkImage as a GIcon routes them through the SAME icon machinery
     * as the window-close-symbolic X: rasterized at DEVICE pixels for
     * the widget's scale factor (a plain pixbuf is rendered at logical
     * px and upscaled on HiDPI — the earlier blur), and the -symbolic
     * suffix recolors the glyph to the widget's foreground, so one
     * asset serves light and dark. */
    g_snprintf(path, sizeof(path),
               "%s/icons/standard/panels/toolbar/%s-symbolic.svg",
               RESOURCES_DIR, symbol);
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        GFile *f = g_file_new_for_path(path);
        GIcon *gi = g_file_icon_new(f);
        GtkWidget *img = gtk_image_new_from_gicon(gi);
        gtk_image_set_pixel_size(GTK_IMAGE(img), px);
        g_object_unref(gi);
        g_object_unref(f);
        return img;
    }

    /* Legacy per-theme PNG exports (pre-2026-08-11 installs). */
    g_snprintf(path, sizeof(path), "%s/icons/%s/sfsymbols/%s.png",
               RESOURCES_DIR, pf_is_dark() ? "dark" : "light", symbol);
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_size(path, px, px, NULL);
        if (pb) {
            GtkWidget *img = gtk_image_new_from_pixbuf(pb);
            g_object_unref(pb);
            return img;
        }
    }
    GtkWidget *img = gtk_image_new_from_icon_name(fallback_icon);
    gtk_image_set_pixel_size(GTK_IMAGE(img), px);
    return img;
}

/* Public wrapper — floating.c uses it for the float-header dock-back
 * button so the whole chrome shares one icon set. */
GtkWidget *panel_frame_sfsymbol_image(const char *symbol, int px,
                                      const char *fallback_icon) {
    return pf_sfsymbol_image(symbol, px, fallback_icon);
}

/* GAP-123 chrome restyle (macOS 2ccf0d9): Detach = arrow.up.right.square,
 * docked-back state = arrow.down.forward.square. The old pop_out/pop_in
 * PNG pair is retired. */
static GtkWidget *pf_make_pop_image(gboolean popped) {
    return popped
        ? pf_sfsymbol_image("arrow.down.forward.square", PF_POP_ICON_PX,
                            "go-down")
        : pf_sfsymbol_image("arrow.up.right.square", PF_POP_ICON_PX,
                            "go-up");
}

/* GAP-101 — shared with floating.c for the float-window header chrome:
 * load an icon PNG from resources/icons/<theme>/<subpath>.png at `px`,
 * pre-scaled (same sharp-blit technique as pf_make_pop_image).
 * `force_standard` pins the standard-theme asset even in dark mode —
 * macOS does this for the blue "pinned" tack (FloatingPanelWindow.mm). */
GtkWidget *panel_frame_icon_image(const char *subpath, int px,
                                  gboolean force_standard,
                                  const char *fallback_icon) {
    const char *theme_subdir =
        (!force_standard && pf_is_dark()) ? "dark" : "standard";
    char path[1024];
    g_snprintf(path, sizeof(path), "%s/icons/%s/%s.png",
               RESOURCES_DIR, theme_subdir, subpath);
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_size(path, px, px, NULL);
        if (pb) {
            GtkWidget *img = gtk_image_new_from_pixbuf(pb);
            g_object_unref(pb);
            return img;
        }
    }
    GtkWidget *img = gtk_image_new_from_icon_name(fallback_icon);
    gtk_image_set_pixel_size(GTK_IMAGE(img), px);
    return img;
}

static void pf_refresh_pop_icon(PanelFrameState *st) {
    gboolean popped = floating_is_floating(st->name);
    GtkWidget *new_img = pf_make_pop_image(popped);
    /* Replace the current image inside the button. */
    if (st->pop_image)
        gtk_container_remove(GTK_CONTAINER(st->pop_button), st->pop_image);
    st->pop_image = new_img;
    gtk_container_add(GTK_CONTAINER(st->pop_button), st->pop_image);
    gtk_widget_show(st->pop_image);
    gtk_widget_set_tooltip_text(st->pop_button,
                                popped ? "Dock back" : "Detach");
}

/* ─────────────────────────────────────────────────────────────────────── */
/* Signal handlers                                                        */
/* ─────────────────────────────────────────────────────────────────────── */

static void on_close_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    GtkWidget *frame = GTK_WIDGET(ud);
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    g_message("panel_frame: close clicked for '%s'", st->name);
    /* GAP-98 — ✕ on a floating panel: dock it back first so the float
     * window closes with it (hiding the content alone left an empty
     * float shell on screen). macOS closes the floating window too;
     * the panel reopens docked, matching hidePanel. */
    if (floating_is_floating(st->name)) {
        floating_toggle(st->name);
        pf_refresh_pop_icon(st);
    }
    if (st->on_close)
        st->on_close(frame, st->on_close_user);
    else if (st->content)
        /* Hide the CONTENT, not the frame: this drives the content→frame
         * visibility mirror (so the frame and the side-host counter both
         * update) and keeps each module's xxx_is_visible() — which probes
         * the content widget — consistent with what the user sees. */
        gtk_widget_hide(st->content);
    else
        gtk_widget_hide(frame);
}

/* GAP-101 — macOS PanelFrame simulateCloseClick: the float window's ✕
 * routes through the exact same close chain as the title-bar ✕. */
void panel_frame_simulate_close(GtkWidget *frame) {
    g_return_if_fail(GTK_IS_WIDGET(frame));
    on_close_clicked(NULL, frame);
}

/* GAP-101 — re-derive the pop button icon from the live floating state;
 * floating.c calls this after a dock-back that didn't go through the
 * frame's own pop button (header pop-in, float-window ✕). */
void panel_frame_refresh_pop_icon(GtkWidget *frame) {
    PanelFrameState *st = pf_state(frame);
    if (st) pf_refresh_pop_icon(st);
}

static void on_pop_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    GtkWidget *frame = GTK_WIDGET(ud);
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    floating_toggle(st->name);
    pf_refresh_pop_icon(st);
}

/* ── GAP-123 — move-dock button (macOS 2ccf0d9) ──────────────────────── */

/* GAP-184 (macOS 8b22e9d) — the dock buttons carry explicit TARGETS.
 * Side-docked frames: [dock-to-bottom][move-across]; bottom-docked
 * frames: [dock-left][dock-right]. Icons depict the DESTINATION
 * (Adwaita-grid sidebar pictograms, user asset swaps 2026-08-11 and
 * 2026-09-08). Targets ride on the buttons as
 * object data so one click handler serves both. Bottom pictogram =
 * sidebar-show-bottom-symbolic.svg (user asset 2026-09-08, replacing
 * the drawn placeholder; the -symbolic suffix must stay LAST in the
 * filename or GTK skips the dark-theme recolor). */
static void pf_refresh_move_icon(PanelFrameState *st) {
    if (!st->move_button) return;
    const char *sym_a, *fb_a, *tip_a; NppDockSide tgt_a;
    const char *sym_b, *fb_b, *tip_b; NppDockSide tgt_b;
    if (st->side == NPP_DOCK_BOTTOM) {
        sym_a = "sidebar-show";     fb_a = "go-previous";
        tip_a = "Dock on the left side";  tgt_a = NPP_DOCK_LEFT;
        sym_b = "sidebar-show-rtl"; fb_b = "go-next";
        tip_b = "Dock on the right side"; tgt_b = NPP_DOCK_RIGHT;
    } else {
        sym_a = "sidebar-show-btm"; fb_a = "go-down";
        tip_a = "Dock at the bottom";     tgt_a = NPP_DOCK_BOTTOM;
        if (st->side == NPP_DOCK_LEFT) {
            sym_b = "sidebar-show-rtl"; fb_b = "go-next";
            tip_b = "Move to the right side"; tgt_b = NPP_DOCK_RIGHT;
        } else {
            sym_b = "sidebar-show";     fb_b = "go-previous";
            tip_b = "Move to the left side";  tgt_b = NPP_DOCK_LEFT;
        }
    }
    if (st->dock2_button) {
        GtkWidget *img = pf_sfsymbol_image(sym_a, PF_MOVE_ICON_PX, fb_a);
        if (st->dock2_image)
            gtk_container_remove(GTK_CONTAINER(st->dock2_button),
                                 st->dock2_image);
        st->dock2_image = img;
        gtk_container_add(GTK_CONTAINER(st->dock2_button), st->dock2_image);
        gtk_widget_show(st->dock2_image);
        gtk_widget_set_tooltip_text(st->dock2_button, tip_a);
        g_object_set_data(G_OBJECT(st->dock2_button), "npp-dock-target",
                          GINT_TO_POINTER((int)tgt_a + 1));
    }
    GtkWidget *img = pf_sfsymbol_image(sym_b, PF_MOVE_ICON_PX, fb_b);
    if (st->move_image)
        gtk_container_remove(GTK_CONTAINER(st->move_button), st->move_image);
    st->move_image = img;
    gtk_container_add(GTK_CONTAINER(st->move_button), st->move_image);
    gtk_widget_show(st->move_image);
    gtk_widget_set_tooltip_text(st->move_button, tip_b);
    g_object_set_data(G_OBJECT(st->move_button), "npp-dock-target",
                      GINT_TO_POINTER((int)tgt_b + 1));
}

static void on_move_clicked(GtkButton *btn, gpointer ud) {
    int t = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn),
                                              "npp-dock-target"));
    if (s_move_hook && t)
        s_move_hook(GTK_WIDGET(ud), (NppDockSide)(t - 1));
}

void panel_frame_set_move_hook(void (*hook)(GtkWidget *frame,
                                            NppDockSide target)) {
    s_move_hook = hook;
}

/* Only frames docked in the side hosts get the button (Search Results
 * lives in the bottom pane — not movable). */
void panel_frame_set_movable(GtkWidget *frame, gboolean movable) {
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    if (st->move_button)  gtk_widget_set_visible(st->move_button, movable);
    if (st->dock2_button) gtk_widget_set_visible(st->dock2_button, movable);
}

void panel_frame_set_dock_side(GtkWidget *frame, NppDockSide side) {
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    st->side = side;
    pf_refresh_move_icon(st);
}

NppDockSide panel_frame_dock_side(GtkWidget *frame) {
    PanelFrameState *st = pf_state(frame);
    return st ? st->side : NPP_DOCK_RIGHT;
}

gboolean panel_frame_dock_side_left(GtkWidget *frame) {
    return panel_frame_dock_side(frame) == NPP_DOCK_LEFT;
}

const char *panel_frame_get_name(GtkWidget *frame) {
    PanelFrameState *st = pf_state(frame);
    return st ? st->name : NULL;
}

/* Mirror the content widget's visibility onto the wrapper so existing
 * panel modules that call gtk_widget_show/hide on their own content
 * widget continue to work after we've wrapped them. */
static void on_content_show(GtkWidget *content, gpointer ud) {
    (void)content;
    gtk_widget_show(GTK_WIDGET(ud));
}

static void on_content_hide(GtkWidget *content, gpointer ud) {
    (void)content;
    gtk_widget_hide(GTK_WIDGET(ud));
}

/* ─────────────────────────────────────────────────────────────────────── */
/* Panel content zoom — Ctrl +/- / Ctrl 0                                 */
/*                                                                         */
/* Every panel routes through panel_frame_new(), so wiring the zoom here    */
/* gives ALL panels the shortcut for free. Each panel keeps its OWN zoom    */
/* level (macOS behaviour): the CSS provider is scoped to that panel's      */
/* content style context, so font-size scales just that panel — its         */
/* labels and tree/list cell text. Ctrl +/-/0 act on the focused panel.    */
/* ─────────────────────────────────────────────────────────────────────── */

/* GAP-162 — per-panel zoom persistence (macOS PanelZoom_<Name> keys).
 * Stored as "name=level" tokens in g_prefs.panel_zoom. */
static int pf_zoom_load(const char *name)
{
    char *copy = g_strdup(g_prefs.panel_zoom);
    int z = 0;
    for (char *tok = strtok(copy, " "); tok; tok = strtok(NULL, " ")) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        if (strcmp(tok, name) == 0) { z = atoi(eq + 1); break; }
    }
    g_free(copy);
    return z;
}

static void pf_zoom_store(const char *name, int zoom)
{
    GString *out = g_string_new(NULL);
    char *copy = g_strdup(g_prefs.panel_zoom);
    for (char *tok = strtok(copy, " "); tok; tok = strtok(NULL, " ")) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        if (strcmp(tok, name) == 0) continue;    /* replaced below */
        if (out->len + strlen(tok) + 16 >= sizeof(g_prefs.panel_zoom))
            continue;                            /* keep within the slot */
        g_string_append_printf(out, "%s%s=%s", out->len ? " " : "",
                               tok, eq + 1);
    }
    g_free(copy);
    if (zoom != 0)
        g_string_append_printf(out, "%s%s=%d", out->len ? " " : "",
                               name, zoom);
    g_strlcpy(g_prefs.panel_zoom, out->str, sizeof(g_prefs.panel_zoom));
    g_string_free(out, TRUE);
    prefs_save();
}

static void pf_apply_zoom(PanelFrameState *st)
{
    if (st->zoom < -4) st->zoom = -4;   /* clamp: 60% … 200% */
    if (st->zoom > 10) st->zoom = 10;
    char css[128];
    g_snprintf(css, sizeof(css),
               ".npp-panel-content { font-size: %d%%; }\n",
               100 + st->zoom * 10);
    gtk_css_provider_load_from_data(st->zoom_css, css, -1);
}

/* Ctrl + / Ctrl - / Ctrl 0 — added per frame; acts on that frame only. */
static gboolean pf_on_key(GtkEventControllerKey *ctl, guint keyval,
                          guint keycode, GdkModifierType state, gpointer u)
{
    (void)keycode; (void)u;
    if (!(state & GDK_CONTROL_MASK)) return FALSE;
    GtkWidget *frame = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(ctl));
    PanelFrameState *st = pf_state(frame);
    if (!st || !st->zoom_css) return FALSE;
    switch (keyval) {
    case GDK_KEY_plus:  case GDK_KEY_equal:  case GDK_KEY_KP_Add:
        st->zoom++;   pf_apply_zoom(st); pf_zoom_store(st->name, st->zoom); return TRUE;
    case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
        st->zoom--;   pf_apply_zoom(st); pf_zoom_store(st->name, st->zoom); return TRUE;
    case GDK_KEY_0:     case GDK_KEY_KP_0:
        st->zoom = 0; pf_apply_zoom(st); pf_zoom_store(st->name, st->zoom); return TRUE;
    }
    return FALSE;
}

/* GAP-115 — macOS _focusedZoomablePanel routing: walk up from the focused
 * widget; if it lives inside a panel frame, zoom THAT panel and report
 * handled. Called by the app.zoom-* actions (main.c) so the global
 * Ctrl+±/0 accelerators act on the focused panel exactly like the macOS
 * zoomIn:/zoomOut:/resetZoom: selectors do. pf_on_key above stays as a
 * fallback; when the accelerator consumes the keystroke it never runs,
 * so the two paths cannot double-fire. */
gboolean panel_frame_zoom_from_focus(GtkWidget *focus, int step)
{
    for (GtkWidget *w = focus; w; w = gtk_widget_get_parent(w)) {
        PanelFrameState *st = pf_state(w);
        if (!st) continue;
        if (!st->zoom_css) return FALSE;
        if (step == 0) st->zoom = 0;
        else           st->zoom += step;
        pf_apply_zoom(st);
        pf_zoom_store(st->name, st->zoom);
        return TRUE;
    }
    return FALSE;
}

/* ─────────────────────────────────────────────────────────────────────── */
/* Construction                                                           */
/* ─────────────────────────────────────────────────────────────────────── */

/* Neutral selection-highlight CSS — installed once at display level so
 * every panel that goes through panel_frame_new() gets it. Targets the
 * row-selection CSS nodes of the four list-style widgets actually used
 * by side panels: GtkListView (modern; the doc-list panel + future
 * panels), GtkColumnView's inner listview, GtkTreeView (deprecated but
 * still used by funclist / workspace / project / charpanel / gitpanel),
 * and GtkListBox (cliphistory). Search Results is the deliberate
 * exception — its content widget is a Scintilla view, not a list, and
 * Scintilla draws its own selection via SCI_STYLESETBACK, so no CSS
 * rule here applies to it. */
static void install_panel_selection_css_once(void)
{
    static gboolean done = FALSE;
    if (done) return;
    done = TRUE;
    const char *css =
        /* Neutral tint of the CURRENT text colour, so the one value
         * adapts to the mode (was hardcoded #dcdcdc — light grey under
         * dark mode's white text made selected rows unreadable, user
         * report 2026-09-29): light mode ~#d9d9d9, dark mode ~#4c4c4c.
         * The tint is SEMI-TRANSPARENT, so it must paint exactly once —
         * the row carries it and the cell layer goes transparent
         * (row+cell both tinted measured as a double-stacked ~#676767). */
        /* GtkListView / GtkColumnView */
        ".npp-panel-content listview > row:selected,"
        /* GtkTreeView (gtk_tree_view_new_with_model). The selection
         * paints on the .view child node when a row is :selected. */
        ".npp-panel-content treeview.view:selected,"
        ".npp-panel-content treeview > cell:selected,"
        /* GtkListBox */
        ".npp-panel-content list > row:selected {"
        "  background-color: alpha(currentColor, 0.15);"
        "  color: inherit;"
        "}"
        ".npp-panel-content listview > row:selected cell {"
        "  background-color: transparent;"
        "  color: inherit;"
        "}";
    GtkCssProvider *p = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(p, css);
#else
    gtk_css_provider_load_from_data(p, css, -1);   /* pre-4.12 API */
#endif
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                               GTK_STYLE_PROVIDER(p),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);
}

GtkWidget *panel_frame_new(const char *name,
                           const char *title,
                           GtkWidget   *content,
                           void (*on_close)(GtkWidget *frame, gpointer user),
                           gpointer     user)
{
    g_return_val_if_fail(content != NULL, NULL);
    install_panel_selection_css_once();

    GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    PanelFrameState *st = g_new0(PanelFrameState, 1);
    g_strlcpy(st->name, name ? name : "", sizeof(st->name));
    st->content        = content;
    st->on_close       = on_close;
    st->on_close_user  = user;
    g_object_set_data_full(G_OBJECT(frame), PF_STATE_KEY, st, pf_state_free);

    if (!s_pf_frames) s_pf_frames = g_ptr_array_new();
    g_ptr_array_add(s_pf_frames, frame);
    g_object_weak_ref(G_OBJECT(frame), pf_frame_gone, NULL);

    /* ── Title bar ── */
    st->title_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_size_request(st->title_bar, -1, 25);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->title_bar),
        "nextpad-panel-frame-titlebar");
    pf_apply_css(st->title_bar);

    /* Left-aligned title label. */
    st->title_label = gtk_label_new(title ? title : "");
    gtk_label_set_xalign(GTK_LABEL(st->title_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->title_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(st->title_label, TRUE);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->title_label),
        "nextpad-panel-frame-title");
    pf_apply_css(st->title_label);

    /* GAP-123 — move-dock button, left of Detach (macOS 2ccf0d9). Same
     * box/icon size as the close ✕ (17×17 / 14px, per design). Hidden
     * until main.c marks the frame movable (side-host panels only). */
    st->move_button = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(st->move_button), FALSE);
    gtk_widget_set_focus_on_click(st->move_button, FALSE);
    gtk_widget_set_size_request(st->move_button, PF_POP_BTN_PX, PF_POP_BTN_PX);
    gtk_widget_set_valign(st->move_button, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(st->move_button,    PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_bottom(st->move_button, PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_start(st->move_button,  PF_POP_BTN_MARGIN_H);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->move_button),
        "nextpad-panel-frame-button");
    pf_apply_css(st->move_button);
    g_signal_connect(st->move_button, "clicked",
                     G_CALLBACK(on_move_clicked), frame);
    gtk_widget_set_visible(st->move_button, FALSE);

    /* GAP-184 — second dock button (dock-to-bottom for side-docked
     * frames; dock-left when bottom-docked). Same 17×17 chrome. */
    st->dock2_button = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(st->dock2_button), FALSE);
    gtk_widget_set_focus_on_click(st->dock2_button, FALSE);
    gtk_widget_set_size_request(st->dock2_button, PF_POP_BTN_PX, PF_POP_BTN_PX);
    gtk_widget_set_valign(st->dock2_button, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(st->dock2_button,    PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_bottom(st->dock2_button, PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_start(st->dock2_button,  PF_POP_BTN_MARGIN_H);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->dock2_button),
        "nextpad-panel-frame-button");
    pf_apply_css(st->dock2_button);
    g_signal_connect(st->dock2_button, "clicked",
                     G_CALLBACK(on_move_clicked), frame);
    gtk_widget_set_visible(st->dock2_button, FALSE);
    st->side = NPP_DOCK_RIGHT;
    pf_refresh_move_icon(st);

    /* Pop-out (detach) button — same 17×17 box as the close ✕. */
    st->pop_button = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(st->pop_button), FALSE);
    gtk_widget_set_focus_on_click(st->pop_button, FALSE);
    gtk_widget_set_size_request(st->pop_button, PF_POP_BTN_PX, PF_POP_BTN_PX);
    gtk_widget_set_valign(st->pop_button, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(st->pop_button,    PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_bottom(st->pop_button, PF_POP_BTN_MARGIN_V);
    gtk_widget_set_margin_start(st->pop_button,  PF_POP_BTN_MARGIN_H);
    gtk_widget_set_margin_end(st->pop_button,    PF_POP_BTN_MARGIN_H);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->pop_button),
        "nextpad-panel-frame-button");
    pf_apply_css(st->pop_button);
    st->pop_image = pf_make_pop_image(FALSE);
    gtk_container_add(GTK_CONTAINER(st->pop_button), st->pop_image);
    gtk_widget_set_tooltip_text(st->pop_button, i18n_translate("Detach"));
    g_signal_connect(st->pop_button, "clicked",
                     G_CALLBACK(on_pop_clicked), frame);

    /* Close X button — 30% larger than macOS's 13×13
     * (PanelFrame.mm:302-304) so it's easier to hit on Linux. */
    st->close_button = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(st->close_button), FALSE);
    gtk_widget_set_focus_on_click(st->close_button, FALSE);
    gtk_widget_set_size_request(st->close_button, 14, 14);
    gtk_widget_set_valign(st->close_button, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_end(st->close_button, 5);
    gtk_widget_set_margin_start(st->close_button, 2);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->close_button),
        "nextpad-panel-frame-button");
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->close_button),
        "nextpad-panel-frame-close");
    pf_apply_css(st->close_button);
    {
        GtkWidget *x_img = gtk_image_new_from_icon_name(
            "window-close-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(x_img), 11);
        gtk_container_add(GTK_CONTAINER(st->close_button), x_img);
    }
    gtk_widget_set_tooltip_text(st->close_button, i18n_translate("Close panel"));
    g_signal_connect(st->close_button, "clicked",
                     G_CALLBACK(on_close_clicked), frame);

    npp_box_pack(GTK_BOX(st->title_bar), st->title_label, TRUE, 0);
    npp_box_pack(GTK_BOX(st->title_bar), st->dock2_button, FALSE, 0);
    npp_box_pack(GTK_BOX(st->title_bar), st->move_button, FALSE, 0);
    npp_box_pack(GTK_BOX(st->title_bar), st->pop_button, FALSE, 0);
    npp_box_pack(GTK_BOX(st->title_bar), st->close_button, FALSE, 0);

    /* ── Separator ── */
    st->separator = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(st->separator),
        "nextpad-panel-frame-separator");
    pf_apply_css(st->separator);

    /* ── Stack: title bar + separator + content. ── */
    npp_box_pack(GTK_BOX(frame), st->title_bar, FALSE, 0);
    npp_box_pack(GTK_BOX(frame), st->separator, FALSE, 0);
    npp_box_pack(GTK_BOX(frame), content, TRUE, 0);

    /* Mirror content visibility onto the wrapper — see header comment.
     * Panels begin hidden in main.c; the show/hide handlers will keep
     * the wrapper in lock-step with the content widget. */
    g_signal_connect(content, "show", G_CALLBACK(on_content_show), frame);
    g_signal_connect(content, "hide", G_CALLBACK(on_content_hide), frame);

    /* Per-panel content zoom (Ctrl +/-/0): a CSS provider scoped to THIS
     * panel's content, so each panel keeps an independent zoom level. */
    st->zoom     = pf_zoom_load(st->name);   /* GAP-162 — persisted */
    st->zoom_css = gtk_css_provider_new();
    gtk_widget_add_css_class(content, "npp-panel-content");
    gtk_style_context_add_provider(gtk_widget_get_style_context(content),
                                   GTK_STYLE_PROVIDER(st->zoom_css),
                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    if (st->zoom) pf_apply_zoom(st);
    {
        GtkEventController *kc = gtk_event_controller_key_new();
        g_signal_connect(kc, "key-pressed", G_CALLBACK(pf_on_key), NULL);
        gtk_widget_add_controller(frame, kc);
    }

    /* Sync the frame to the content's CURRENT visibility. Several panel
     * modules hide their content inside their own _init() (e.g. docmap,
     * searchresults). Because GTK4 widgets default to visible, without this
     * the wrapper frame would stay visible while its content is hidden —
     * then revealing any one panel (which shows the shared side-host) would
     * expose every such stale frame at once. */
    gtk_widget_set_visible(frame, gtk_widget_get_visible(content));

    return frame;
}

void panel_frame_set_title(GtkWidget *frame, const char *title) {
    g_return_if_fail(GTK_IS_WIDGET(frame));
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    gtk_label_set_text(GTK_LABEL(st->title_label), title ? title : "");
}

const char *panel_frame_get_title(GtkWidget *frame) {
    if (!frame || !GTK_IS_WIDGET(frame)) return NULL;
    PanelFrameState *st = pf_state(frame);
    if (!st) return NULL;
    const char *t = gtk_label_get_text(GTK_LABEL(st->title_label));
    return (t && *t) ? t : NULL;
}

void panel_frame_set_chrome_visible(GtkWidget *frame, gboolean visible) {
    g_return_if_fail(GTK_IS_WIDGET(frame));
    PanelFrameState *st = pf_state(frame);
    if (!st) return;
    gtk_widget_set_visible(st->title_bar, visible);
    gtk_widget_set_visible(st->separator, visible);
}

void panel_frame_set_detachable(GtkWidget *frame, gboolean detachable) {
    g_return_if_fail(GTK_IS_WIDGET(frame));
    PanelFrameState *st = pf_state(frame);
    if (!st || !st->pop_button) return;
    gtk_widget_set_visible(st->pop_button, detachable);
}

/* GAP-143 follow-up — re-skin every panel-frame title bar after a
 * light/dark switch: reload the shared CSS provider (restyles all
 * attached chrome widgets in place) and refresh the SF-symbol icons,
 * which are baked per-palette PNGs. Called from theme_apply(). */
void panel_frame_retheme(void)
{
    if (s_pf_provider)
        gtk_css_provider_load_from_data(s_pf_provider,
            pf_is_dark() ? kFrameCssDark : kFrameCssLight, -1);
    if (!s_pf_frames) return;
    for (guint i = 0; i < s_pf_frames->len; i++) {
        GtkWidget *frame = g_ptr_array_index(s_pf_frames, i);
        PanelFrameState *st = pf_state(frame);
        if (!st) continue;
        pf_refresh_move_icon(st);
        pf_refresh_pop_icon(st);
    }
}
