/*
 * sci_c.h — C-safe access to Scintilla's full API surface.
 *
 * `sci_messages.h` is an extracted slice of Scintilla.h (lines 1–1488 — the
 * pure-C portion before the C++ `<vector>` block). It defines:
 *   - all `SCI_*`, `SC_*`, `SCN_*`, `SCMOD_*`, `SCK_*`, `SCFIND_*` constants
 *     (~1,200 entries — full plugin-compatible surface),
 *   - `uptr_t`, `sptr_t`, `Sci_Position`, `Sci_PositionU`, `Sci_PositionCR`,
 *   - the `struct SCNotification` and friends.
 *
 * The Scintilla *widget* API (the type, the constructor, the message entry
 * point) is provided by `sci_backend.h` — the single backend-adapter header.
 * App code uses only the classic names it exposes; see that file.
 *
 * If Scintilla upstream updates Scintilla.h, regenerate via:
 *   sed -n '1,1488p' scintilla/include/Scintilla.h > src/sci_messages.h
 *   echo "" >> src/sci_messages.h
 *   echo "#endif" >> src/sci_messages.h
 */
#ifndef SCI_C_H
#define SCI_C_H

#ifdef NPP_TUI
#include "gtk_compat.h"   /* headless seam: GtkWidget is an opaque void */
#else
#include <gtk/gtk.h>
#endif
#include "sci_messages.h"
#include "sci_backend.h"

/* ────────────────────────────────────────────────────────────────────────
 * Compatibility aliases.
 *
 * A handful of .c files reference informal constant names that don't match
 * upstream Scintilla.h exactly. Provide aliases so they compile unchanged.
 * ──────────────────────────────────────────────────────────────────────── */

/* `SCI_SETMARGINTYPE(N)` etc. — official Scintilla appends N to the per-margin
 * variants. The app sources dropped the N. Alias both. */
#ifndef SCI_SETMARGINTYPE
#define SCI_SETMARGINTYPE        SCI_SETMARGINTYPEN
#endif
#ifndef SCI_SETMARGINSENSITIVE
#define SCI_SETMARGINSENSITIVE   SCI_SETMARGINSENSITIVEN
#endif

/* `SCWS_*` vs `SC_WS_*` — Scintilla uses SCWS_, the app wrote SC_WS_. */
#ifndef SC_WS_INVISIBLE
#define SC_WS_INVISIBLE          SCWS_INVISIBLE
#endif
#ifndef SC_WS_VISIBLEALWAYS
#define SC_WS_VISIBLEALWAYS      SCWS_VISIBLEALWAYS
#endif
#ifndef SC_WS_VISIBLEAFTERINDENT
#define SC_WS_VISIBLEAFTERINDENT SCWS_VISIBLEAFTERINDENT
#endif

/* `SCI_MARKERPREV` — app shorthand for `SCI_MARKERPREVIOUS`. */
#ifndef SCI_MARKERPREV
#define SCI_MARKERPREV           SCI_MARKERPREVIOUS
#endif

#include "npp_scintilla_ids.h"   /* npplnx-8pu.9 — central ID registry */

/* Bookmark marker slot. */
#ifndef SC_MARKNUM_BOOKMARK
/* 24 belongs to native change history (SC_MARKNUM_HISTORY_REVERTED_TO_
 * MODIFIED) since GAP-42 — bookmarks on 24 rendered as the history
 * marker's dark-cyan FULLRECT. Modern N++ uses 20 for the same reason. */
#define SC_MARKNUM_BOOKMARK      NPP_MARKER_BOOKMARK
/* GAP-155 — hide-lines boundary markers, same numbers as macOS
 * (EditorView.mm kHideLinesBeginMarker/kHideLinesEndMarker). */
#define SC_MARKNUM_HIDELINES_BEGIN NPP_MARKER_HIDELINES_BEGIN /* green â¶ on line BEFORE hidden range */
#define SC_MARKNUM_HIDELINES_END   NPP_MARKER_HIDELINES_END /* green â on line AFTER hidden range */
#endif

/* `Sci_TextRangeFull` is declared as `struct Sci_TextRangeFull` in
 * sci_messages.h; provide the bare-name typedef the app uses. */
typedef struct Sci_TextRangeFull Sci_TextRangeFull;

#endif /* SCI_C_H */
