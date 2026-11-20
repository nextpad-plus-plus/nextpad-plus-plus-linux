/*
 * npp_scintilla_ids.h — central registry of every Scintilla marker and
 * indicator number the host owns, plus the ranges the NPPM allocators
 * hand to plugins (npplnx-8pu.9; macOS model: NppScintillaIDs.h).
 *
 * This header describes the LAYOUT THAT SHIPS TODAY. It is the single
 * place the npplnx-8pu.12 (indicators) and .13 (markers) moves will
 * edit when the Windows/macOS layout lands; every consumer aliases its
 * local name to a registry name, so the moves become value edits here.
 *
 * Marker map (0-31, Scintilla MARKER_MAX = 31):
 *    0-1     unclaimed; ComparePlus hard-codes {0,1,5..18} by Windows
 *            convention (plugin markers move to 1-14 in .13)
 *    2-4     git gutter added / modified / deleted (margin 3 — its
 *            margin mask is the Phase-1 LAYOUT PROBE, decision D2:
 *            plugins detect old-vs-new layout via SCI_GETMARGINMASKN(3);
 *            do NOT touch the gutter setup ahead of the .13 move)
 *   18-19    hide-lines end / begin arrows (Windows MARK_HIDELINES*)
 *   20       bookmark (= NPPM_GETBOOKMARKID)
 *   21-24    Scintilla change history (SC_MARKNUM_HISTORY_*)
 *   25-31    Scintilla fold markers (SC_MARKNUM_FOLDER*)
 *   25..30   NPPM_ALLOCATEMARKER pool — KNOWN DEFECT, overlaps the fold
 *            markers (runtime-confirmed: AnalysePlugin redefines the
 *            fold-end symbol); moves to [1,15) in .13, lockstep with a
 *            ComparePlus release.
 *
 * Indicator map (0-43 today; INDICATOR_MAX becomes 63 with patch 0022):
 *    0-7     reserved for lexers (INDIC_CONTAINER = 8)
 *    8       smart highlight (moves to 29 in .12)
 *    9..29   NPPM_ALLOCATEINDICATOR pool — KNOWN DEFECT, spans the
 *            host-owned 19 and 21-25/28 below (shrinks to [9,21) in
 *            .12, + spare 27 + 44-63 in .15)
 *   19       clickable links (moves to 8 in .12, Windows URL_INDIC)
 *   21-25    mark styles 1-5, style 1 = 21 — REVERSED vs Windows/macOS
 *            (becomes styles 5-1 = 21..25 in .12)
 *   28       incremental search (Windows parity, stays)
 *   30       spell check (Windows/macOS slot, final — 8pu.4)
 *   31       Find "Mark" results (Windows parity, stays)
 *   32-43    Scintilla IME + change-history indicators (do not touch)
 *
 * Plugin command IDs: FuncItem statics [10000,11000) assigned at load;
 * NPPM_ALLOCATECMDID hands out [11000,13000). Windows enforcement
 * semantics (8pu.7); bases are FROZEN — macros persist plugin cmdIDs in
 * shortcuts.xml.
 */
#ifndef NPP_SCINTILLA_IDS_H
#define NPP_SCINTILLA_IDS_H

#include "sci_messages.h"   /* SC_MARKNUM_*, INDIC_CONTAINER, INDICATOR_MAX */

/* ── Host markers ─────────────────────────────────────────────────── */
#define NPP_MARKER_GIT_ADDED        2
#define NPP_MARKER_GIT_MODIFIED     3
#define NPP_MARKER_GIT_DELETED      4
#define NPP_MARKER_HIDELINES_END    18
#define NPP_MARKER_HIDELINES_BEGIN  19
#define NPP_MARKER_BOOKMARK         20
/* change history 21-24 and fold 25-31 are Scintilla's own SC_MARKNUM_* */

/* ── Host indicators ──────────────────────────────────────────────── */
#define NPP_INDIC_SMART_HIGHLIGHT   8
#define NPP_INDIC_LINK              19
#define NPP_INDIC_MARK_BASE         21   /* styles 1-5 = 21..25 */
#define NPP_INDIC_MARK_COUNT        5
#define NPP_INDIC_INC_SEARCH        28
#define NPP_INDIC_SPELL             30
#define NPP_INDIC_FIND_MARK         31

/* ── Plugin ranges: [first, limit) ────────────────────────────────── */
#define NPP_PLUGIN_MARKER_FIRST     25
#define NPP_PLUGIN_MARKER_LIMIT     31
#define NPP_PLUGIN_INDIC_FIRST      (INDIC_CONTAINER + 1)   /* 9 */
#define NPP_PLUGIN_INDIC_LIMIT      NPP_INDIC_SPELL         /* 30 */

/* ── Plugin command IDs ───────────────────────────────────────────── */
#define NPP_PLUGIN_CMDID_FIRST          10000
#define NPP_PLUGIN_CMDID_LIMIT          11000
#define NPP_PLUGIN_DYNCMDID_FIRST       11000
#define NPP_PLUGIN_DYNCMDID_LIMIT       13000

/* ── Compile-time invariants ──────────────────────────────────────── */
/* The Scintilla constants this layout leans on must be what we think. */
_Static_assert(SC_MARKNUM_HISTORY_REVERTED_TO_ORIGIN == 21 &&
               SC_MARKNUM_HISTORY_SAVED == 22 &&
               SC_MARKNUM_HISTORY_MODIFIED == 23 &&
               SC_MARKNUM_HISTORY_REVERTED_TO_MODIFIED == 24,
               "Scintilla change-history markers moved");
_Static_assert(SC_MARKNUM_FOLDEREND == 25 && SC_MARKNUM_FOLDER == 30 &&
               SC_MARKNUM_FOLDEROPEN == 31,
               "Scintilla fold markers moved");
_Static_assert(INDIC_CONTAINER == 8, "INDIC_CONTAINER moved");

/* Host markers stay clear of change-history (21-24); the plugin marker
 * pool overlapping fold 25-31 is the DOCUMENTED defect .13 removes —
 * asserted here so the fix must update this header. */
_Static_assert(NPP_MARKER_BOOKMARK < 21 && NPP_MARKER_HIDELINES_BEGIN < 21 &&
               NPP_MARKER_GIT_DELETED < 21,
               "host marker collides with Scintilla change-history markers");
_Static_assert(NPP_PLUGIN_MARKER_FIRST == SC_MARKNUM_FOLDEREND,
               "update this assert (and the map above) with the .13 move");

/* Indicators: smart highlight sits below the pool, spell/find-mark above
 * it; links and mark styles INSIDE the pool are the documented .12
 * defect. IME/history 32+ must stay out of reach of the pool. */
_Static_assert(NPP_INDIC_SMART_HIGHLIGHT < NPP_PLUGIN_INDIC_FIRST,
               "smart highlight fell into the plugin indicator pool");
_Static_assert(NPP_INDIC_SPELL >= NPP_PLUGIN_INDIC_LIMIT &&
               NPP_INDIC_FIND_MARK >= NPP_PLUGIN_INDIC_LIMIT,
               "spell/find-mark fell into the plugin indicator pool");
_Static_assert(NPP_PLUGIN_INDIC_LIMIT <= 32,
               "plugin indicator pool reaches Scintilla IME/history indicators");
_Static_assert(NPP_INDIC_MARK_BASE + NPP_INDIC_MARK_COUNT - 1 < 32 &&
               NPP_INDIC_FIND_MARK < 32,
               "host indicator reaches Scintilla IME/history indicators");

/* Command IDs: the static range must stop below the dynamic base. */
_Static_assert(NPP_PLUGIN_CMDID_LIMIT <= NPP_PLUGIN_DYNCMDID_FIRST,
               "plugin cmdID ranges overlap");

#endif /* NPP_SCINTILLA_IDS_H */
