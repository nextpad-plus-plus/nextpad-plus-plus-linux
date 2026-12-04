/* instance_router.c — open files in the Nextpad++ window used last.
 * See instance_router.h. */
#include "instance_router.h"

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define ROUTER_PATH  "/org/nextpad/NextpadPP/Instance"
#define ROUTER_IFACE "org.nextpad.NextpadPP.Instance"
/* The record's content for the primary instance: plain launches already
 * reach it through GApplication. */
#define RECORD_PRIMARY "primary"

static const char kIntrospection[] =
    "<node>"
    "  <interface name='" ROUTER_IFACE "'>"
    "    <method name='OpenFiles'>"
    "      <arg type='as' name='paths' direction='in'/>"
    "      <arg type='s' name='activation_token' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static gchar *g_self;               /* this instance's record content */
static guint g_owner_id;
static InstrouterOpenFn g_open_fn;

static gboolean debug(void) { return g_getenv("NPP_CLI_DEBUG") != NULL; }

static gchar *record_path(void)
{
    return g_build_filename(g_get_user_runtime_dir(), "nextpad++", "last-active", NULL);
}

/* --- receiving side ------------------------------------------------- */
static void on_method_call(GDBusConnection *conn, const gchar *sender,
                           const gchar *path, const gchar *iface,
                           const gchar *method, GVariant *params,
                           GDBusMethodInvocation *inv, gpointer ud)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)ud;
    if (g_strcmp0(method, "OpenFiles") != 0) {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s", method);
        return;
    }
    GVariantIter *it = NULL;
    const gchar *token = NULL;
    g_variant_get(params, "(as&s)", &it, &token);
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    const gchar *p;
    while (g_variant_iter_next(it, "&s", &p))
        if (p[0] == '/') g_ptr_array_add(files, g_file_new_for_path(p));
    g_variant_iter_free(it);
    if (debug()) g_message("router: OpenFiles n=%u token=%s", files->len, token[0] ? "yes" : "no");
    if (files->len > 0 && g_open_fn)
        g_open_fn((GFile **)files->pdata, (int)files->len, token);
    g_ptr_array_unref(files);
    g_dbus_method_invocation_return_value(inv, NULL);
}

static const GDBusInterfaceVTable kVTable = { on_method_call, NULL, NULL, { 0 } };

static void on_bus_acquired(GDBusConnection *conn, const gchar *name, gpointer ud)
{
    (void)name; (void)ud;
    GError *err = NULL;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(kIntrospection, &err);
    if (!info) { g_warning("router: %s", err->message); g_clear_error(&err); return; }
    if (!g_dbus_connection_register_object(conn, ROUTER_PATH, info->interfaces[0],
                                           &kVTable, NULL, NULL, &err)) {
        g_warning("router: cannot export %s: %s", ROUTER_PATH, err->message);
        g_clear_error(&err);
    }
    g_dbus_node_info_unref(info);
}

void instrouter_start(gboolean primary, InstrouterOpenFn open_fn)
{
    g_open_fn = open_fn;
    if (primary) { g_self = g_strdup(RECORD_PRIMARY); return; }
    /* Bus names may not start an element with a digit: "p<pid>". */
    g_self = g_strdup_printf("org.nextpad.NextpadPP.Instance.p%d", (int)getpid());
    g_owner_id = g_bus_own_name(G_BUS_TYPE_SESSION, g_self,
                                G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                                on_bus_acquired, NULL, NULL, NULL, NULL);
    if (debug()) g_message("router: instance %s", g_self);
}

void instrouter_note_active(void)
{
    if (!g_self) return;
    gchar *path = record_path();
    gchar *cur = NULL;
    g_file_get_contents(path, &cur, NULL, NULL);
    if (g_strcmp0(g_strstrip(cur ? cur : (cur = g_strdup(""))), g_self) != 0) {
        gchar *dir = g_path_get_dirname(path);
        g_mkdir_with_parents(dir, 0700);
        gchar *content = g_strconcat(g_self, "\n", NULL);
        g_file_set_contents(path, content, -1, NULL);   /* atomic: temp + rename */
        if (debug()) g_message("router: last active = %s", g_self);
        g_free(content);
        g_free(dir);
    }
    g_free(cur);
    g_free(path);
}

void instrouter_stop(void)
{
    if (!g_self) return;
    gchar *path = record_path();
    gchar *cur = NULL;
    if (g_file_get_contents(path, &cur, NULL, NULL) &&
        g_strcmp0(g_strstrip(cur), g_self) == 0)
        g_unlink(path);
    g_free(cur);
    g_free(path);
    if (g_owner_id) g_bus_unown_name(g_owner_id);
    g_owner_id = 0;
}

/* --- launching side ------------------------------------------------- */
/* The activation token this launch was started with. GTK takes
 * XDG_ACTIVATION_TOKEN / DESKTOP_STARTUP_ID out of the environment before
 * main() runs (so children do not inherit it), but the environment the
 * process was started with is still in /proc/self/environ. */
static gchar *launch_token(void)
{
    gchar *env = NULL;
    gsize len = 0;
    gchar *found = NULL;
    if (!g_file_get_contents("/proc/self/environ", &env, &len, NULL)) return NULL;
    static const char *const names[] = { "XDG_ACTIVATION_TOKEN=", "DESKTOP_STARTUP_ID=" };
    for (size_t n = 0; n < G_N_ELEMENTS(names) && !found; n++)
        for (gsize i = 0; i < len; i += strlen(env + i) + 1)
            if (g_str_has_prefix(env + i, names[n]) && env[i + strlen(names[n])]) {
                found = g_strdup(env + i + strlen(names[n]));
                break;
            }
    g_free(env);
    return found;
}

gboolean instrouter_forward(int n_files, char **files)
{
    if (n_files <= 0) return FALSE;
    gchar *path = record_path();
    gchar *target = NULL;
    gboolean ok = FALSE;
    if (!g_file_get_contents(path, &target, NULL, NULL)) goto out;
    g_strstrip(target);
    /* The primary (or nothing usable) was used last: GApplication's route. */
    if (!g_str_has_prefix(target, "org.nextpad.NextpadPP.Instance.p") ||
        !g_dbus_is_name(target)) goto out;

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    for (int i = 0; i < n_files; i++) {
        GFile *f = g_file_new_for_commandline_arg(files[i]);
        gchar *p = g_file_get_path(f);   /* absolute; resolves relative args and file:// URIs */
        g_object_unref(f);
        if (!p) {                        /* not a local file: leave it to the usual route */
            g_variant_builder_clear(&b);
            goto out;
        }
        g_variant_builder_add(&b, "s", p);
        g_free(p);
    }
    gchar *token = launch_token();

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) {
        g_variant_builder_clear(&b);
        if (debug()) g_message("router: no session bus: %s", err->message);
        g_clear_error(&err);
        goto out;
    }
    GVariant *ret = g_dbus_connection_call_sync(conn, target, ROUTER_PATH, ROUTER_IFACE,
        "OpenFiles", g_variant_new("(ass)", &b, token ? token : ""), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, &err);
    g_free(token);
    if (ret) {
        ok = TRUE;
        g_variant_unref(ret);
        if (debug()) g_message("router: handed %d file(s) to %s (token: %s)", n_files, target, token && *token ? "yes" : "no");
    } else {
        /* The recorded instance has gone: forget it, use the usual route. */
        if (debug()) g_message("router: %s unavailable (%s)", target, err->message);
        if (g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
            g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
            g_unlink(path);
        g_clear_error(&err);
    }
    g_object_unref(conn);
out:
    g_free(target);
    g_free(path);
    return ok;
}
