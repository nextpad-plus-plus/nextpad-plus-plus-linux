#include "workspace.h"
#include "gtk_compat.h"
#include "prefs.h"      /* ws_sync_roots_to_prefs: roots_set + prefs_save */
#include "npp_menu.h"
#include "editor.h"
#include "macrobatch.h"
#include "find_window.h"
#include "i18n.h"     /* GAP-191 */
#include <errno.h>
#include <gtk/gtk.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* TreeStore columns                                                  */
/* ------------------------------------------------------------------ */

enum {
    COL_NAME = 0,
    COL_PATH,
    COL_IS_DIR,
    N_COLS
};

/* Sentinel value stored in COL_PATH for unloaded directory placeholders */
#define DUMMY_PATH "##dummy##"

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static GtkWidget    *s_panel    = NULL;
static GtkWidget    *s_tree     = NULL;
static GtkWidget    *s_path_lbl = NULL;
static GtkTreeStore *s_store    = NULL;
/* Q-align: toolbar state for filter + refresh / expand / fold / locate. */
static GtkWidget          *s_filter_entry = NULL;
static GtkTreeModelFilter *s_filter_model = NULL;
static char               *s_filter_needle = NULL; /* lowercased, owned */
static GtkWidget    *s_window   = NULL;  /* parent for dialogs */
static char         *s_root     = NULL;

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static gboolean has_only_dummy(GtkTreeIter *parent)
{
    GtkTreeIter child;
    if (!gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store), &child, parent))
        return FALSE;
    char *path = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(s_store), &child, COL_PATH, &path, -1);
    gboolean result = (path && strcmp(path, DUMMY_PATH) == 0);
    g_free(path);
    return result;
}

static void add_dummy(GtkTreeIter *parent)
{
    GtkTreeIter dummy;
    gtk_tree_store_append(s_store, &dummy, parent);
    gtk_tree_store_set(s_store, &dummy,
                       COL_NAME,   "",
                       COL_PATH,   DUMMY_PATH,
                       COL_IS_DIR, FALSE,
                       -1);
}

/* Fill children of parent_iter from the filesystem directory at path. */
static void populate_dir(GtkTreeIter *parent_iter, const char *path)
{
    GFile  *dir = g_file_new_for_path(path);
    GError *err = NULL;
    GFileEnumerator *en = g_file_enumerate_children(
        dir,
        G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NONE, NULL, &err);
    g_object_unref(dir);

    if (!en) {
        if (err) g_error_free(err);
        return;
    }

    /* Collect entries first so we can sort: dirs before files */
    GSList *dirs = NULL, *files = NULL;

    GFileInfo *info;
    while ((info = g_file_enumerator_next_file(en, NULL, NULL)) != NULL) {
        const char *name = g_file_info_get_name(info);
        if (name[0] == '.') { g_object_unref(info); continue; } /* skip hidden */
        GFileType type = g_file_info_get_file_type(info);
        char *child_path = g_build_filename(path, name, NULL);
        /* Store as "name\0path\0is_dir" packed in a single allocation */
        gboolean is_dir = (type == G_FILE_TYPE_DIRECTORY);
        char *entry = g_strdup_printf("%s%c%s%c%d",
                                      name, '\0', child_path, '\0', (int)is_dir);
        if (is_dir) dirs  = g_slist_prepend(dirs,  entry);
        else        files = g_slist_prepend(files, entry);
        g_free(child_path);
        g_object_unref(info);
    }
    g_file_enumerator_close(en, NULL, NULL);
    g_object_unref(en);

    /* Sort both lists alphabetically */
    dirs  = g_slist_sort(dirs,  (GCompareFunc)g_ascii_strcasecmp);
    files = g_slist_sort(files, (GCompareFunc)g_ascii_strcasecmp);

    /* Insert: directories first, then files */
    GSList *lists[2] = { dirs, files };
    for (int l = 0; l < 2; l++) {
        for (GSList *node = lists[l]; node; node = node->next) {
            char *entry   = (char *)node->data;
            const char *nm = entry;
            const char *fp = entry + strlen(nm) + 1;
            gboolean    id = (gboolean)atoi(fp + strlen(fp) + 1);

            GtkTreeIter iter;
            gtk_tree_store_append(s_store, &iter, parent_iter);
            gtk_tree_store_set(s_store, &iter,
                               COL_NAME,   nm,
                               COL_PATH,   fp,
                               COL_IS_DIR, id,
                               -1);
            if (id) add_dummy(&iter); /* expander placeholder */
        }
    }

    g_slist_free_full(dirs,  g_free);
    g_slist_free_full(files, g_free);
}

/* ------------------------------------------------------------------ */
/* Cell renderer — folder/file icon via icon theme                    */
/* ------------------------------------------------------------------ */

/* P16 — macOS-port treeview icons. Cached pixbufs (lazy-loaded). */
static GdkPixbuf *s_folder_closed_pb = NULL;
static GdkPixbuf *s_folder_open_pb   = NULL;
static GdkPixbuf *s_file_pb          = NULL;

/* The standard/ treeview icons are the colour set (the light/dark variants
 * are monochrome line-art). Load native then HYPER-downsample to `size`. */
static GdkPixbuf *load_tree_pb(const char *leaf, int size) {
    gchar *p = g_build_filename(
        RESOURCES_DIR, "icons", "standard", "panels", "treeview", leaf, NULL);
    GdkPixbuf *full = gdk_pixbuf_new_from_file(p, NULL);
    g_free(p);
    if (!full) return NULL;
    GdkPixbuf *pb = gdk_pixbuf_scale_simple(full, size, size, GDK_INTERP_HYPER);
    g_object_unref(full);
    return pb;
}

static void render_icon(GtkTreeViewColumn *col, GtkCellRenderer *cell,
                        GtkTreeModel *model, GtkTreeIter *iter, gpointer d)
{
    (void)col; (void)d;
    gboolean is_dir;
    char *path = NULL;
    gtk_tree_model_get(model, iter, COL_IS_DIR, &is_dir, COL_PATH, &path, -1);
    gboolean is_dummy = (path && strcmp(path, DUMMY_PATH) == 0);
    g_free(path);
    if (is_dummy) {
        g_object_set(cell, "pixbuf", NULL, NULL);
        return;
    }

    if (!s_folder_closed_pb) s_folder_closed_pb = load_tree_pb("project_folder_close.png", 16);
    if (!s_folder_open_pb)   s_folder_open_pb   = load_tree_pb("project_folder_open.png",  16);
    if (!s_file_pb)          s_file_pb          = load_tree_pb("project_file.png",         16);

    GdkPixbuf *pb = is_dir ? s_folder_closed_pb : s_file_pb;
    if (pb) {
        g_object_set(cell, "pixbuf", pb, NULL);
    } else {
        g_object_set(cell, "icon-name", is_dir ? "folder" : "text-x-generic", NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Signal handlers                                                    */
/* ------------------------------------------------------------------ */

static void ws_dbg_press(GtkGestureClick *g, int n, double x, double y,
                         gpointer u) {
    (void)g;(void)n;(void)u;
    int bx = 0, by = 0;
    gtk_tree_view_convert_widget_to_bin_window_coords(
        GTK_TREE_VIEW(s_tree), (int)x, (int)y, &bx, &by);
    GtkTreePath *tp = NULL; GtkTreeViewColumn *col = NULL; int cx=0, cy=0;
    gboolean on = gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(s_tree),
                        bx, by, &tp, &col, &cx, &cy);
    gchar *ps = on ? gtk_tree_path_to_string(tp) : g_strdup("(none)");
    gboolean expanded = on ? gtk_tree_view_row_expanded(GTK_TREE_VIEW(s_tree), tp) : FALSE;
    g_printerr("wsdbg: press w(%.0f,%.0f) bin(%d,%d) path=%s cell_x=%d expanded=%d\n",
               x, y, bx, by, ps, cx, expanded);
    g_free(ps);
    if (tp) gtk_tree_path_free(tp);
}

static void ws_dbg_collapsed(GtkTreeView *tv, GtkTreeIter *it,
                             GtkTreePath *tp, gpointer u) {
    (void)tv;(void)it;(void)u;
    if (g_getenv("NPP_WS_DEBUG")) {
        gchar *ps = gtk_tree_path_to_string(tp);
        g_printerr("wsdbg: row-collapsed %s\n", ps); g_free(ps);
    }
}
static gboolean ws_dbg_test_collapse(GtkTreeView *tv, GtkTreeIter *it,
                                     GtkTreePath *tp, gpointer u) {
    (void)tv;(void)it;(void)u;
    if (g_getenv("NPP_WS_DEBUG")) {
        gchar *ps = gtk_tree_path_to_string(tp);
        g_printerr("wsdbg: test-collapse %s\n", ps); g_free(ps);
    }
    return FALSE;   /* allow */
}
static gboolean ws_dbg_test_expand(GtkTreeView *tv, GtkTreeIter *it,
                                   GtkTreePath *tp, gpointer u) {
    (void)tv;(void)it;(void)u;
    if (g_getenv("NPP_WS_DEBUG")) {
        gchar *ps = gtk_tree_path_to_string(tp);
        g_printerr("wsdbg: test-expand %s\n", ps); g_free(ps);
    }
    return FALSE;
}

static void on_row_expanded(GtkTreeView *tv, GtkTreeIter *iter,
                             GtkTreePath *tp, gpointer d)
{
    (void)tv; (void)tp; (void)d;
    /* The view iter belongs to the FILTER model — translate to the
     * backing store before mutating it. */
    GtkTreeIter sit = *iter;
    if (s_filter_model)
        gtk_tree_model_filter_convert_iter_to_child_iter(
            s_filter_model, &sit, iter);
    if (!has_only_dummy(&sit)) return;

    /* Populate FIRST, remove the dummy AFTER: removing the last child
     * mid-expand makes GTK cancel the expansion (the first click on an
     * unloaded folder visibly did nothing; the second worked). */
    char *dir_path = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(s_store), &sit, COL_PATH, &dir_path, -1);
    GtkTreeIter dummy;
    gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store), &dummy, &sit);
    if (dir_path) {
        populate_dir(&sit, dir_path);
        g_free(dir_path);
    }
    gtk_tree_store_remove(s_store, &dummy);
}

static void on_row_activated(GtkTreeView *tv, GtkTreePath *tp,
                              GtkTreeViewColumn *col, gpointer d)
{
    (void)tv; (void)col; (void)d;
    GtkTreeModel *model = gtk_tree_view_get_model(tv);   /* filter */
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, tp)) return;

    gboolean is_dir;
    char    *fpath = NULL;
    gtk_tree_model_get(model, &iter,
                       COL_IS_DIR, &is_dir,
                       COL_PATH,   &fpath, -1);
    if (!is_dir && fpath)
        editor_open_path(fpath);
    g_free(fpath);
}

static void on_close_clicked(GtkButton *btn, gpointer d)
{
    (void)btn; (void)d;
    workspace_set_visible(FALSE);
}

/* ------------------------------------------------------------------ */
/* Right-click context menu (P25 — matches macOS FolderTreePanel.mm:    */
/* "Rename…", "Open Terminal Here", "Run by System", "Open in Finder")  */
/* ------------------------------------------------------------------ */

/* Return the absolute path of the currently-selected row. NULL if none. */
static void ws_sync_roots_to_prefs(void);
static char *workspace_selected_path(void) {
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(s_tree));
    GtkTreeModel *model = NULL;
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(sel, &model, &it)) return NULL;
    char *p = NULL;
    gtk_tree_model_get(model, &it, COL_PATH, &p, -1);
    return p;
}

static void ctx_rename(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *old_path = workspace_selected_path();
    if (!old_path) return;

    GtkWidget *d = gtk_dialog_new_with_buttons("Rename",
        s_window ? GTK_WINDOW(s_window) : NULL, GTK_DIALOG_MODAL,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Rename", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(d));
    gtk_container_set_border_width(GTK_CONTAINER(content), 8);
    GtkWidget *entry = gtk_entry_new();
    char *base = g_path_get_basename(old_path);
    gtk_entry_set_text(GTK_ENTRY(entry), base);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_widget_set_size_request(entry, 280, -1);
    g_free(base);
    npp_box_pack(GTK_BOX(content), gtk_label_new(i18n_translate("New name:")), FALSE, 4);
    npp_box_pack(GTK_BOX(content), entry, FALSE, 4);
    gtk_widget_show_all(d);

    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        const char *new_name = gtk_entry_get_text(GTK_ENTRY(entry));
        if (new_name && *new_name) {
            char *parent = g_path_get_dirname(old_path);
            char *new_path = g_build_filename(parent, new_name, NULL);
            if (g_rename(old_path, new_path) == 0) {
                /* Reload the workspace tree to reflect the rename. */
                workspace_refresh();
            } else {
                /* GAP-191 (macOS FolderTreePanel) — a failed rename
                 * must say so. The title resolves through the
                 * harvested mb:RenameTabTemporaryNameAlreadyInUse
                 * translations (lookup is case-folded); the body is
                 * the OS error, macOS's localizedDescription analogue. */
                int e = errno;
                GtkWidget *a = gtk_message_dialog_new(
                    s_window ? GTK_WINDOW(s_window) : NULL,
                    GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING,
                    GTK_BUTTONS_OK, "%s",
                    i18n_translate("Rename Failed"));
                gtk_message_dialog_format_secondary_text(
                    GTK_MESSAGE_DIALOG(a), "%s", g_strerror(e));
                gtk_dialog_run(GTK_DIALOG(a));
                gtk_widget_destroy(a);
            }
            g_free(parent); g_free(new_path);
        }
    }
    gtk_widget_destroy(d);
    g_free(old_path);
}

static void ctx_terminal_here(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    char *dir = g_file_test(p, G_FILE_TEST_IS_DIR)
              ? g_strdup(p) : g_path_get_dirname(p);
    /* Prefer the user's default terminal via xdg-terminal-exec, fall
     * back to gnome-terminal / x-terminal-emulator / xterm. */
    const char *candidates[] = {
        "xdg-terminal-exec", "gnome-terminal", "konsole",
        "xfce4-terminal", "x-terminal-emulator", "xterm", NULL };
    for (int i = 0; candidates[i]; i++) {
        gchar *exec = g_find_program_in_path(candidates[i]);
        if (!exec) continue;
        gchar *cmd = g_strdup_printf("'%s'", exec);
        g_free(exec);
        gchar **argv = NULL;
        g_shell_parse_argv(cmd, NULL, &argv, NULL);
        g_free(cmd);
        if (argv) {
            g_spawn_async(dir, argv, NULL,
                          G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                          G_SPAWN_STDERR_TO_DEV_NULL,
                          NULL, NULL, NULL, NULL);
            g_strfreev(argv);
            break;
        }
    }
    g_free(dir); g_free(p);
}

static void ctx_run_by_system(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    gchar *uri = g_filename_to_uri(p, NULL, NULL);
    if (uri) {
        gtk_show_uri_on_window(NULL, uri, GDK_CURRENT_TIME, NULL);
        g_free(uri);
    }
    g_free(p);
}

static void ctx_open_in_file_manager(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    char *dir = g_file_test(p, G_FILE_TEST_IS_DIR)
              ? g_strdup(p) : g_path_get_dirname(p);
    gchar *uri = g_filename_to_uri(dir, NULL, NULL);
    if (uri)
        gtk_show_uri_on_window(NULL, uri, GDK_CURRENT_TIME, NULL);
    g_free(uri); g_free(dir); g_free(p);
}

/* GAP-21 — batch macro runner preselecting the clicked directory (file
 * rows use their parent directory), matching the macOS Folder-as-
 * Workspace context item. */
static void ctx_run_macro_on_files(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    char *dir = g_file_test(p, G_FILE_TEST_IS_DIR)
              ? g_strdup(p) : g_path_get_dirname(p);
    macrobatch_show_dialog(s_window ? GTK_WINDOW(s_window) : NULL, dir);
    g_free(dir); g_free(p);
}

/* GAP-156 — remaining macOS context-menu rows (FolderTreePanel.mm
 * _menuCopyPath/_menuCopyFileName/_menuFindInFiles/_menuRemoveFolder/
 * _menuOpenFile). */
static void ctx_copy_path(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (p) { npp_clipboard_set_text(p); g_free(p); }
}
static void ctx_copy_file_name(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    char *name = g_path_get_basename(p);
    npp_clipboard_set_text(name);
    g_free(name); g_free(p);
}
static void ctx_find_in_files(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (!p) return;
    char *dir = g_file_test(p, G_FILE_TEST_IS_DIR)
              ? g_strdup(p) : g_path_get_dirname(p);
    find_window_show_fif_dir(s_window ? GTK_WINDOW(s_window) : NULL, dir);
    g_free(dir); g_free(p);
}
static void ctx_remove_root(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (p) { workspace_remove_folder(p); g_free(p); }
}
static void ctx_open_file(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    char *p = workspace_selected_path();
    if (p) { editor_open_path(p); g_free(p); }
}

/* Empty-panel context-menu callbacks. "Remove All" clears the in-memory
 * tree only — no on-disk deletion (matches macOS FolderTreePanel.mm). */
static void ctx_add_folder(GtkButton *mi, gpointer u);
static void ctx_remove_all(GtkButton *mi, gpointer u);

static void on_open_folder_clicked(GtkButton *btn, gpointer d);

static void ctx_add_folder(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    /* Reuses the existing open-folder chooser; "Add Folder" semantics
     * match macOS FolderTreePanel: appends a folder, doesn't replace. */
    on_open_folder_clicked(NULL, NULL);
}

static void ctx_remove_all(GtkButton *mi, gpointer u) {
    (void)mi; (void)u;
    /* In-memory only — no filesystem deletion, matches macOS spec
     * ("Note that nothing is removed physically from the disk."). */
    if (s_store) gtk_tree_store_clear(s_store);
    ws_sync_roots_to_prefs();
}

static void on_tree_button_press(GtkGestureClick *gesture, int n_press,
                                 double x, double y, gpointer u) {
    (void)gesture; (void)n_press; (void)u;

    GtkTreePath *path = NULL;
    gboolean on_row = gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(s_tree),
            (gint)x, (gint)y, &path, NULL, NULL, NULL);

    NppMenu *menu = npp_menu_new();

    if (!on_row) {
        /* Empty-area menu — matches macOS FolderTreePanel.mm:553-668
         * exactly: only "Add Folder…" and "Remove All". */
        npp_menu_add(menu, "Add Folder…", G_CALLBACK(ctx_add_folder), NULL);
        npp_menu_add(menu, "Remove All",  G_CALLBACK(ctx_remove_all), NULL);
    } else {
        gtk_tree_selection_select_path(
            gtk_tree_view_get_selection(GTK_TREE_VIEW(s_tree)), path);
        /* GAP-156 — branch on directory/file/root like macOS
         * FolderTreePanel.mm:571-676 ("Finder Here" → "Open in File
         * Manager", "Terminal Here" → "Open Terminal Here"). */
        gboolean is_dir = FALSE;
        gboolean is_root = gtk_tree_path_get_depth(path) == 1;
        GtkTreeIter it;
        GtkTreeModel *vm = gtk_tree_view_get_model(GTK_TREE_VIEW(s_tree));
        if (gtk_tree_model_get_iter(vm, &it, path))
            gtk_tree_model_get(vm, &it, COL_IS_DIR, &is_dir, -1);
        if (is_dir) {
            if (is_root) {
                /* Root folders are removed, not renamed. */
                npp_menu_add(menu, "Remove", G_CALLBACK(ctx_remove_root), NULL);
                npp_menu_add_separator(menu);
            }
            npp_menu_add(menu, "Copy Path", G_CALLBACK(ctx_copy_path), NULL);
            npp_menu_add(menu, "Find in Files…",
                         G_CALLBACK(ctx_find_in_files), NULL);
            /* GAP-21 — batch macro runner on this folder. */
            npp_menu_add(menu, "Run Macro on Files…",
                         G_CALLBACK(ctx_run_macro_on_files), NULL);
            if (!is_root) {
                npp_menu_add_separator(menu);
                npp_menu_add(menu, "Rename…", G_CALLBACK(ctx_rename), NULL);
            }
            npp_menu_add_separator(menu);
            npp_menu_add(menu, "Open in File Manager",
                         G_CALLBACK(ctx_open_in_file_manager), NULL);
            npp_menu_add(menu, "Open Terminal Here",
                         G_CALLBACK(ctx_terminal_here), NULL);
        } else {
            npp_menu_add(menu, "Open", G_CALLBACK(ctx_open_file), NULL);
            npp_menu_add_separator(menu);
            npp_menu_add(menu, "Copy Path", G_CALLBACK(ctx_copy_path), NULL);
            npp_menu_add(menu, "Copy File Name",
                         G_CALLBACK(ctx_copy_file_name), NULL);
            npp_menu_add_separator(menu);
            npp_menu_add(menu, "Rename…", G_CALLBACK(ctx_rename), NULL);
            npp_menu_add_separator(menu);
            npp_menu_add(menu, "Run by System",
                         G_CALLBACK(ctx_run_by_system), NULL);
            npp_menu_add(menu, "Open in File Manager",
                         G_CALLBACK(ctx_open_in_file_manager), NULL);
            npp_menu_add(menu, "Open Terminal Here",
                         G_CALLBACK(ctx_terminal_here), NULL);
        }
    }
    if (path) gtk_tree_path_free(path);

    npp_menu_popup_at(menu, s_tree, x, y);
}

static void on_open_folder_clicked(GtkButton *btn, gpointer d)
{
    (void)btn; (void)d;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Open Folder as Workspace",
        s_window ? GTK_WINDOW(s_window) : NULL,
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Open",   GTK_RESPONSE_ACCEPT,
        NULL);

    if (s_root)
        gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(dlg), s_root);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        workspace_set_folder(folder);
        g_free(folder);
    }
    gtk_widget_destroy(dlg);
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

/* Q-align toolbar handlers (refresh / expand / fold / locate). */
static void workspace_on_refresh_clicked(GtkButton *b, gpointer ud) {
    (void)b; (void)ud;
    /* Re-load current root(s). workspace_set_folder uses a stored path or
     * we re-walk the tree from the existing root entries. Cheap-and-simple:
     * iterate existing top-level rows, remember their paths, clear, re-add. */
    if (!s_store) return;
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    GtkTreeIter it;
    if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &it)) {
        do {
            gchar *p = NULL;
            gtk_tree_model_get(GTK_TREE_MODEL(s_store), &it, 1 /*COL_PATH*/, &p, -1);
            if (p) g_ptr_array_add(paths, p);
        } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &it));
    }
    workspace_clear();
    for (guint i = 0; i < paths->len; i++)
        workspace_add_folder((const char *)paths->pdata[i]);
    g_ptr_array_free(paths, TRUE);
}
static void workspace_on_expand_all_clicked(GtkButton *b, gpointer ud) {
    (void)b; (void)ud;
    if (s_tree) gtk_tree_view_expand_all(GTK_TREE_VIEW(s_tree));
}
static void workspace_on_fold_all_clicked(GtkButton *b, gpointer ud) {
    (void)b; (void)ud;
    if (s_tree) gtk_tree_view_collapse_all(GTK_TREE_VIEW(s_tree));
}
static void workspace_on_locate_clicked(GtkButton *b, gpointer ud) {
    (void)b; (void)ud;
    /* Stub: walk the tree looking for the current doc's path; select it.
     * Full implementation needs editor.h:editor_current_doc() to give us
     * a path then a tree traversal. Mark as wired-but-not-functional. */
    NppDoc *doc = editor_current_doc();
    if (!doc || !doc->filepath || !s_store || !s_tree) return;
    GtkTreeIter parent, child;
    gboolean done = FALSE;
    if (!gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &parent)) return;
    do {
        if (!gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store),
                                          &child, &parent)) continue;
        do {
            gchar *path = NULL;
            gtk_tree_model_get(GTK_TREE_MODEL(s_store), &child,
                               1, &path, -1);
            if (path && g_strcmp0(path, doc->filepath) == 0) {
                GtkTreePath *sp = gtk_tree_model_get_path(
                    GTK_TREE_MODEL(s_store), &child);
                GtkTreePath *tp = s_filter_model
                    ? gtk_tree_model_filter_convert_child_path_to_path(
                          s_filter_model, sp)
                    : gtk_tree_path_copy(sp);
                if (tp) {
                    gtk_tree_view_expand_to_path(GTK_TREE_VIEW(s_tree), tp);
                    gtk_tree_view_set_cursor(GTK_TREE_VIEW(s_tree), tp,
                                             NULL, FALSE);
                    gtk_tree_path_free(tp);
                }
                gtk_tree_path_free(sp);
                done = TRUE;
            }
            g_free(path);
        } while (!done && gtk_tree_model_iter_next(
            GTK_TREE_MODEL(s_store), &child));
    } while (!done && gtk_tree_model_iter_next(
        GTK_TREE_MODEL(s_store), &parent));
}
/* GAP — the filter (macOS FolderTreePanel controlTextDidChange /
 * _itemVisibleUnderFilter, .mm:827-885): case-insensitive substring on
 * the NAME; a folder is visible when its own name matches or ANY
 * descendant's does; subtrees are eagerly loaded on first activation so
 * matches surface at any depth; the tree expands while filtering and
 * collapses back to the roots when cleared. */
static gboolean ws_name_matches(GtkTreeIter *sit) {
    char *name = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(s_store), sit, COL_NAME, &name, -1);
    gboolean hit = FALSE;
    if (name && *name) {
        char *low = g_ascii_strdown(name, -1);
        hit = strstr(low, s_filter_needle) != NULL;
        g_free(low);
    }
    g_free(name);
    return hit;
}

static gboolean ws_visible_under_filter(GtkTreeIter *sit) {
    char *path = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(s_store), sit, COL_PATH, &path, -1);
    gboolean dummy = (path && strcmp(path, DUMMY_PATH) == 0);
    g_free(path);
    if (dummy) return FALSE;
    if (ws_name_matches(sit)) return TRUE;
    GtkTreeIter child;
    if (gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store), &child, sit)) {
        do {
            if (ws_visible_under_filter(&child)) return TRUE;
        } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &child));
    }
    return FALSE;
}

static gboolean ws_filter_visible(GtkTreeModel *m, GtkTreeIter *sit,
                                  gpointer ud) {
    (void)m; (void)ud;
    if (!s_filter_needle) return TRUE;
    return ws_visible_under_filter(sit);
}

/* Eagerly load every unloaded directory under `sit` (deep). */
static void ws_ensure_loaded_deep(GtkTreeIter *sit) {
    if (has_only_dummy(sit)) {
        char *dir = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(s_store), sit, COL_PATH, &dir, -1);
        GtkTreeIter dummy;
        gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store), &dummy, sit);
        if (dir) { populate_dir(sit, dir); g_free(dir); }
        gtk_tree_store_remove(s_store, &dummy);
    }
    GtkTreeIter child;
    if (gtk_tree_model_iter_children(GTK_TREE_MODEL(s_store), &child, sit)) {
        do {
            gboolean is_dir = FALSE;
            gtk_tree_model_get(GTK_TREE_MODEL(s_store), &child,
                               COL_IS_DIR, &is_dir, -1);
            if (is_dir) ws_ensure_loaded_deep(&child);
        } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &child));
    }
}

static void workspace_on_filter_changed(GtkSearchEntry *e, gpointer ud) {
    (void)ud;
    const char *txt = gtk_entry_get_text(GTK_ENTRY(e));
    gboolean was_active = (s_filter_needle != NULL);
    g_free(s_filter_needle);
    s_filter_needle = (txt && *txt) ? g_ascii_strdown(txt, -1) : NULL;
    if (s_filter_needle) {
        GtkTreeIter root;
        if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &root)) {
            do { ws_ensure_loaded_deep(&root); }
            while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &root));
        }
    }
    if (s_filter_model)
        gtk_tree_model_filter_refilter(s_filter_model);
    if (s_tree && s_filter_needle)
        gtk_tree_view_expand_all(GTK_TREE_VIEW(s_tree));
    else if (s_tree && was_active)
        gtk_tree_view_collapse_all(GTK_TREE_VIEW(s_tree));
}

GtkWidget *workspace_init(GtkWidget *parent_window)
{
    s_window = parent_window;

    s_panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(s_panel, 220, -1);

    /* Q-align macOS folder_as_workspace_panel.png — filter entry + 4 toolbar
     * buttons (refresh, expand all, fold all, locate current file). The
     * Open Folder shortcut is reachable via right-click and File menu so
     * we replace the prior plain button with this richer toolbar. */
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_margin_start(toolbar, 4);
    gtk_widget_set_margin_end(toolbar, 4);
    gtk_widget_set_margin_top(toolbar, 4);

    s_filter_entry = gtk_search_entry_new();
#if GTK_CHECK_VERSION(4, 10, 0)
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(s_filter_entry),
                                   "Filter file/folder name…");
#else
    npp_search_entry_placeholder(s_filter_entry, "Filter file/folder name…");
#endif
    gtk_widget_set_hexpand(s_filter_entry, TRUE);
    g_signal_connect(s_filter_entry, "search-changed",
                     G_CALLBACK(workspace_on_filter_changed), NULL);
    npp_box_pack(GTK_BOX(toolbar), s_filter_entry, TRUE, 0);

    GtkWidget *refresh_btn = gtk_button_new_from_icon_name(
        "view-refresh-symbolic");
    GtkWidget *expand_btn  = gtk_button_new_from_icon_name(
        "pan-down-symbolic");
    GtkWidget *fold_btn    = gtk_button_new_from_icon_name(
        "pan-up-symbolic");
    GtkWidget *locate_btn  = gtk_button_new_from_icon_name(
        "find-location-symbolic");
    gtk_widget_set_tooltip_text(refresh_btn, i18n_translate("Refresh"));
    gtk_widget_set_tooltip_text(expand_btn,  i18n_translate("Expand all"));
    gtk_widget_set_tooltip_text(fold_btn,    i18n_translate("Fold all"));
    gtk_widget_set_tooltip_text(locate_btn,  i18n_translate("Locate current file"));
    gtk_button_set_has_frame(GTK_BUTTON(refresh_btn), FALSE);
    gtk_button_set_has_frame(GTK_BUTTON(expand_btn), FALSE);
    gtk_button_set_has_frame(GTK_BUTTON(fold_btn), FALSE);
    gtk_button_set_has_frame(GTK_BUTTON(locate_btn), FALSE);
    g_signal_connect(refresh_btn, "clicked",
                     G_CALLBACK(workspace_on_refresh_clicked), NULL);
    g_signal_connect(expand_btn,  "clicked",
                     G_CALLBACK(workspace_on_expand_all_clicked), NULL);
    g_signal_connect(fold_btn,    "clicked",
                     G_CALLBACK(workspace_on_fold_all_clicked), NULL);
    g_signal_connect(locate_btn,  "clicked",
                     G_CALLBACK(workspace_on_locate_clicked), NULL);
    npp_box_pack(GTK_BOX(toolbar), refresh_btn, FALSE, 0);
    npp_box_pack(GTK_BOX(toolbar), expand_btn, FALSE, 0);
    npp_box_pack(GTK_BOX(toolbar), fold_btn, FALSE, 0);
    npp_box_pack(GTK_BOX(toolbar), locate_btn, FALSE, 0);
    npp_box_pack(GTK_BOX(s_panel), toolbar, FALSE, 2);

    /* Current path label */
    s_path_lbl = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(s_path_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(s_path_lbl), PANGO_ELLIPSIZE_START);
    gtk_widget_set_margin_start(s_path_lbl, 6);
    gtk_widget_set_margin_end(s_path_lbl, 6);
    gtk_widget_set_margin_bottom(s_path_lbl, 2);
    npp_box_pack(GTK_BOX(s_panel), s_path_lbl, FALSE, 0);

    /* Suppress unused warning when on_open_folder_clicked stays for the
     * right-click context menu (will be wired in a future polish pass). */
    (void)on_open_folder_clicked;

    npp_box_pack(GTK_BOX(s_panel), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, 0);

    /* Tree model */
    s_store = gtk_tree_store_new(N_COLS,
                                 G_TYPE_STRING,   /* COL_NAME   */
                                 G_TYPE_STRING,   /* COL_PATH   */
                                 G_TYPE_BOOLEAN); /* COL_IS_DIR */

    /* Tree view */
    s_filter_model = GTK_TREE_MODEL_FILTER(
        gtk_tree_model_filter_new(GTK_TREE_MODEL(s_store), NULL));
    gtk_tree_model_filter_set_visible_func(s_filter_model,
                                           ws_filter_visible, NULL, NULL);
    s_tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(s_filter_model));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(s_tree), FALSE);
    /* The paned divider's enlarged grab zone overlays the panel's first
     * ~10 px; without clearance the ROOT rows' expander arrows sit inside
     * it and their clicks never reach the tree (the top-level folder
     * could not be collapsed). */
    gtk_widget_set_margin_start(s_tree, 10);
    gtk_tree_view_set_enable_tree_lines(GTK_TREE_VIEW(s_tree), FALSE);

    GtkTreeViewColumn *col = gtk_tree_view_column_new();

    GtkCellRenderer *icon_rend = gtk_cell_renderer_pixbuf_new();
    gtk_tree_view_column_pack_start(col, icon_rend, FALSE);
    gtk_tree_view_column_set_cell_data_func(col, icon_rend,
                                            render_icon, NULL, NULL);

    GtkCellRenderer *text_rend = gtk_cell_renderer_text_new();
    g_object_set(text_rend, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    gtk_tree_view_column_pack_start(col, text_rend, TRUE);
    gtk_tree_view_column_add_attribute(col, text_rend, "text", COL_NAME);

    gtk_tree_view_append_column(GTK_TREE_VIEW(s_tree), col);

    g_signal_connect(s_tree, "row-expanded",  G_CALLBACK(on_row_expanded),  NULL);
    g_signal_connect(s_tree, "row-collapsed", G_CALLBACK(ws_dbg_collapsed), NULL);
    if (g_getenv("NPP_WS_DEBUG")) {
        GtkGesture *dbg = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(dbg), GDK_BUTTON_PRIMARY);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(dbg),
                                                   GTK_PHASE_CAPTURE);
        g_signal_connect(dbg, "pressed", G_CALLBACK(ws_dbg_press), NULL);
        gtk_widget_add_controller(s_tree, GTK_EVENT_CONTROLLER(dbg));
    }
    g_signal_connect(s_tree, "test-collapse-row", G_CALLBACK(ws_dbg_test_collapse), NULL);
    g_signal_connect(s_tree, "test-expand-row", G_CALLBACK(ws_dbg_test_expand), NULL);
    g_signal_connect(s_tree, "row-activated",      G_CALLBACK(on_row_activated),     NULL);
    {
        GtkGesture *gc = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gc), GDK_BUTTON_SECONDARY);
        g_signal_connect(gc, "pressed", G_CALLBACK(on_tree_button_press), NULL);
        gtk_widget_add_controller(s_tree, GTK_EVENT_CONTROLLER(gc));
    }

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_AUTOMATIC,
                                   GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), s_tree);
    npp_box_pack(GTK_BOX(s_panel), scroll, TRUE, 0);

    gtk_widget_hide(s_panel);
    return s_panel;
}

/* GAP — persist the CURRENT root set whenever it changes from the
 * panel (Add Folder…, Remove, Remove All). File-menu adds already
 * synced in main.c; the panel paths silently didn't, so panel-added
 * folders vanished on restart. */
static void ws_sync_roots_to_prefs(void)
{
    gchar **roots = workspace_get_roots();
    int n = 0; while (roots && roots[n]) n++;
    prefs_workspace_roots_set((const char *const *)roots, n);
    g_strfreev(roots);
    prefs_save();
}

/* P10 — multi-root support. workspace_set_folder() now APPENDS a root
 * (preserving any existing roots). Use workspace_clear() to reset. */
void workspace_add_folder(const char *path)
{
    if (!s_store || !path) return;

    /* Avoid duplicates: scan existing top-level nodes. */
    GtkTreeIter it;
    if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &it)) {
        do {
            char *existing = NULL;
            gtk_tree_model_get(GTK_TREE_MODEL(s_store), &it, COL_PATH, &existing, -1);
            gboolean dup = (existing && strcmp(existing, path) == 0);
            g_free(existing);
            if (dup) return;
        } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &it));
    }

    /* Track most-recent root in s_root for the path label (informational). */
    g_free(s_root);
    s_root = g_strdup(path);
    if (s_path_lbl)
        gtk_label_set_text(GTK_LABEL(s_path_lbl), path);

    GtkTreeIter root;
    const char *basename = strrchr(path, '/');
    gtk_tree_store_append(s_store, &root, NULL);
    gtk_tree_store_set(s_store, &root,
                       COL_NAME,   basename ? basename + 1 : path,
                       COL_PATH,   path,
                       COL_IS_DIR, TRUE,
                       -1);
    populate_dir(&root, path);

    GtkTreePath *stp = gtk_tree_model_get_path(GTK_TREE_MODEL(s_store), &root);
    GtkTreePath *vtp = s_filter_model
        ? gtk_tree_model_filter_convert_child_path_to_path(s_filter_model, stp)
        : gtk_tree_path_copy(stp);
    if (vtp) {
        gtk_tree_view_expand_row(GTK_TREE_VIEW(s_tree), vtp, FALSE);
        gtk_tree_path_free(vtp);
    }
    gtk_tree_path_free(stp);
    ws_sync_roots_to_prefs();
}

void workspace_set_folder(const char *path) {
    /* Back-compat: existing callers expect this to swap in a fresh root.
     * We now ADD the folder rather than replace, matching macOS. */
    workspace_add_folder(path);
}

void workspace_clear(void) {
    if (!s_store) return;
    gtk_tree_store_clear(s_store);
    g_free(s_root); s_root = NULL;
    if (s_path_lbl) gtk_label_set_text(GTK_LABEL(s_path_lbl), "");
}

/* Re-read every workspace root from disk. Called after destructive
 * file-system operations from the context menu (Rename) so the tree
 * picks up the new names without the user having to toggle the panel. */
void workspace_refresh(void) {
    gchar **roots = workspace_get_roots();
    if (!roots) return;
    workspace_clear();
    for (gchar **p = roots; *p; p++) workspace_add_folder(*p);
    g_strfreev(roots);
}

/* Remove the root at the given path (if present). */
void workspace_remove_folder(const char *path) {
    if (!s_store || !path) return;
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &it)) return;
    do {
        char *existing = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(s_store), &it, COL_PATH, &existing, -1);
        gboolean match = (existing && strcmp(existing, path) == 0);
        g_free(existing);
        if (match) {
            gtk_tree_store_remove(s_store, &it);
            ws_sync_roots_to_prefs();
            return;
        }
    } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &it));
}

/* Enumerate current root paths. Caller MUST g_strfreev. */
gchar **workspace_get_roots(void) {
    if (!s_store) return g_new0(gchar *, 1);
    GPtrArray *arr = g_ptr_array_new();
    GtkTreeIter it;
    if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(s_store), &it)) {
        do {
            char *p = NULL;
            gtk_tree_model_get(GTK_TREE_MODEL(s_store), &it, COL_PATH, &p, -1);
            if (p) g_ptr_array_add(arr, p);
        } while (gtk_tree_model_iter_next(GTK_TREE_MODEL(s_store), &it));
    }
    g_ptr_array_add(arr, NULL);
    return (gchar **)g_ptr_array_free(arr, FALSE);
}

void workspace_set_visible(gboolean v)
{
    if (!s_panel) return;
    /* Toggle the panel_frame wrapper too — main.c hides it on launch
     * so the host strip is fully collapsed; without this, the inner
     * widget shows but its frame stays hidden. */
    GtkWidget *frame = gtk_widget_get_parent(s_panel);
    if (v) {
        if (frame) gtk_widget_show(frame);
        gtk_widget_show(s_panel);
    } else {
        if (frame) gtk_widget_hide(frame);
        gtk_widget_hide(s_panel);
    }
}

gboolean workspace_is_visible(void)
{
    if (!s_panel) return FALSE;
    return gtk_widget_get_visible(s_panel);
}
