/* Real GTK/Scintilla regression: nested primary layout, shared edits and close.
 * Run tools/test-split-view.sh with a built or packaged Scintilla library. */
#include "editor.h"
#include "split.h"
#include "prefs.h"
#include <string.h>

NppPrefs g_prefs;
static GtkWidget *primary_notebook;

/* Only the editor boundary is substituted. The widgets, document ownership
 * and split implementation are real; the primary layout matches editor.c. */
GtkWidget *editor_get_notebook(void) { return primary_notebook; }

NppDoc *editor_doc_at(int page)
{
    GtkWidget *wrapper = gtk_notebook_get_nth_page(GTK_NOTEBOOK(primary_notebook), page);
    return wrapper ? g_object_get_data(G_OBJECT(wrapper), "test-doc") : NULL;
}

const char *editor_doc_display_name(const NppDoc *doc, char *buf, size_t size)
{
    g_strlcpy(buf, doc->custom_name, size);
    return buf;
}

static sptr_t send(GtkWidget *view, unsigned int message, uptr_t wparam, sptr_t lparam)
{
    return scintilla_send_message(SCINTILLA(view), message, wparam, lparam);
}

static void drain_events(void)
{
    while (g_main_context_iteration(NULL, FALSE)) {}
}

static void add_primary(NppDoc *doc, const char *text)
{
    doc->sci = scintilla_new();
    send(doc->sci, SCI_SETTEXT, 0, (sptr_t)text);
    GtkWidget *wrapper = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(wrapper), doc->sci);
    g_object_set_data(G_OBJECT(wrapper), "test-doc", doc);
    gtk_notebook_append_page(GTK_NOTEBOOK(primary_notebook), wrapper,
                            gtk_label_new(doc->custom_name));
}

static void expect_text(GtkWidget *view, const char *expected)
{
    g_assert_nonnull(view);
    g_assert_cmpint(send(view, SCI_GETLENGTH, 0, 0), ==, strlen(expected));
    const char *actual = (const char *)send(view, SCI_GETCHARACTERPOINTER, 0, 0);
    g_assert_cmpmem(actual, strlen(expected), expected, strlen(expected));
}

int main(void)
{
    gtk_init();
    GtkWidget *window = gtk_window_new();
    primary_notebook = gtk_notebook_new();
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), primary_notebook);
    GtkWidget *inner_split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_start_child(GTK_PANED(inner_split), overlay);
    GtkWidget *primary = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(primary), inner_split);
    gtk_window_set_child(GTK_WINDOW(window), split_init(primary, window));

    NppDoc first = {.custom_name = "First note"};
    NppDoc second = {.custom_name = "Selected note"};
    add_primary(&first, "First document.");
    add_primary(&second, "Selected document.");
    gtk_notebook_set_current_page(GTK_NOTEBOOK(primary_notebook), 1);
    split_toggle();
    GtkWidget *clone = split_secondary_current_sci();
    g_assert_nonnull(clone);
    g_assert_true(split_is_visible());
    g_assert_cmpint(send(clone, SCI_GETDOCPOINTER, 0, 0), ==,
                    send(second.sci, SCI_GETDOCPOINTER, 0, 0));
    expect_text(clone, "Selected document.");

    GtkWidget *secondary = gtk_widget_get_ancestor(clone, GTK_TYPE_NOTEBOOK);
    g_assert_nonnull(secondary);
    GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(secondary), 0);
    g_assert_cmpstr(gtk_notebook_get_tab_label_text(GTK_NOTEBOOK(secondary), page),
                    ==, "↔ Selected note");
    split_toggle();
    g_assert_false(split_is_visible());
    split_toggle();
    g_assert_true(split_secondary_current_sci() == clone);
    g_assert_cmpint(gtk_notebook_get_n_pages(GTK_NOTEBOOK(secondary)), ==, 1);

    send(clone, SCI_APPENDTEXT, strlen(" Shared edit."), (sptr_t)" Shared edit.");
    expect_text(second.sci, "Selected document. Shared edit.");
    send(second.sci, SCI_APPENDTEXT, 1, (sptr_t)"!");
    expect_text(clone, "Selected document. Shared edit.!");

    /* Closing the original must leave the clone's document alive. */
    GtkWidget *original = second.sci;
    g_object_add_weak_pointer(G_OBJECT(original), (gpointer *)&original);
    gtk_notebook_remove_page(GTK_NOTEBOOK(primary_notebook), 1);
    drain_events();
    g_assert_null(original);
    expect_text(clone, "Selected document. Shared edit.!");
    send(clone, SCI_APPENDTEXT, 1, (sptr_t)"?");
    split_close_secondary_tab();
    g_assert_null(split_secondary_current_sci());
    g_assert_false(split_is_visible());

    /* Closing one of several clones must preserve every remaining view. */
    split_toggle();
    GtkWidget *survivor = split_secondary_current_sci();
    split_clone_current();
    g_assert_cmpint(gtk_notebook_get_n_pages(GTK_NOTEBOOK(secondary)), ==, 2);
    split_close_secondary_tab();
    g_assert_true(split_secondary_current_sci() == survivor);
    expect_text(survivor, "First document.");
    expect_text(first.sci, "First document.");
    split_close_secondary_tab();
    for (int i = 0; i < 30; ++i) {
        split_toggle();
        expect_text(split_secondary_current_sci(), "First document.");
        split_close_secondary_tab();
        expect_text(first.sci, "First document.");
    }

    gtk_notebook_remove_page(GTK_NOTEBOOK(primary_notebook), 0);
    split_toggle();
    g_assert_false(split_is_visible());
    g_assert_null(split_secondary_current_sci());

    /* Window teardown must also release a clone that was never closed. */
    NppDoc last = {.custom_name = "Last note"};
    add_primary(&last, "Window teardown.");
    split_toggle();
    expect_text(split_secondary_current_sci(), "Window teardown.");
    gtk_window_destroy(GTK_WINDOW(window));
    drain_events();
    g_print("split view: nested lookup, labels, shared edits and lifecycle passed\n");
    return 0;
}
