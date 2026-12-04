/* instance_router.h — open files in the Nextpad++ window used last.
 *
 * Notepad++ on Windows hands a file opened from outside (Explorer, WinSCP,
 * the command line) to the instance whose window was active most recently.
 * Here a plain launch goes to the primary instance (the one owning the
 * application id) through GApplication, and -multiInst instances run
 * unregistered, so they could never receive a file.
 *
 * With the router:
 *   - every -multiInst instance owns a session-bus name and accepts
 *     OpenFiles(paths, activation_token) on it;
 *   - whenever a Nextpad++ window becomes active, its instance records
 *     itself in $XDG_RUNTIME_DIR/nextpad++/last-active;
 *   - a plain launch with files (no option flags) reads that record and,
 *     when it names a live -multiInst instance, hands the files to it and
 *     exits; otherwise the usual GApplication route to the primary applies.
 * The activation token the launch received (XDG_ACTIVATION_TOKEN) is passed
 * along, so the receiving window comes to the front.
 */
#ifndef NPP_INSTANCE_ROUTER_H
#define NPP_INSTANCE_ROUTER_H

#include <gio/gio.h>

/* Opens `files` in this instance; `token` (may be empty) is the activation
 * token to present the window with. */
typedef void (*InstrouterOpenFn)(GFile **files, int n_files, const char *token);

/* In a running instance (from "startup"). `primary`: this instance owns the
 * application id (it receives plain launches through GApplication). */
void instrouter_start(gboolean primary, InstrouterOpenFn open_fn);
/* The instance's window became active: it is now the one files go to. */
void instrouter_note_active(void);
/* At exit: forget this instance if it is the recorded one. */
void instrouter_stop(void);

/* In a launch, before GApplication runs: `files` are the file arguments
 * left after option parsing. Returns TRUE if they were handed to the
 * last-active -multiInst instance (the launch is done); FALSE to continue
 * the usual way. */
gboolean instrouter_forward(int n_files, char **files);

#endif
