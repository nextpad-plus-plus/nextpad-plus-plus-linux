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
 * Marker map (0-31, Scintilla MARKER_MAX = 31) — Windows/macOS layout
 * (npplnx-8pu.13, macOS 29450d4):
 *    0       unclaimed (ComparePlus's fallback block starts here)
 *    1-14    plugins (NPPM_ALLOCATEMARKER), Windows MARKER_PLUGINS
 *   15-17    git gutter added / modified / deleted (moved from 2/3/4 —
 *            the margin-3 mask flip IS the plugin-visible layout probe,
 *            decision D2; ComparePlus's 16th marker overlaps 15 only
 *            while a compare is live, D4)
 *   18-19    hide-lines end / begin arrows (Windows MARK_HIDELINES*)
 *   20       bookmark (= NPPM_GETBOOKMARKID)
 *   21-24    Scintilla change history (SC_MARKNUM_HISTORY_*)
 *   25-31    Scintilla fold markers (SC_MARKNUM_FOLDER*)
 *
 * Indicator map (0-43 today; INDICATOR_MAX becomes 63 with patch 0022)
 * — Windows/macOS layout (npplnx-8pu.12, macOS 73247f5):
 *    0-7     reserved for lexers (INDIC_CONTAINER = 8)
 *    8       clickable links (Windows URL_INDIC; moved from 19)
 *    9-20    plugins (NPPM_ALLOCATEINDICATOR), same as Windows
 *            (+ spare 27 and 44-63 with the .15 span allocator)
 *   21-25    mark styles 5-1: style 1 = 25 .. style 5 = 21 (Windows
 *            SCE_UNIVERSAL_FOUND_STYLE_EXT1..5; was REVERSED on Linux)
 *   26       reserved: git diff line highlight (macOS slot; Linux git
 *            gutter is marker-only today)
 *   28       incremental search (Windows parity, unchanged)
 *   29       smart highlight (moved from 8)
 *   30       spell check (8pu.4)
 *   31       Find "Mark" results (Windows parity, unchanged)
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
#define NPP_MARKER_GIT_ADDED        15
#define NPP_MARKER_GIT_MODIFIED     16
#define NPP_MARKER_GIT_DELETED      17
#define NPP_MARKER_HIDELINES_END    18
#define NPP_MARKER_HIDELINES_BEGIN  19
#define NPP_MARKER_BOOKMARK         20
/* change history 21-24 and fold 25-31 are Scintilla's own SC_MARKNUM_* */

/* ── Host indicators ──────────────────────────────────────────────── */
#define NPP_INDIC_SMART_HIGHLIGHT   29
#define NPP_INDIC_LINK              8
#define NPP_INDIC_MARK_COUNT        5
/* Style k (0-based 0..4) -> indicator 25..21 (Windows EXT1..5 order). */
#define NPP_INDIC_MARK_STYLE(k)     (25 - (k))
#define NPP_INDIC_INC_SEARCH        28
#define NPP_INDIC_SPELL             30
#define NPP_INDIC_FIND_MARK         31

/* ── Plugin ranges: [first, limit) ────────────────────────────────── */
#define NPP_PLUGIN_MARKER_FIRST     1
#define NPP_PLUGIN_MARKER_LIMIT     15
#define NPP_PLUGIN_INDIC_FIRST      (INDIC_CONTAINER + 1)   /* 9 */
#define NPP_PLUGIN_INDIC_LIMIT      21   /* 9..20, Windows parity */
/* Overflow spans, tried in order once 9-20 is full (npplnx-8pu.15 =
 * macOS 50392a0): 27 is Windows's unused tag-match slot; 44-63 exist
 * only on this fork (vendored-Scintilla patch 0022 raises
 * INDICATOR_MAX to 63). Low numbers go first so typical plugins keep
 * slots SCI_INDICATORALLONFOR's 32-bit mask can report and that draw
 * UNDER the host's 21-31. */
#define NPP_PLUGIN_INDIC_SPARE      27
#define NPP_PLUGIN_INDIC_EXT_FIRST  44
#define NPP_PLUGIN_INDIC_EXT_LIMIT  64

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

/* Final-layout invariants (macOS NppScintillaIDs.h equivalents). */
_Static_assert(NPP_MARKER_GIT_ADDED    >= NPP_PLUGIN_MARKER_LIMIT &&
               NPP_MARKER_GIT_DELETED  >= NPP_PLUGIN_MARKER_LIMIT &&
               NPP_MARKER_HIDELINES_END >= NPP_PLUGIN_MARKER_LIMIT &&
               NPP_MARKER_BOOKMARK     >= NPP_PLUGIN_MARKER_LIMIT,
               "host marker inside the plugin marker range");
_Static_assert(NPP_PLUGIN_MARKER_FIRST >= 1 &&
               NPP_PLUGIN_MARKER_LIMIT <= SC_MARKNUM_HISTORY_REVERTED_TO_ORIGIN,
               "plugin markers reach change-history/fold markers");
_Static_assert(NPP_MARKER_BOOKMARK < SC_MARKNUM_HISTORY_REVERTED_TO_ORIGIN &&
               NPP_MARKER_HIDELINES_BEGIN < SC_MARKNUM_HISTORY_REVERTED_TO_ORIGIN &&
               NPP_MARKER_GIT_DELETED < SC_MARKNUM_HISTORY_REVERTED_TO_ORIGIN,
               "host marker collides with Scintilla change-history markers");
_Static_assert(NPP_INDIC_LINK < NPP_PLUGIN_INDIC_FIRST,
               "links indicator fell into the plugin pool");
_Static_assert(NPP_INDIC_MARK_STYLE(NPP_INDIC_MARK_COUNT - 1) >= NPP_PLUGIN_INDIC_LIMIT &&
               NPP_INDIC_INC_SEARCH  >= NPP_PLUGIN_INDIC_LIMIT &&
               NPP_INDIC_SMART_HIGHLIGHT >= NPP_PLUGIN_INDIC_LIMIT &&
               NPP_INDIC_SPELL       >= NPP_PLUGIN_INDIC_LIMIT &&
               NPP_INDIC_FIND_MARK   >= NPP_PLUGIN_INDIC_LIMIT,
               "host indicator inside the plugin indicator pool");
_Static_assert(INDICATOR_MAX == 63,
               "sci_messages.h predates patch 0022 (indicator ceiling 63)");
_Static_assert(NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_MARK_STYLE(0) &&
               NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_MARK_STYLE(4) &&
               NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_INC_SEARCH &&
               NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_SMART_HIGHLIGHT &&
               NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_SPELL &&
               NPP_PLUGIN_INDIC_SPARE != NPP_INDIC_FIND_MARK &&
               NPP_PLUGIN_INDIC_SPARE > INDIC_CONTAINER &&
               NPP_PLUGIN_INDIC_SPARE < 32,
               "the spare plugin indicator slot must be a free user slot");
_Static_assert(NPP_PLUGIN_INDIC_EXT_FIRST >= 44 &&
               NPP_PLUGIN_INDIC_EXT_LIMIT <= INDICATOR_MAX + 1,
               "the extended span must sit above Scintilla IME/history (32-43) "
               "and within patch 0022's ceiling");
_Static_assert(NPP_PLUGIN_INDIC_FIRST > INDIC_CONTAINER &&
               NPP_PLUGIN_INDIC_LIMIT <= 32 &&
               NPP_INDIC_MARK_STYLE(0) < 32 && NPP_INDIC_FIND_MARK < 32,
               "indicator reaches lexer (0-8) or Scintilla IME/history (32+) slots");
/* Command IDs: the static range must stop below the dynamic base. */
_Static_assert(NPP_PLUGIN_CMDID_LIMIT <= NPP_PLUGIN_DYNCMDID_FIRST,
               "plugin cmdID ranges overlap");

#endif /* NPP_SCINTILLA_IDS_H */
