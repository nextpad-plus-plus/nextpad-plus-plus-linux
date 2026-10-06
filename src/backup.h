#ifndef BACKUP_H
#define BACKUP_H

#include "editor.h"

/* Start the periodic backup timer (call once after editor_init). */
void backup_init(void);

/* Restart the timer with the current g_prefs interval (call when prefs change). */
void backup_restart_timer(void);

/* Remove the backup file for a document (call on clean save and on close). */
void backup_clean(NppDoc *doc);

/* Force-write a snapshot regardless of timer; updates doc->backup_filepath
 * so session.xml round-trips it for crash recovery. */
void backup_snapshot_now(NppDoc *doc);

/* GAP-116a (macOS 5e1c814) — non-destructive stale-backup quarantine.
 * backup_quarantine_stale(): sweep the DEFAULT backup dir at session
 * save; unreferenced files move to backup/.trash/<stamp>/ (7-day
 * age-out). Never touches a custom backup directory.
 * backup_quarantine_stale_at() is the dependency-free core (dir +
 * active-path set + injected `now`), exported for testing. */
void backup_quarantine_stale(void);
int  backup_quarantine_stale_at(const char *backup_dir,
                                GHashTable *active_paths, time_t now);

/* GH linux#19 (macOS dfabea0, #382) — backup files this process has SEEN:
 * restored or recovered at launch, or written by this run. The quarantine
 * only ever touches seen files; an unseen backup is the only copy of its
 * text (a crash left it behind before any manifest named it) and is left
 * in place for the next launch's recovery scan. Paths are compared in
 * canonical (symlink-resolved) form. */
void     backup_note_known(const char *path);
gboolean backup_is_known(const char *path);

/* TRUE when `name` (a bare filename) carries this app's backup-name
 * signature "<name>@yyyy-MM-dd_HHmmss[-N]". Recovery adopts only such
 * files, so foreign files in a user-chosen backup dir are never adopted
 * (and later deleted) as backups. */
gboolean backup_name_has_signature(const char *name);

#endif /* BACKUP_H */
