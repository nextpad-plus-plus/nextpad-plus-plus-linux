/*
 * npp_menu.c — GtkPopoverMenu-backed context menu.
 *
 * See npp_menu.h for the why. This file is the runtime: each NppMenu
 * owns a GMenu (model) plus, for the root menu only, a transient
 * GSimpleActionGroup that backs every callback-style item. Sections in
 * the GMenu render as separator-delimited groups. Sub-menus are nested
 * GMenuModels; the popover widget is built once, lazily, when the menu
 * is popped up.
 */

#include "npp_menu.h"
#include <glib.h>
#include <gio/gio.h>
#include <gtk/gtk.h>

/* ------------------------------------------------------------------ */
/* Per-NppMenu state                                                   */
/* ------------------------------------------------------------------ */
struct NppMenu {
    /* This menu's model (a GMenu that contains 1+ sections). Submenus
     * point to their own GMenu via g_menu_append_submenu in the parent. */
    GMenu              *model;
    /* Current open section — separator starts a new one. */
    GMenu              *cur_section;

    /* Pointer back to root NppMenu (root->root == root). The root owns
     * the action group, the next-id counter, and the eventual popover. */
    NppMenu            *root;

    /* --- root-only fields below --- */
    GSimpleActionGroup *actions;     /* "rcm" namespace for callback items */
    int                 next_id;     /* generates unique action names      */
    GSList             *subs;        /* every sub NppMenu, for free()      */
    GtkWidget          *popover;     /* GtkPopoverMenu, NULL until popup  */

    /* GH #3 / macOS parity — reopen-on-outside-right-click. A right
     * click while the menu is open is consumed by the popover's
     * autohide (GTK closes the menu and swallows the press), so every
     * other right-click "did nothing". macOS/Windows context menus
     * dismiss AND reopen at the new spot. A capture-phase gesture on
     * the popover spots the outside press, translates it into the
     * anchor's coordinates, and the teardown idle calls the hook. */
    GtkWidget          *anchor;      /* popup anchor (borrowed)           */
    GtkWidget          *reopen_target; /* coords + bounds for the hook     */
    void (*reopen_cb)(double x, double y, gpointer user);
    gpointer            reopen_data;
    double              reopen_x, reopen_y;
    gboolean            reopen_pending;
};

/* ------------------------------------------------------------------ */
/* Callback adapter — bridges GtkButton-style cb to GSimpleAction      */
/* "activate" so existing callers don't have to change their callback  */
/* signatures.                                                          */
/* ------------------------------------------------------------------ */
typedef struct {
    GCallback cb;
    gpointer  data;
} CbClosure;

static void cb_closure_free(gpointer ud, GClosure *closure) {
    (void)closure;
    g_free(ud);
}

static void action_activated_thunk(GSimpleAction *a, GVariant *param,
                                   gpointer ud)
{
    (void)a; (void)param;
    CbClosure *c = ud;
    typedef void (*BtnFn)(GtkButton *, gpointer);
    BtnFn fn = (BtnFn) c->cb;
    fn(NULL, c->data);
}

/* For check items — handler must update state then run the user cb.   */
static void check_change_state(GSimpleAction *a, GVariant *value,
                               gpointer ud)
{
    g_simple_action_set_state(a, value);
    CbClosure *c = ud;
    typedef void (*CheckFn)(GtkCheckButton *, gpointer);
    CheckFn fn = (CheckFn) c->cb;
    fn(NULL, c->data);
}

/* ------------------------------------------------------------------ */
/* alloc / new                                                          */
/* ------------------------------------------------------------------ */
static NppMenu *alloc_menu(void) {
    NppMenu *m = g_new0(NppMenu, 1);
    m->model       = g_menu_new();
    m->cur_section = g_menu_new();
    g_menu_append_section(m->model, NULL, G_MENU_MODEL(m->cur_section));
    return m;
}

NppMenu *npp_menu_new(void) {
    NppMenu *m = alloc_menu();
    m->root    = m;
    m->actions = g_simple_action_group_new();
    return m;
}

/* ------------------------------------------------------------------ */
/* Item add — three flavours                                            */
/* ------------------------------------------------------------------ */

/* Register a new transient action under the root's "rcm" group; return
 * the GSimpleAction (owned by the group). Generates a name like "i17". */
static GSimpleAction *register_transient_action(NppMenu *m,
                                                gboolean stateful,
                                                gboolean initial_state,
                                                gboolean enabled,
                                                GCallback cb,
                                                gpointer data,
                                                gchar **out_full_action)
{
    int id = m->root->next_id++;
    gchar name[32];
    g_snprintf(name, sizeof(name), "i%d", id);

    GSimpleAction *a;
    if (stateful) {
        a = g_simple_action_new_stateful(name, NULL,
                                         g_variant_new_boolean(initial_state));
        if (cb) {
            CbClosure *c = g_new(CbClosure, 1);
            c->cb = cb; c->data = data;
            g_signal_connect_data(a, "change-state",
                                  G_CALLBACK(check_change_state),
                                  c, cb_closure_free, 0);
        }
    } else {
        a = g_simple_action_new(name, NULL);
        if (cb) {
            CbClosure *c = g_new(CbClosure, 1);
            c->cb = cb; c->data = data;
            g_signal_connect_data(a, "activate",
                                  G_CALLBACK(action_activated_thunk),
                                  c, cb_closure_free, 0);
        }
    }
    g_simple_action_set_enabled(a, enabled);
    g_action_map_add_action(G_ACTION_MAP(m->root->actions), G_ACTION(a));
    /* Drop our ref — action group keeps one. */
    g_object_unref(a);

    if (out_full_action)
        *out_full_action = g_strdup_printf("rcm.%s", name);
    return a;
}

gpointer npp_menu_add(NppMenu *m, const char *label,
                      GCallback cb, gpointer data)
{
    gchar *full = NULL;
    /* When cb is NULL we still register an action — but disabled, so the
     * item renders as a non-clickable header (used by spell's
     * "Suggestions for …" row). */
    GSimpleAction *a = register_transient_action(m, FALSE, FALSE,
                                                 cb != NULL,
                                                 cb, data, &full);
    GMenuItem *it = g_menu_item_new(label, full);
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
    g_free(full);
    return a;  /* opaque handle for set_sensitive */
}

gpointer npp_menu_add_check(NppMenu *m, const char *label, gboolean active,
                            GCallback cb, gpointer data)
{
    gchar *full = NULL;
    GSimpleAction *a = register_transient_action(m, TRUE, active,
                                                 TRUE,
                                                 cb, data, &full);
    GMenuItem *it = g_menu_item_new(label, full);
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
    g_free(full);
    return a;
}

void npp_menu_add_action(NppMenu *m, const char *label,
                         const char *action_full_name)
{
    GMenuItem *it = g_menu_item_new(label, action_full_name);
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
}

void npp_menu_add_action_target(NppMenu *m, const char *label,
                                const char *action_full_name, GVariant *target)
{
    GMenuItem *it = g_menu_item_new(label, NULL);
    g_menu_item_set_action_and_target_value(it, action_full_name, target);
    /* g_menu_item_set_action_and_target_value sinks the floating ref
     * and copies as needed; defensively unref if caller passed a fresh
     * non-floating variant. */
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
}

gpointer npp_menu_add_markup(NppMenu *m, const char *markup_label,
                             GCallback cb, gpointer data)
{
    gchar *full = NULL;
    GSimpleAction *a = register_transient_action(m, FALSE, FALSE,
                                                 cb != NULL,
                                                 cb, data, &full);
    GMenuItem *it = g_menu_item_new(markup_label, full);
    g_menu_item_set_attribute(it, "use-markup", "s", "true");
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
    g_free(full);
    return a;
}

void npp_menu_add_action_target_markup(NppMenu *m, const char *markup_label,
                                       const char *action_full_name,
                                       GVariant *target)
{
    GMenuItem *it = g_menu_item_new(markup_label, NULL);
    g_menu_item_set_action_and_target_value(it, action_full_name, target);
    g_menu_item_set_attribute(it, "use-markup", "s", "true");
    g_menu_append_item(m->cur_section, it);
    g_object_unref(it);
}

void npp_menu_item_set_sensitive(gpointer handle, gboolean sensitive)
{
    if (G_IS_SIMPLE_ACTION(handle))
        g_simple_action_set_enabled(G_SIMPLE_ACTION(handle), sensitive);
}

/* ------------------------------------------------------------------ */
/* Separator — implemented as a section break                          */
/* ------------------------------------------------------------------ */
void npp_menu_add_separator(NppMenu *m)
{
    /* If current section is empty, no separator would render — but
     * harmless. Start a new section regardless. */
    GMenu *next = g_menu_new();
    g_menu_append_section(m->model, NULL, G_MENU_MODEL(next));
    g_object_unref(m->cur_section);  /* model holds its own ref */
    m->cur_section = next;
}

/* ------------------------------------------------------------------ */
/* Submenu — child NppMenu sharing the root's action group             */
/* ------------------------------------------------------------------ */
NppMenu *npp_menu_add_submenu(NppMenu *m, const char *label)
{
    NppMenu *sub = alloc_menu();
    sub->root   = m->root;
    /* Don't allocate a separate action group — submenu items live in
     * the root's "rcm" namespace too. */
    g_menu_append_submenu(m->cur_section, label, G_MENU_MODEL(sub->model));
    /* Track for free-on-teardown. */
    m->root->subs = g_slist_prepend(m->root->subs, sub);
    return sub;
}

/* ------------------------------------------------------------------ */
/* Data owner for compat (spell.c spell-ctx storage)                   */
/* ------------------------------------------------------------------ */
GObject *npp_menu_data_owner(NppMenu *m)
{
    return G_OBJECT(m->root->actions);
}

/* ------------------------------------------------------------------ */
/* Pop up / teardown                                                    */
/* ------------------------------------------------------------------ */
static void free_one_sub(gpointer p)
{
    NppMenu *sub = p;
    g_object_unref(sub->cur_section);
    g_object_unref(sub->model);
    g_free(sub);
}

static void teardown_root(NppMenu *root)
{
    /* Detach the popover from its anchor; the popover itself is
     * disposed once we drop our last ref through unparent. */
    if (root->popover) {
        gtk_widget_unparent(root->popover);
        root->popover = NULL;
    }
    g_slist_free_full(root->subs, free_one_sub);
    root->subs = NULL;
    g_object_unref(root->cur_section);
    g_object_unref(root->model);
    g_object_unref(root->actions);
    g_free(root);
}

static gboolean teardown_idle(gpointer ud)
{
    NppMenu *root = ud;
    gboolean reopen = root->reopen_pending && root->reopen_cb;
    void (*cb)(double, double, gpointer) = root->reopen_cb;
    gpointer cbd = root->reopen_data;
    double rx = root->reopen_x, ry = root->reopen_y;
    teardown_root(root);
    /* After the old menu is fully gone, open the new one where the
     * dismissing right-click landed (macOS NSMenu behaviour). */
    if (reopen) cb(rx, ry, cbd);
    return G_SOURCE_REMOVE;
}

/* GH #3 / macOS parity — decide at close time whether the dismissal was
 * an outside RIGHT-click on the target widget. GTK consumes that press
 * before any widget controller sees it (the popup grab dismissal is
 * handled ahead of propagation — verified: a capture gesture on the
 * popover never fires for it), so the only trace left is the live
 * pointer state: at the moment "closed" is emitted the dismissing
 * button is still physically down. Query the seat: button 3 held and
 * the pointer inside the target ⇒ reopen there after teardown. */
static void reopen_check(NppMenu *root)
{
    if (!root->reopen_cb || !root->reopen_target) return;
    GtkNative *nat = gtk_widget_get_native(root->reopen_target);
    if (!nat) return;
    GdkSurface *surf = gtk_native_get_surface(nat);
    GdkDisplay *dpy  = gtk_widget_get_display(root->reopen_target);
    GdkSeat    *seat = dpy ? gdk_display_get_default_seat(dpy) : NULL;
    GdkDevice  *ptr  = seat ? gdk_seat_get_pointer(seat) : NULL;
    if (!surf || !ptr) return;
    double sx = 0, sy = 0;
    GdkModifierType mask = 0;
    if (!gdk_surface_get_device_position(surf, ptr, &sx, &sy, &mask)) return;
    if (!(mask & GDK_BUTTON3_MASK)) return;   /* Escape / item / left click */
    /* Surface → native-widget coords (CSD shadow offset), then into the
     * target widget. */
    double ox = 0, oy = 0;
    gtk_native_get_surface_transform(nat, &ox, &oy);
    graphene_point_t in = GRAPHENE_POINT_INIT((float)(sx - ox), (float)(sy - oy));
    graphene_point_t out;
    if (!gtk_widget_compute_point(GTK_WIDGET(gtk_widget_get_root(root->reopen_target)),
                                  root->reopen_target, &in, &out)) return;
    if (out.x < 0 || out.y < 0 ||
        out.x >= gtk_widget_get_width(root->reopen_target) ||
        out.y >= gtk_widget_get_height(root->reopen_target)) return;
    root->reopen_x = out.x;
    root->reopen_y = out.y;
    root->reopen_pending = TRUE;
    if (g_getenv("NPP_RC_DEBUG"))
        g_message("[rc] closed by outside right-click at (%g,%g) — reopening",
                  out.x, out.y);
}

static void on_popover_closed(GtkPopover *p, gpointer ud)
{
    if (g_getenv("NPP_RC_DEBUG"))
        g_message("[rc] popover closed (%s)", G_OBJECT_TYPE_NAME(p));
    reopen_check((NppMenu *)ud);
    /* Defer to idle so we don't tear down inside the closed-signal
     * emission — GTK's per-window popover list walks during cleanup
     * would otherwise hit a stale entry. Priority HIGH keeps the
     * teardown ahead of the next event so the next right-click starts
     * from a clean slate. */
    g_idle_add_full(G_PRIORITY_HIGH, teardown_idle, ud, NULL);
}

/* GAP-156 — GtkPopoverMenu clips the tail of long menus. The popover
 * surface is sized from a pre-map measurement in which GtkMenuSectionBox
 * counts the item rows but NOT the inter-section separators (verified:
 * a 9-row 4-section menu measures 216 = 9x24 before map, and 255 =
 * 216 + 3x13 once allocated), so every separator costs ~13 hidden px —
 * the 11-item Project-panel workspace menu lost "Run Macro on Files…",
 * the Folder-panel menus lost "Open Terminal Here". Fixing the size
 * after map closes the popover, so correct it up-front: measure the
 * internal scrolled window's viewport, add the separator deficit
 * computed from the menu model, and pin min-content-height (capped near
 * the toplevel height so a huge menu still scrolls). */
static void popover_fix_height(GtkWidget *pop, NppMenu *root)
{
    int nsec = g_menu_model_get_n_items(G_MENU_MODEL(root->model));
    if (nsec < 2) return;                  /* no separators, no deficit */
    GQueue q = G_QUEUE_INIT;
    g_queue_push_tail(&q, pop);
    while (!g_queue_is_empty(&q)) {
        GtkWidget *w = g_queue_pop_head(&q);
        if (GTK_IS_SCROLLED_WINDOW(w)) {
            GtkWidget *vp = gtk_widget_get_first_child(w);
            if (vp) {
                int min = 0, nat = 0;
                gtk_widget_measure(vp, GTK_ORIENTATION_VERTICAL, -1,
                                   &min, &nat, NULL, NULL);
                int want = nat + (nsec - 1) * 13 + 2;
                GtkRoot *rw = gtk_widget_get_root(pop);
                if (rw && GTK_IS_WIDGET(rw)) {
                    int wh = gtk_widget_get_height(GTK_WIDGET(rw));
                    if (wh > 120 && want > wh - 60) want = wh - 60;
                    /* GH #3 — this value becomes the popover's MINIMUM
                     * height, and GDK constrains popups by flip-then-
                     * RESIZE: when the minimum fits neither below nor
                     * above the anchor, the popup surface is resized
                     * BELOW the widget's minimum and GTK dismisses the
                     * popover on map (traced: surface 445px vs min
                     * 554px → closed 4ms after mapping). That killed
                     * every tall context menu opened in a mid-window
                     * band whose height depends on screen, window
                     * position and menu length — the "right-click menu
                     * randomly doesn't open" reports. Clamp the pin to
                     * the space on the BEST side of the anchor so one
                     * placement always fits; the menu scrolls there
                     * instead of dying. */
                    GtkWidget *par = gtk_widget_get_parent(pop);
                    GdkRectangle pt;
                    if (par && wh > 120) {
                        if (!gtk_popover_get_pointing_to(GTK_POPOVER(pop), &pt)) {
                            pt.x = 0; pt.y = 0;
                            pt.width  = gtk_widget_get_width(par);
                            pt.height = gtk_widget_get_height(par);
                        }
                        graphene_point_t tp, bp;
                        graphene_point_t t_in = GRAPHENE_POINT_INIT(
                            (float)pt.x, (float)pt.y);
                        graphene_point_t b_in = GRAPHENE_POINT_INIT(
                            (float)pt.x, (float)(pt.y + pt.height));
                        if (gtk_widget_compute_point(par, GTK_WIDGET(rw), &t_in, &tp) &&
                            gtk_widget_compute_point(par, GTK_WIDGET(rw), &b_in, &bp)) {
                            int above = (int)tp.y;
                            int below = wh - (int)bp.y;
                            int avail = (above > below ? above : below) - 30;
                            if (avail > 120 && want > avail) want = avail;
                        }
                    }
                }
                if (g_getenv("NPP_RC_DEBUG"))
                    g_message("[rc] fix_height nat=%d want=%d rootH=%d", nat, want,
                              rw ? gtk_widget_get_height(GTK_WIDGET(rw)) : -1);
                /* Pin min AND max: min alone still let the popover
                 * REQUEST its natural height, and GDK's flip/resize can
                 * under-allocate that request → dismissed on map. With
                 * both pinned the popup asks for exactly `want` and the
                 * chosen side always accommodates it. */
                gtk_scrolled_window_set_min_content_height(
                    GTK_SCROLLED_WINDOW(w), want);
                gtk_scrolled_window_set_max_content_height(
                    GTK_SCROLLED_WINDOW(w), want);
                gtk_scrolled_window_set_propagate_natural_height(
                    GTK_SCROLLED_WINDOW(w), TRUE);
            }
            g_queue_clear(&q);
            return;   /* main page only — submenu pages are shorter */
        }
        for (GtkWidget *c = gtk_widget_get_first_child(w); c;
             c = gtk_widget_get_next_sibling(c))
            g_queue_push_tail(&q, c);
    }
    g_queue_clear(&q);
}

static GtkWidget *build_popover(NppMenu *root)
{
    /* Insert the action group BEFORE handing the model over: the menu
     * tracker resolves actions while building the items, and a stateful
     * (check) item whose action is missing at that moment is created
     * role-less and stays invisible even after the group appears
     * ("action rcm.iN missing from the start" under GTK_DEBUG=actions —
     * this silently dropped every npp_menu_add_check item that shared a
     * popover with enough earlier items, e.g. the Search-results
     * wrap/purge toggles). */
    GtkWidget *pop = gtk_popover_menu_new_from_model(NULL);
    gtk_widget_insert_action_group(pop, "rcm", G_ACTION_GROUP(root->actions));
    gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(pop),
                                    G_MENU_MODEL(root->model));
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    g_signal_connect(pop, "closed",
                     G_CALLBACK(on_popover_closed), root);
    return pop;
}

static gboolean rc_debug_late_report(gpointer ud)
{
    GtkWidget *pop = ud;   /* NPP_RC_DEBUG diagnostics only */
    g_message("[rc] +200ms mapped=%d visible=%d w=%d h=%d",
              gtk_widget_get_mapped(pop), gtk_widget_get_visible(pop),
              gtk_widget_get_width(pop), gtk_widget_get_height(pop));
    g_object_unref(pop);
    return G_SOURCE_REMOVE;
}

void npp_menu_popup_at(NppMenu *m, GtkWidget *anchor, double x, double y)
{
    NppMenu *root = m->root;
    if (g_getenv("NPP_MENU_DEBUG")) {
        int ns = g_menu_model_get_n_items(G_MENU_MODEL(root->model));
        g_printerr("npp_menu: %d sections\n", ns);
        for (int i = 0; i < ns; i++) {
            GMenuModel *sec = g_menu_model_get_item_link(
                G_MENU_MODEL(root->model), i, G_MENU_LINK_SECTION);
            g_printerr("  sec %d: %d items\n", i,
                       sec ? g_menu_model_get_n_items(sec) : -1);
            if (sec) g_object_unref(sec);
        }
    }
    root->popover = build_popover(root);
    root->anchor  = anchor;
    GdkRectangle r = { (int)x, (int)y, 1, 1 };
    gtk_popover_set_pointing_to(GTK_POPOVER(root->popover), &r);
    gtk_widget_set_parent(root->popover, anchor);
    popover_fix_height(root->popover, root);
    gtk_popover_popup(GTK_POPOVER(root->popover));
    /* GAP-169 — NPP_RC_DEBUG=1: did the surface actually come up? A
     * "popup ... mapped=0" line, or a "closed" line right after it, is
     * the signature of a compositor refusing the popup grab. */
    if (g_getenv("NPP_RC_DEBUG")) {
        g_message("[rc] popup on %s at (%g,%g) mapped=%d visible=%d",
                  G_OBJECT_TYPE_NAME(anchor), x, y,
                  gtk_widget_get_mapped(root->popover),
                  gtk_widget_get_visible(root->popover));
        g_object_ref(root->popover);
        g_timeout_add(200, rc_debug_late_report, root->popover);
    }
}

void npp_menu_popup_at_widget(NppMenu *m, GtkWidget *anchor)
{
    NppMenu *root = m->root;
    root->popover = build_popover(root);
    gtk_widget_set_parent(root->popover, anchor);
    gtk_popover_popup(GTK_POPOVER(root->popover));
}

/* GH #3 — see struct: reopen the menu when an outside right-click on the
 * open popover lands back inside the anchor widget. */
void npp_menu_set_reopen(NppMenu *m, GtkWidget *target,
                         void (*cb)(double x, double y, gpointer user),
                         gpointer user)
{
    NppMenu *root = m->root;
    root->reopen_target = target;
    root->reopen_cb     = cb;
    root->reopen_data   = user;
}

gchar *npp_menu_escape_label(const char *text)
{
    if (!text) return NULL;
    GString *s = g_string_sized_new(strlen(text) + 8);
    for (const char *p = text; *p; p++) {
        if (*p == '_') g_string_append_c(s, '_');
        g_string_append_c(s, *p);
    }
    return g_string_free(s, FALSE);
}

gchar *npp_menu_unescape_label(const char *label)
{
    if (!label) return NULL;
    GString *s = g_string_sized_new(strlen(label));
    for (const char *p = label; *p; p++) {
        if (*p == '_') {
            if (p[1] != '_') continue;      /* mnemonic marker */
            p++;                            /* "__" -> literal "_" */
        }
        g_string_append_c(s, *p);
    }
    return g_string_free(s, FALSE);
}
