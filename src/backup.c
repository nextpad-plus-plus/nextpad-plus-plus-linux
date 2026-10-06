/* backup.c — Periodic auto-backup for the Linux GTK3 port.
 *
 * Every g_prefs.backup_interval_secs seconds, any modified (unsaved) document
 * is written to a per-document file under <user data dir>/backup/.  On a
 * clean save or on tab close the backup file is removed.
 *
 * Naming (GAP-116, macOS ef67cac): "<basename>@<yyyy-MM-dd_HHmmss>" (or
 * "new_<N>@…" for untitled docs), claimed ONCE per document and cached in
 * doc->backup_filepath for the document's lifetime. While a file already
 * exists at the claimed path, "-2", "-3", … is appended AFTER the timestamp
 * (matching macOS, whose rename path splits on the last "@"). The old flat
 * "<basename>" scheme made same-named files in different directories share
 * one backup path deterministically — the second write silently replaced
 * the first buffer's only copy.
 *
 * The timer runs on the GLib main loop; no threading needed.
 */
#include "backup.h"
#include "session.h"
#include "paths.h"
#include "gtk_compat.h"
#include "branding.h"
#include "prefs.h"
#include "sci_c.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>          /* realpath / free */
#include <glib/gstdio.h>
#include <time.h>

static guint s_timer_id = 0;

/* ------------------------------------------------------------------ */
/* GH linux#19 (macOS dfabea0, #382) — the "seen backups" set           */
/* ------------------------------------------------------------------ */

/* Canonical form for set membership: session.xml can spell the backup
 * directory differently from a later listing (home reached through a
 * symlink). realpath() resolves symlinks when the file exists; fall
 * back to a lexical canonicalization for a path that is already gone. */
static gchar *backup_canonical(const char *path)
{
    char *rp = realpath(path, NULL);
    if (rp) {
        gchar *out = g_strdup(rp);
        free(rp);
        return out;
    }
    return g_canonicalize_filename(path, NULL);
}

static GHashTable *backup_known_set(void)
{
    static GHashTable *known;
    if (!known)
        known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    return known;
}

void backup_note_known(const char *path)
{
    if (!path || !*path) return;
    g_hash_table_add(backup_known_set(), backup_canonical(path));
}

gboolean backup_is_known(const char *path)
{
    if (!path || !*path) return FALSE;
    gchar *c = backup_canonical(path);
    gboolean known = g_hash_table_contains(backup_known_set(), c);
    g_free(c);
    return known;
}

gboolean backup_name_has_signature(const char *name)
{
    /* "<name>@yyyy-MM-dd_HHmmss[-N]" anchored at the end — matches the
     * claim scheme in backup_claim_path() (and macOS ef67cac). */
    static GRegex *rx;
    if (!rx)
        rx = g_regex_new("@\\d{4}-\\d{2}-\\d{2}_\\d{6}(-\\d+)?$", 0, 0, NULL);
    return name && g_regex_match(rx, name, 0, NULL);
}

/* ------------------------------------------------------------------ */
/* Path helper                                                         */
/* ------------------------------------------------------------------ */

static char *backup_doc_leaf(NppDoc *doc)
{
    if (doc->filepath)
        return g_path_get_basename(doc->filepath);
    return g_strdup_printf("new_%d", doc->new_index);
}

/* Claim the document's unique backup path, or return the one already
 * claimed. The claim is cached in doc->backup_filepath (round-tripped by
 * session.xml) and released by backup_clean(), so a doc keeps one stable
 * backup file until it saves/closes; the probe-loop is race-free because
 * every caller runs serially on the main loop and the write completes
 * before the next doc is considered (same argument as macOS ef67cac). */
static const char *backup_claim_path(NppDoc *doc)
{
    if (doc->backup_filepath && doc->backup_filepath[0])
        return doc->backup_filepath;

    char *leaf = backup_doc_leaf(doc);
    GDateTime *now = g_date_time_new_now_local();
    char *stamp = g_date_time_format(now, "%Y-%m-%d_%H%M%S");
    g_date_time_unref(now);

    gchar *dir  = npp_backup_dir();
    gchar *path = g_strdup_printf("%s/%s@%s", dir, leaf, stamp);
    for (unsigned n = 2; g_file_test(path, G_FILE_TEST_EXISTS); n++) {
        g_free(path);
        path = g_strdup_printf("%s/%s@%s-%u", dir, leaf, stamp, n);
    }
    g_free(dir);
    g_free(stamp);
    g_free(leaf);

    g_free(doc->backup_filepath);
    doc->backup_filepath = path;
    return doc->backup_filepath;
}

/* The pre-GAP-116 flat path ("backup/<basename>", no timestamp). Used
 * ONLY by the quarantine active-set builder so a backup written by an
 * older build is not swept out from under a still-open document before
 * its first re-claim. */
static char *backup_legacy_flat_path(NppDoc *doc)
{
    char *leaf = backup_doc_leaf(doc);
    gchar *dir = npp_backup_dir();
    char *path = g_strdup_printf("%s/%s", dir, leaf);
    g_free(dir);
    g_free(leaf);
    return path;
}

/* ------------------------------------------------------------------ */
/* Write one backup                                                    */
/* ------------------------------------------------------------------ */

static void backup_write(NppDoc *doc)
{
    sptr_t len = scintilla_send_message(SCINTILLA(doc->sci), SCI_GETLENGTH, 0, 0);
    gchar *buf = g_new(gchar, len + 1);
    scintilla_send_message(SCINTILLA(doc->sci), SCI_GETTEXT,
                           (uptr_t)(len + 1), (sptr_t)buf);

    const char *path = backup_claim_path(doc);

    GError *err = NULL;
    if (g_file_set_contents(path, buf, len, &err)) {
        backup_note_known(path);          /* written by this run (GH #19) */
    } else {
        /* GAP-177 (macOS 865ba06 _claimBackupFor:) — the failure may be
         * local to the claimed NAME (a directory squatting it, a stale
         * unwritable file): release the claim, claim a fresh name and
         * retry once. If that fails too, re-point the doc at the previous
         * file so session.xml keeps naming the last GOOD snapshot rather
         * than an empty claim. */
        gchar *previous = g_strdup(path);
        g_warning("backup: cannot write %s: %s — retrying under a fresh name",
                  path, err->message);
        g_clear_error(&err);
        g_free(doc->backup_filepath);
        doc->backup_filepath = NULL;
        const char *retry = backup_claim_path(doc);
        if (g_file_set_contents(retry, buf, len, &err)) {
            backup_note_known(retry);
            g_free(previous);                 /* current text captured */
        } else {
            g_warning("backup: retry %s failed too: %s — %s", retry,
                      err->message,
                      g_file_test(previous, G_FILE_TEST_EXISTS)
                        ? "the session will restore the older snapshot"
                        : "no earlier backup exists; unsaved changes are "
                          "not protected");
            g_clear_error(&err);
            g_free(doc->backup_filepath);
            doc->backup_filepath = previous;  /* keep naming the good file */
        }
    }
    g_free(buf);
}

/* ------------------------------------------------------------------ */
/* Timer callback                                                      */
/* ------------------------------------------------------------------ */

static gboolean backup_tick(gpointer data)
{
    (void)data;
    if (g_prefs.backup_enabled) {
        /* All notebooks — a modified tab moved to a split view must be
         * backed up too (same blind spot as macOS issue #162). */
        GPtrArray *docs = editor_all_docs();
        for (guint i = 0; i < docs->len; i++) {
            NppDoc *doc = g_ptr_array_index(docs, i);
            if (doc->modified)
                backup_write(doc);
        }
        g_ptr_array_free(docs, TRUE);
    }
    /* GH #19 (macOS dfabea0) — keep session.xml current between quits,
     * right after the content snapshots above, so a crash loses at most
     * one tick. Runs even with backups disabled: the manifest also names
     * the SAVED files that should reopen. Fingerprint-gated inside. */
    session_manifest_sync();
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void backup_init(void)
{
    /* Ensure the backup directory exists (honours the custom path). */
    gchar *dir = npp_backup_dir();
    g_free(dir);

    int interval = g_prefs.backup_interval_secs;
    if (interval < 1) interval = 60;
    s_timer_id = g_timeout_add_seconds((guint)interval, backup_tick, NULL);
}

void backup_restart_timer(void)
{
    if (s_timer_id) {
        g_source_remove(s_timer_id);
        s_timer_id = 0;
    }
    /* GH #19 — the timer always runs: backup_tick gates the content
     * snapshots on backup_enabled itself, and the session-manifest sync
     * it also drives must keep running with backups off. */
    int interval = g_prefs.backup_interval_secs;
    if (interval < 1) interval = 60;
    s_timer_id = g_timeout_add_seconds((guint)interval, backup_tick, NULL);
}

/* Remove the document's claimed backup and release the claim, so the
 * next dirty write claims a fresh name from the CURRENT basename (this
 * is what heals Save-As: the old-name claim is cleaned on the save, and
 * later backups claim under the new name). A doc that never claimed has
 * nothing on disk — the old flat-path removal here used to delete files
 * that could belong to a same-named sibling or an orphaned recovery
 * copy (GAP-116). */
void backup_clean(NppDoc *doc)
{
    if (!doc || !doc->backup_filepath || !doc->backup_filepath[0]) return;
    g_remove(doc->backup_filepath);  /* silent if file does not exist */
    g_free(doc->backup_filepath);
    doc->backup_filepath = NULL;
}

/* Force-write a snapshot regardless of timer. Called by editor.c on
 * close-all-quit so the backup persists into the next launch. The claim
 * lands on NppDoc->backup_filepath so session.xml round-trips it. */
void backup_snapshot_now(NppDoc *doc)
{
    if (!doc || !doc->sci) return;
    backup_write(doc);   /* claims doc->backup_filepath on first write */
}

/* ------------------------------------------------------------------ */
/* GAP-116a — non-destructive stale-backup quarantine                  */
/* (macOS 5e1c814, NppBackupPrune.mm — semantics mirrored exactly)     */
/* ------------------------------------------------------------------ */

/* Days a quarantined run is kept in .trash before it is aged out. */
#define BACKUP_TRASH_RETENTION_DAYS 7
#define BACKUP_TRASH_DIR            ".trash"

/* Recursive delete, symlink-safe: a symlink inside .trash is unlinked
 * (never followed), so a planted link can not make the age-out reach
 * outside the quarantine. */
static void backup_rm_rf(const char *path)
{
    if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) &&
        g_file_test(path, G_FILE_TEST_IS_DIR)) {
        GDir *d = g_dir_open(path, 0, NULL);
        if (d) {
            const char *n;
            while ((n = g_dir_read_name(d))) {
                gchar *child = g_build_filename(path, n, NULL);
                backup_rm_rf(child);
                g_free(child);
            }
            g_dir_close(d);
        }
        g_rmdir(path);
    } else {
        g_remove(path);
    }
}

/* Parse a run-folder stamp ("yyyymmdd-HHMMSS", written by us in local
 * time) back to a time_t. Returns (time_t)-1 when the name is not a
 * full, exact stamp — extra characters mean "not our folder". */
static time_t backup_trash_stamp_parse(const char *name)
{
    int Y, M, D, h, m, sec;
    char extra;
    if (sscanf(name, "%4d%2d%2d-%2d%2d%2d%c",
               &Y, &M, &D, &h, &m, &sec, &extra) != 6)
        return (time_t)-1;
    if (strlen(name) != 15) return (time_t)-1;
    struct tm tm = {0};
    tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
    tm.tm_hour = h;        tm.tm_min = m;     tm.tm_sec  = sec;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

/* Age out quarantine folders older than the retention window. Age comes
 * from the folder's stamp name; if that does not parse (user-created
 * folder?), fall back to the filesystem mtime (Linux has no portable
 * creation date — macOS used birth time here); if neither is available,
 * never delete. */
static void backup_trash_age_prune(const char *trash_dir, time_t now)
{
    GDir *d = g_dir_open(trash_dir, 0, NULL);
    if (!d) return;
    const double retention = BACKUP_TRASH_RETENTION_DAYS * 86400.0;
    const char *run;
    while ((run = g_dir_read_name(d))) {
        gchar *full = g_build_filename(trash_dir, run, NULL);
        if (!g_file_test(full, G_FILE_TEST_IS_DIR) ||
            g_file_test(full, G_FILE_TEST_IS_SYMLINK)) {
            g_free(full);
            continue;
        }
        time_t born = backup_trash_stamp_parse(run);
        if (born == (time_t)-1) {
            GStatBuf st;
            if (g_stat(full, &st) == 0) born = st.st_mtime;
        }
        if (born != (time_t)-1 && difftime(now, born) > retention)
            backup_rm_rf(full);
        g_free(full);
    }
    g_dir_close(d);
}

/* Core sweep, dependency-free for testability (macOS injects `now` the
 * same way): every plain file in backup_dir NOT present in active_paths
 * is MOVED to backup_dir/.trash/<yyyymmdd-HHMMSS>/ — never deleted.
 * Skipped entirely: dot-entries (.trash itself, stray dotfiles),
 * subdirectories, and symlinks. Returns the number of files
 * quarantined; on failure to create the quarantine folder NOTHING is
 * touched (leave-in-place beats destroy). */
int backup_quarantine_stale_at(const char *backup_dir,
                               GHashTable *active_paths, time_t now)
{
    if (!backup_dir || !*backup_dir ||
        !g_file_test(backup_dir, G_FILE_TEST_IS_DIR))
        return 0;

    gchar *trash_dir = g_build_filename(backup_dir, BACKUP_TRASH_DIR, NULL);
    char stamp[16];
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv);
    gchar *run_dir = g_build_filename(trash_dir, stamp, NULL);

    int quarantined = 0;
    GDir *d = g_dir_open(backup_dir, 0, NULL);
    if (d) {
        const char *name;
        while ((name = g_dir_read_name(d))) {
            if (name[0] == '.') continue;              /* .trash, dotfiles */
            gchar *full = g_build_filename(backup_dir, name, NULL);
            if (g_file_test(full, G_FILE_TEST_IS_DIR) ||
                g_file_test(full, G_FILE_TEST_IS_SYMLINK) ||
                (active_paths &&
                 g_hash_table_contains(active_paths, full))) {
                g_free(full);
                continue;
            }
            /* Lazily create this run's folder on the first move; if that
             * fails and it does not exist, quarantining is impossible —
             * leave every file in place. */
            if (quarantined == 0 &&
                g_mkdir_with_parents(run_dir, 0700) != 0 &&
                !g_file_test(run_dir, G_FILE_TEST_IS_DIR)) {
                g_free(full);
                g_dir_close(d);
                g_free(run_dir); g_free(trash_dir);
                return 0;
            }
            gchar *dest = g_build_filename(run_dir, name, NULL);
            for (unsigned i = 2; g_file_test(dest, G_FILE_TEST_EXISTS); i++) {
                g_free(dest);
                gchar *suffixed = g_strdup_printf("%s-%u", name, i);
                dest = g_build_filename(run_dir, suffixed, NULL);
                g_free(suffixed);
            }
            if (g_rename(full, dest) == 0) {
                quarantined++;
            } else {
                g_warning("backup: could not quarantine stale backup %s",
                          name);
            }
            g_free(dest);
            g_free(full);
        }
        g_dir_close(d);
    }

    if (g_file_test(trash_dir, G_FILE_TEST_IS_DIR))
        backup_trash_age_prune(trash_dir, now);

    g_free(run_dir);
    g_free(trash_dir);
    return quarantined;
}

/* Session-save entry point. Builds the active set from every open doc
 * (its computed backup path + any recorded backup_filepath) and sweeps
 * the DEFAULT backup dir only — a user-chosen custom backup directory
 * is never swept at all: it may hold files that were never ours (the
 * macOS issue #215 custom-dir wipe). */
void backup_quarantine_stale(void)
{
    gchar *dir = npp_backup_dir();

    /* Only the default dir is ever swept (macOS compares against the
     * local-config "backup" subpath the same way). */
    gchar *local = npp_local_dir();
    gchar *dflt  = g_build_filename(local, "backup", NULL);
    g_free(local);
    gboolean is_default = (strcmp(dir, dflt) == 0);
    g_free(dflt);
    if (!is_default) {
        g_free(dir);
        return;
    }

    GHashTable *active = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    GPtrArray *docs = editor_all_docs();
    for (guint i = 0; i < docs->len; i++) {
        NppDoc *doc = g_ptr_array_index(docs, i);
        /* The claimed path (GAP-116 stamped scheme), plus the legacy
         * flat path so a pre-upgrade backup of a still-open doc is not
         * swept before its first re-claim. */
        if (doc->backup_filepath && doc->backup_filepath[0])
            g_hash_table_add(active, g_strdup(doc->backup_filepath));
        g_hash_table_add(active, backup_legacy_flat_path(doc));
    }
    g_ptr_array_free(docs, TRUE);

    /* GH linux#19 (macOS dfabea0, #382) — see-before-touch gate: only
     * files this process restored, recovered or wrote are candidates. A
     * backup in the directory that nobody in this process has seen was
     * never shown to the user — typically a tab created after the last
     * manifest write in a run that then crashed. Quarantining it would
     * hide it from the next launch's unclean-exit recovery, so it is
     * protected (added to the active set). Exception: an unseen file
     * WITHOUT our name signature that is older than 30 days is left
     * unprotected — crash-orphaned g_file_set_contents temp files and
     * other ancient junk age into the quarantine instead of piling up
     * forever (recovery would never adopt them anyway). */
    {
        const time_t now = time(NULL);
        GDir *bd = g_dir_open(dir, 0, NULL);
        if (bd) {
            const char *name;
            while ((name = g_dir_read_name(bd))) {
                if (name[0] == '.') continue;
                gchar *full = g_build_filename(dir, name, NULL);
                if (!g_file_test(full, G_FILE_TEST_IS_DIR) &&
                    !g_file_test(full, G_FILE_TEST_IS_SYMLINK) &&
                    !backup_is_known(full) &&
                    !g_hash_table_contains(active, full)) {
                    gboolean protect = TRUE;
                    if (!backup_name_has_signature(name)) {
                        GStatBuf st;
                        if (g_stat(full, &st) == 0 &&
                            difftime(now, st.st_mtime) > 30.0 * 86400.0)
                            protect = FALSE;
                    }
                    if (protect) {
                        g_hash_table_add(active, full);
                        full = NULL;          /* ownership moved */
                    }
                }
                g_free(full);
            }
            g_dir_close(bd);
        }
    }

    int n = backup_quarantine_stale_at(dir, active, time(NULL));
    if (n > 0)
        g_message("session: quarantined %d stale backup file(s) to "
                  "backup/" BACKUP_TRASH_DIR, n);

    g_hash_table_destroy(active);
    g_free(dir);
}
