/*
 * floating.c — G21 floating side panel registry + reparenting.
 *
 * Each entry remembers the original parent (typically a GtkPaned) and
 * the slot (pack1 / pack2 / which position in a Box). Pop-out detaches
 * the widget from its parent, packs it into a fresh GtkWindow. Close
 * of that window reparents back.
 */
#include "floating.h"
#include "panelstate.h"   /* GAP-184 — pop-out re-homes the dock side */
#include "gtk_compat.h"
#include "panel_frame.h"
#include <string.h>
#include "i18n.h"

typedef enum {
    SLOT_NONE,
    SLOT_PANED_1,
    SLOT_PANED_2,
    SLOT_BOX_START,
    SLOT_BOX_END,
    SLOT_CONTAINER
} SlotKind;

typedef struct {
    char        name[64];
    GtkWidget  *widget;
    GtkWidget  *parent;        /* original parent — GtkPaned, GtkBox, or container */
    SlotKind    slot;
    gboolean    resize;        /* GtkPaned pack resize hint */
    gboolean    shrink;        /* GtkPaned pack shrink hint */
    GtkWidget  *float_window;  /* current floating window, or NULL */
    int         float_w, float_h; /* persisted geometry */
    gboolean    pinned;        /* GAP-72 — floats above the main window */
} FloatingEntry;

#define MAX_FLOATS 48   /* built-ins + plugin panels (GAP-81) */
static FloatingEntry s_entries[MAX_FLOATS];
static int           s_n = 0;
/* GAP-83 — panelstate.c re-saves open+popped state on every pop-out /
 * dock-back (these transitions emit no show/hide; macOS b98a360). */
static void (*s_layout_hook)(void);
/* GAP-98 — main.c re-derives the dock's visibility (and restores its
 * width) after every pop-out / dock-back; same no-show/hide reason. */
static void (*s_dock_hook)(GtkWidget *frame_or_null);

static FloatingEntry *find_entry(const char *name) {
    for (int i = 0; i < s_n; i++)
        if (strcmp(s_entries[i].name, name) == 0)
            return &s_entries[i];
    return NULL;
}

/* Inspect the parent of `widget` and classify which slot it occupies. */
static void capture_slot(FloatingEntry *e) {
    GtkWidget *parent = gtk_widget_get_parent(e->widget);
    e->parent = parent;
    e->slot = SLOT_NONE;
    if (!parent) return;
    if (GTK_IS_PANED(parent)) {
        GtkWidget *c1 = gtk_paned_get_start_child(GTK_PANED(parent));
        if (c1 == e->widget) {
            e->slot = SLOT_PANED_1;
            e->resize = gtk_paned_get_resize_start_child(GTK_PANED(parent));
            e->shrink = gtk_paned_get_shrink_start_child(GTK_PANED(parent));
        } else {
            e->slot = SLOT_PANED_2;
            e->resize = gtk_paned_get_resize_end_child(GTK_PANED(parent));
            e->shrink = gtk_paned_get_shrink_end_child(GTK_PANED(parent));
        }
    } else if (GTK_IS_BOX(parent)) {
        /* Assume start-packed (pack-type defaults to start). */
        e->slot = SLOT_BOX_START;
    } else if (GTK_IS_CONTAINER(parent)) {
        e->slot = SLOT_CONTAINER;
    }
}

void floating_register(const char *name, GtkWidget *widget) {
    if (s_n >= MAX_FLOATS || !widget) return;
    FloatingEntry *e = &s_entries[s_n++];
    memset(e, 0, sizeof(*e));
    g_strlcpy(e->name, name, sizeof(e->name));
    e->widget = widget;
    capture_slot(e);
    /* Default geometry for popout. */
    e->float_w = 400;
    e->float_h = 600;
    /* GAP-101 — a fresh pop-out starts UNPINNED (macOS
     * FloatingPanelWindow default); persisted pin state still wins via
     * floating_set_state on session restore. */
    e->pinned  = FALSE;
}

/* GAP-101 — macOS pin visuals: outline tack unpinned (theme-keyed),
 * blue filled tack pinned (ALWAYS the standard asset, matching
 * FloatingPanelWindow.mm which hardcodes the standard dir), with the
 * macOS tooltips. */
static void pin_apply_visuals(GtkWidget *pin, gboolean pinned) {
    gtk_button_set_child(GTK_BUTTON(pin),
        pinned ? panel_frame_icon_image("tabbar/pinTabButton_pinned", 16,
                                        TRUE,  "view-pin-symbolic")
               : panel_frame_icon_image("tabbar/pinTabButton", 16,
                                        FALSE, "view-pin-symbolic"));
    gtk_widget_set_tooltip_text(pin,
        pinned ? "Window is pinned on top — click to unpin"
               : "Pin window on top");
}

/* GAP-72 — pin toggle: transient-for-main on, free toplevel off. */
static void on_pin_toggled(GtkToggleButton *b, gpointer win)
{
    FloatingEntry *e = g_object_get_data(G_OBJECT(b), "float-entry");
    GtkRoot *main_root = g_object_get_data(G_OBJECT(b), "float-main");
    gboolean pinned = npp_toggle_get_active(GTK_WIDGET(b));
    if (e) e->pinned = pinned;
    gtk_window_set_transient_for(GTK_WINDOW(win),
        pinned && GTK_IS_WINDOW(main_root) ? GTK_WINDOW(main_root) : NULL);
    pin_apply_visuals(GTK_WIDGET(b), pinned);   /* GAP-101 */
}

/* GAP-101 — float-header "Dock back" button (macOS _FPWDockBackButton).
 * Deferred to an idle: the button sits in the header bar of the window
 * dock-back destroys — don't tear it down mid-"clicked". */
static gboolean popin_idle(gpointer name) {
    floating_dockback(name);
    g_free(name);
    return G_SOURCE_REMOVE;
}

static void on_popin_clicked(GtkButton *b, gpointer ud) {
    (void)b;
    FloatingEntry *e = ud;
    g_idle_add(popin_idle, g_strdup(e->name));
}

/* Reparent the widget from its float window back into the captured dock
 * slot. Does NOT touch e->float_window — the two callers own the
 * window's fate (explicit destroy vs. letting GTK's close-request
 * default run). */
static void dockback_reparent(FloatingEntry *e) {
    /* GAP-102 mirror — floating_popout already clears the MAIN window's
     * focus before unparenting the frame; the dock-back direction was
     * missing the same guard. Reparenting a subtree that still contains
     * the FLOAT window's focus widget (a clicked row, the filter entry…)
     * plants a stale focus-child in the destination paneds, and every
     * later focus recomputation — e.g. the WM handing focus back to the
     * main window when the float dies — logs one
     * "Error finding last focus widget of GtkPaned…" per side-host
     * paned. Drop the float's focus first; the main window takes focus
     * right after anyway. */
    if (GTK_IS_WINDOW(e->float_window)) {
        GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(e->float_window));
        if (focus && (focus == e->widget ||
                      gtk_widget_is_ancestor(focus, e->widget)))
            gtk_window_set_focus(GTK_WINDOW(e->float_window), NULL);
    }
    g_object_ref(e->widget);
    gtk_container_remove(GTK_CONTAINER(e->float_window), e->widget);
    /* GAP-101 — restore the frame's own title bar for docked life. */
    panel_frame_set_chrome_visible(e->widget, TRUE);

    switch (e->slot) {
    case SLOT_PANED_1:
        gtk_paned_pack1(GTK_PANED(e->parent), e->widget, e->resize, e->shrink);
        break;
    case SLOT_PANED_2:
        gtk_paned_pack2(GTK_PANED(e->parent), e->widget, e->resize, e->shrink);
        break;
    case SLOT_BOX_START:
        npp_box_pack(GTK_BOX(e->parent), e->widget, TRUE, 0);
        break;
    case SLOT_BOX_END:
        npp_box_pack_end(GTK_BOX(e->parent), e->widget, TRUE, 0);
        break;
    case SLOT_CONTAINER:
    case SLOT_NONE:
        gtk_container_add(GTK_CONTAINER(e->parent), e->widget);
        break;
    }
    g_object_unref(e->widget);
    gtk_widget_show(e->widget);
    /* GAP-98: the re-pack emits no show — let the dock re-derive its
     * visibility (and restore its width if it was collapsed). */
    if (s_dock_hook) s_dock_hook(e->widget);
}

static gboolean on_float_window_delete(GtkWindow *w, gpointer ud) {
    FloatingEntry *e = (FloatingEntry *)ud;
    if (!e) return FALSE;
    /* Persist geometry before closing. */
    gtk_window_get_size(w, &e->float_w, &e->float_h);
    /* GAP-101 — macOS red-✕ semantics (windowShouldClose →
     * simulateCloseClick): closing the float window closes the PANEL,
     * it does not dock it back open. Reparent the frame into its dock
     * slot first (GAP-98: never destroy the window mid-emission), then
     * run the frame's ✕ chain — with float_window already NULL the
     * chain skips its dock-back branch and simply hides the content,
     * driving the module visibility flag, the dock recount and the
     * toolbar sync. Reopening from the menu shows the panel docked,
     * exactly like macOS. */
    dockback_reparent(e);
    e->float_window = NULL;
    panel_frame_refresh_pop_icon(e->widget);   /* GAP-101 */
    panel_frame_simulate_close(e->widget);
    if (s_layout_hook) s_layout_hook();
    return FALSE;   /* let GTK destroy the now-childless window */
}

void floating_popout(const char *name) {
    FloatingEntry *e = find_entry(name); if (!e || e->float_window) return;
    if (!e->widget || !e->parent) return;

    /* Root of the docked parent = the main window; grab it BEFORE the
     * removal below unparents everything. */
    GtkRoot *main_root = gtk_widget_get_root(e->parent);

    /* GAP-99: remove from the LIVE parent, not the captured slot — the
     * paned-chain dock re-nests frames, so the frame may sit inside a
     * GtkPaned even though it was registered in the host box. Dock-back
     * still targets the captured e->parent; the chain rebuild picks the
     * frame up from there. */
    GtkWidget *live_parent = gtk_widget_get_parent(e->widget);
    if (!live_parent) return;

    /* GAP-102 — if the focused widget sits inside the frame we're about
     * to unparent, clear the main window's focus first: GTK otherwise
     * clears the chain mid-removal and logs stale paned focus-child
     * warnings (the float window takes focus right after anyway). */
    if (GTK_IS_WINDOW(main_root)) {
        GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(main_root));
        if (focus && gtk_widget_is_ancestor(focus, e->widget))
            gtk_window_set_focus(GTK_WINDOW(main_root), NULL);
    }

    /* Hold a ref so the widget survives reparenting. */
    g_object_ref(e->widget);
    gtk_container_remove(GTK_CONTAINER(live_parent), e->widget);

    /* GAP-98: the removal emits no hide — let the dock re-derive its
     * visibility (collapses when the detached panel was the last one). */
    if (s_dock_hook) s_dock_hook(NULL);

    /* GAP-184 (macOS 8b22e9d rule) — a panel popped out of the LEFT or
     * BOTTOM host is silently re-homed to the RIGHT host: dock-back
     * targets the registration slot (the right stack), so flipping the
     * remembered side here keeps the pref, the chrome and the next
     * launch consistent with where the panel will actually land. */
    if (panelstate_side(name) != NPP_DOCK_RIGHT) {
        panelstate_note_side_v(name, NPP_DOCK_RIGHT);
        panel_frame_set_dock_side(e->widget, NPP_DOCK_RIGHT);
    }

    GtkWidget *win = gtk_window_new();
    /* Just the user-facing panel title from the frame's bar ("Folder as
     * Workspace", "MCP Server") — NOT the internal registry key
     * ("workspace", "plugin-panel-5"), and no "— Nextpad++ Panel"
     * suffix (user request 2026-08-13). */
    const char *disp = panel_frame_get_title(e->widget);
    gtk_window_set_title(GTK_WINDOW(win), disp ? disp : e->name);
    gtk_window_set_default_size(GTK_WINDOW(win), e->float_w, e->float_h);
    g_signal_connect(win, "close-request",
                     G_CALLBACK(on_float_window_delete), e);

    /* GAP-72 — pin toggle in the header bar (macOS FloatingPanelWindow):
     * pinned keeps the panel above the main window. GTK4 has no window
     * levels, so pin = transient-for-main; unpin = free-floating. */
    {
        GtkWidget *hb  = gtk_header_bar_new();
        /* Left-aligned title (user request 2026-08-13): the header
         * bar's CENTER slot stays centered no matter what (its internal
         * GtkCenterBox only cedes position under width pressure), so
         * the name is START-packed instead and the center slot gets an
         * empty widget to suppress the default centered title. */
        GtkWidget *tl = gtk_label_new(disp ? disp : e->name);
        gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
        gtk_widget_add_css_class(tl, "title");
        gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), tl);
        gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hb),
            gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
        /* GAP-101 — macOS float chrome: [pin][pop-in] at the trailing
         * edge (FloatingPanelWindow accessory). pack_end order: first
         * packed lands rightmost, so pop-in goes in first. */
        GtkWidget *popin = gtk_button_new();
        /* GAP-123 chrome restyle — dock-back = arrow.down.forward.square
         * (macOS 2ccf0d9 uses the same symbol family in the float
         * titlebar; the pop_in PNG is retired). */
        gtk_button_set_child(GTK_BUTTON(popin),
            panel_frame_sfsymbol_image("arrow.down.forward.square", 16,
                                       "go-down"));
        gtk_button_set_has_frame(GTK_BUTTON(popin), FALSE);
        gtk_widget_set_tooltip_text(popin, i18n_translate("Dock back"));
        g_signal_connect(popin, "clicked",
                         G_CALLBACK(on_popin_clicked), e);
        gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), popin);

        GtkWidget *pin = gtk_toggle_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(pin), FALSE);
        npp_toggle_set_active(pin, e->pinned);
        pin_apply_visuals(pin, e->pinned);
        g_object_set_data(G_OBJECT(pin), "float-entry", e);
        g_object_set_data(G_OBJECT(pin), "float-main",  main_root);
        g_signal_connect(pin, "toggled", G_CALLBACK(on_pin_toggled), win);
        gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), pin);
        gtk_window_set_titlebar(GTK_WINDOW(win), hb);
    }
    if (e->pinned && GTK_IS_WINDOW(main_root))
        gtk_window_set_transient_for(GTK_WINDOW(win),
                                     GTK_WINDOW(main_root));

    gtk_container_add(GTK_CONTAINER(win), e->widget);
    g_object_unref(e->widget);

    /* GAP-101 — the float window's native chrome (title + ✕ + pin +
     * pop-in) takes over: collapse the frame's own title bar so the
     * popped panel doesn't show a double header (macOS PanelFrame
     * setPopped: collapses to 0). */
    panel_frame_set_chrome_visible(e->widget, FALSE);

    gtk_widget_show_all(win);
    e->float_window = win;
    if (s_layout_hook) s_layout_hook();
}

void floating_dockback(const char *name) {
    FloatingEntry *e = find_entry(name); if (!e || !e->float_window) return;
    if (!e->widget || !e->parent) return;

    GtkWidget *win = e->float_window;
    dockback_reparent(e);
    e->float_window = NULL;
    panel_frame_refresh_pop_icon(e->widget);   /* GAP-101 */
    gtk_widget_destroy(win);
    if (s_layout_hook) s_layout_hook();
}

void floating_toggle(const char *name) {
    FloatingEntry *e = find_entry(name); if (!e) return;
    if (e->float_window) floating_dockback(name);
    else                  floating_popout(name);
}

gboolean floating_is_floating(const char *name) {
    FloatingEntry *e = find_entry(name);
    return e && e->float_window != NULL;
}

/* ── GAP-83 — persistence support (panelstate.c) ─────────────────────── */

void floating_set_state(const char *name, int w, int h, gboolean pinned) {
    FloatingEntry *e = find_entry(name); if (!e) return;
    if (w >= 100 && h >= 100) { e->float_w = w; e->float_h = h; }
    e->pinned = pinned;
}

gboolean floating_get_state(const char *name, int *w, int *h,
                            gboolean *pinned) {
    FloatingEntry *e = find_entry(name); if (!e) return FALSE;
    if (w)      *w      = e->float_w;
    if (h)      *h      = e->float_h;
    if (pinned) *pinned = e->pinned;
    return TRUE;
}

void floating_capture_geometry(void) {
    for (int i = 0; i < s_n; i++) {
        FloatingEntry *e = &s_entries[i];
        if (e->float_window)
            gtk_window_get_size(GTK_WINDOW(e->float_window),
                                &e->float_w, &e->float_h);
    }
}

void floating_set_layout_hook(void (*hook)(void)) {
    s_layout_hook = hook;
}

void floating_set_dock_hook(void (*hook)(GtkWidget *frame_or_null)) {
    s_dock_hook = hook;
}
