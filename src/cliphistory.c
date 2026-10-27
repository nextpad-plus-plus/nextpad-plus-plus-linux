#include "cliphistory.h"
#include "gtk_compat.h"
#include "editor.h"
#include <string.h>
#include "i18n.h"

/* GAP-71 — 30 entries, matching macOS ClipboardHistoryPanel. */
#define CLIP_MAX 30

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */
static GtkWidget   *s_panel    = NULL;
static GtkListBox  *s_listbox  = NULL;
static GtkWidget   *s_window   = NULL;
static GQueue      *s_history  = NULL;   /* GQueue of g_strdup'd strings */

/* GH linux#25 — clipboard monitoring runs ONLY while the panel is mapped
 * (macOS parity: ClipboardHistoryPanel start/stopMonitoring on open/close).
 * The old always-on "changed" listener made an idle, backgrounded app read
 * the clipboard on every system-wide copy; legacy-encoded X11 text then
 * went through GdkX11TextListConverter on a GLib worker thread, which
 * intermittently segfaults (symbolized core dump in
 * docs/investigation_gh25_background_segv_clipboard.md). */
static GdkClipboard *s_clipboard   = NULL;   /* clipboard we are connected to */
static gulong        s_changed_id  = 0;      /* "changed" handler id, 0 = off */
static GCancellable *s_read_cancel = NULL;   /* the one in-flight text read   */

/* ------------------------------------------------------------------ */
/* Paste into active editor                                            */
/* ------------------------------------------------------------------ */
static void paste_text(const char *text)
{
    NppDoc *doc = editor_current_doc();
    if (!doc) return;
    scintilla_send_message(SCINTILLA(doc->sci), SCI_REPLACESEL,
                           0, (sptr_t)text);
}

/* ------------------------------------------------------------------ */
/* List row widget                                                     */
/* ------------------------------------------------------------------ */
static GtkWidget *make_row(const char *text)
{
    /* Show first line only, truncated */
    char preview[80];
    const char *nl = strchr(text, '\n');
    int len = nl ? (int)(nl - text) : (int)strlen(text);
    if (len > 72) len = 72;
    snprintf(preview, sizeof(preview), "%.*s", len, text);

    GtkWidget *lbl = gtk_label_new(preview);
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(lbl), 40);
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_widget_set_margin_start(lbl, 4);
    gtk_widget_set_margin_end(lbl, 4);
    gtk_widget_set_margin_top(lbl, 2);
    gtk_widget_set_margin_bottom(lbl, 2);
    return lbl;
}

static void rebuild_listbox(void)
{
    /* Remove old rows */
    GList *children = gtk_container_get_children(GTK_CONTAINER(s_listbox));
    for (GList *l = children; l; l = l->next)
        gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);

    GList *item = s_history->head;
    while (item) {
        const char *text = (const char *)item->data;
        GtkWidget *row = gtk_list_box_row_new();
        gtk_container_add(GTK_CONTAINER(row), make_row(text));
        g_object_set_data(G_OBJECT(row), "clip-text", (gpointer)text);
        gtk_container_add(GTK_CONTAINER(s_listbox), row);
        item = item->next;
    }
    gtk_widget_show_all(GTK_WIDGET(s_listbox));
}

/* ------------------------------------------------------------------ */
/* Clipboard owner-change callback                                     */
/* ------------------------------------------------------------------ */
/* Push `text` (ownership transferred) into the history with dedup + trim. */
static void history_push(char *text)
{
    if (!text || !*text) { g_free(text); return; }

    /* Skip if same as most recent */
    if (!g_queue_is_empty(s_history)) {
        const char *head = (const char *)g_queue_peek_head(s_history);
        if (g_strcmp0(head, text) == 0) { g_free(text); return; }
    }

    /* Trim to max */
    while ((int)g_queue_get_length(s_history) >= CLIP_MAX) {
        char *old = (char *)g_queue_pop_tail(s_history);
        g_free(old);
    }
    g_queue_push_head(s_history, text); /* takes ownership */
    rebuild_listbox();
}

/* Async clipboard-text read completion. */
static void on_clip_text_ready(GObject *src, GAsyncResult *res, gpointer d)
{
    GCancellable *cancel = (GCancellable *)d;   /* ref held by this callback */
    char *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);
    if (cancel == s_read_cancel) g_clear_object(&s_read_cancel);
    g_object_unref(cancel);
    history_push(text);                          /* takes ownership */
}

/* GdkClipboard "changed" — GTK4 clipboard reads are async. */
static void on_clipboard_changed(GdkClipboard *cb, gpointer d)
{
    (void)d;

    /* One read in flight at a time — apps often fire "changed" in bursts,
     * and overlapping reads are part of the GH#25 crash window. */
    if (s_read_cancel) {
        g_cancellable_cancel(s_read_cancel);
        g_clear_object(&s_read_cancel);
    }
    s_read_cancel = g_cancellable_new();

    /* Note on the residual GH#25 window: when a LEGACY X11 owner (STRING/
     * TEXT/COMPOUND_TEXT only) is read, GDK-X11 runs its text-list
     * converter on a worker thread, which can race (the original crash).
     * There is NO public-API way around it — both a gdk_content_formats
     * pre-check and a mime-restricted gdk_clipboard_read_async were tried
     * and verified useless against a legacy-only owner: GDK walks the full
     * legacy target chain regardless. With monitoring now gated on the
     * panel being mapped (above) that converter is reachable only while
     * the user actively keeps Clipboard History open — same exposure
     * semantics as macOS's open-panel polling; the race itself is an
     * upstream GTK bug. */
    gdk_clipboard_read_text_async(cb, s_read_cancel, on_clip_text_ready,
                                  g_object_ref(s_read_cancel));
}

/* ------------------------------------------------------------------ */
/* Monitor lifecycle — active only while the panel is mapped (GH #25)  */
/* ------------------------------------------------------------------ */
static void clip_monitor_start(void)
{
    if (s_changed_id || !s_window) return;
    s_clipboard  = gtk_widget_get_clipboard(s_window);
    s_changed_id = g_signal_connect(s_clipboard, "changed",
                                    G_CALLBACK(on_clipboard_changed), NULL);
    /* macOS catch-up parity: the first poll after startMonitoring records a
     * clipboard that changed while the panel was closed — mirror that with
     * one guarded read of the current content. */
    on_clipboard_changed(s_clipboard, NULL);
}

static void clip_monitor_stop(void)
{
    if (s_changed_id && s_clipboard)
        g_signal_handler_disconnect(s_clipboard, s_changed_id);
    s_changed_id = 0;
    s_clipboard  = NULL;
    if (s_read_cancel) {
        g_cancellable_cancel(s_read_cancel);
        g_clear_object(&s_read_cancel);
    }
}

static void on_panel_map(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    clip_monitor_start();
}

static void on_panel_unmap(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    clip_monitor_stop();
}

static gboolean on_clip_key(GtkEventControllerKey *c, guint keyval,
                            guint keycode, GdkModifierType state,
                            gpointer d)
{
    (void)c; (void)keycode; (void)d;
    if ((state & GDK_CONTROL_MASK) &&
        (keyval == GDK_KEY_c || keyval == GDK_KEY_C)) {
        GtkListBoxRow *row =
            gtk_list_box_get_selected_row(GTK_LIST_BOX(s_listbox));
        const char *text = row
            ? (const char *)g_object_get_data(G_OBJECT(row), "clip-text")
            : NULL;
        if (text) {
            gdk_clipboard_set_text(
                gtk_widget_get_clipboard(GTK_WIDGET(s_listbox)), text);
            return TRUE;
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Row activated → paste                                               */
/* ------------------------------------------------------------------ */
static void on_row_activated(GtkListBox *lb, GtkListBoxRow *row, gpointer d)
{
    (void)lb; (void)d;
    const char *text = (const char *)g_object_get_data(G_OBJECT(row), "clip-text");
    if (text)
        paste_text(text);
}

/* ------------------------------------------------------------------ */
/* Clear button                                                        */
/* ------------------------------------------------------------------ */
static void on_clear(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    g_queue_foreach(s_history, (GFunc)g_free, NULL);
    g_queue_clear(s_history);
    rebuild_listbox();
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

GtkWidget *cliphistory_init(GtkWidget *window)
{
    s_window  = window;
    s_history = g_queue_new();

    /* Panel */
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    /* Q-fix: title-bar + close removed — panel_frame owns chrome. Keep a
     * small toolbar with the "Clear" action just inside the panel body. */
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *clr_btn = gtk_button_new_with_label(i18n_translate("Clear"));
    gtk_button_set_has_frame(GTK_BUTTON(clr_btn), FALSE);
    g_signal_connect(clr_btn, "clicked", G_CALLBACK(on_clear), NULL);
    npp_box_pack(GTK_BOX(hdr), clr_btn, FALSE, 4);
    npp_box_pack(GTK_BOX(box), hdr, FALSE, 2);

    /* List */
    s_listbox = GTK_LIST_BOX(gtk_list_box_new());
    gtk_list_box_set_selection_mode(s_listbox, GTK_SELECTION_SINGLE);
    g_signal_connect(s_listbox, "row-activated", G_CALLBACK(on_row_activated), NULL);
    {
        /* GAP-71 — Ctrl+C with a row selected re-copies that entry to
         * the clipboard without pasting (macOS pasteboardWriterForRow). */
        GtkEventController *kc = gtk_event_controller_key_new();
        g_signal_connect(kc, "key-pressed", G_CALLBACK(on_clip_key), NULL);
        gtk_widget_add_controller(GTK_WIDGET(s_listbox), kc);
    }

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(s_listbox));
    npp_box_pack(GTK_BOX(box), scroll, TRUE, 0);

    GtkWidget *hint = gtk_label_new("<small>Double-click to paste into editor</small>");
    gtk_label_set_use_markup(GTK_LABEL(hint), TRUE);
    npp_box_pack(GTK_BOX(box), hint, FALSE, 2);

    s_panel = box;
    gtk_widget_set_size_request(s_panel, -1, 120);

    /* GH linux#25 + macOS parity: monitor the clipboard ONLY while the
     * panel is actually on screen. map/unmap covers the View-menu toggle,
     * the panel-frame close button, floating reparents and session restore
     * uniformly. The window is realized by map time, so the old Wayland
     * realize-race idle hop is no longer needed. */
    g_signal_connect(s_panel, "map",   G_CALLBACK(on_panel_map),   NULL);
    g_signal_connect(s_panel, "unmap", G_CALLBACK(on_panel_unmap), NULL);

    return s_panel;
}

void cliphistory_set_visible(gboolean v)
{
    if (!s_panel) return;
    GtkWidget *frame = gtk_widget_get_parent(s_panel);
    if (v) {
        if (frame) gtk_widget_show(frame);
        gtk_widget_show(s_panel);
    } else {
        if (frame) gtk_widget_hide(frame);
        gtk_widget_hide(s_panel);
    }
}

gboolean cliphistory_is_visible(void)
{
    return s_panel && gtk_widget_get_visible(s_panel);
}
