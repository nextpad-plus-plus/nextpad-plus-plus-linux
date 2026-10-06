#ifndef SESSION_H
#define SESSION_H

#include <glib.h>
#include <time.h>

/* Serialise all open (saved) tabs to the machine-local session.xml.
 * Call before closing tabs so positions are still readable. */
void session_save(void);

/* Reopen tabs from the machine-local session.xml and restore scroll/caret.
 * Silently skips files that no longer exist on disk. */
void session_restore(void);
void session_restore_from(const char *path);
void session_set_disabled(gboolean d);

/* GAP-132 — the macOS sessionPersistenceEnabled seam: TRUE when the
 * AUTOMATIC exit-path session handling should run (pref ON and -nosession
 * absent). Gates the quit/close saves in main.c and the snapshot-vs-prompt
 * decision in editor_close_all_quit. Explicit saves (File ▸ Save Session…,
 * NPPM_SAVECURRENTSESSION & co) deliberately don't consult it. */
gboolean session_persistence_enabled(void);

/* Read the saved main-window frame from session.xml without opening any
 * tabs. Returns FALSE if no session file or no frame element. */
gboolean session_get_saved_geometry(int *width, int *height,
                                    int *x, int *y,
                                    gboolean *maximized);

/* Stash the main-window frame so the next session_save() writes it out.
 * Call from the delete-event handler BEFORE session_save() — at that
 * point the GTK toplevel is still alive and reports correct sizes. */
void session_stash_geometry(int width, int height, int x, int y,
                            gboolean maximized);

/* ── GH linux#19 (macOS dfabea0, #382) — crash recovery ────────────── */

/* Keep session.xml current between quits: called from the backup tick,
 * writes the session only when a fingerprint of the tabs changed since
 * the last write, so a crash loses at most one tick instead of every
 * tab opened since the last clean quit. No-op while quitting or when
 * session persistence is off. */
void session_manifest_sync(void);

/* Quit is underway: the quit path owns the final save — the periodic
 * sync must not race the teardown. */
void session_set_quitting(void);

/* After an unclean exit, reopen each backup in the backup dir that
 * carries our name signature, was written at/after `since`, and that
 * this process has not already restored, as a modified untitled
 * "<name> (recovered)" tab. Returns the number of tabs opened. */
int session_recover_orphans(time_t since);

#endif /* SESSION_H */
