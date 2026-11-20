#!/bin/bash
# IdProbe ctest checker (npplnx-8pu.10).
#   check.sh <scenario> <app-binary> <probe-so>
# Scenarios assert the CURRENT layout + the 8pu.4-.9 fixes; the .12/.13
# layout moves update the expectations here together with
# src/npp_scintilla_ids.h. Exit 77 = skip (missing prerequisites).
set -u
here=$(cd "$(dirname "$0")" && pwd)
SCEN=$1; APP=$2; PROBE=$3
command -v xvfb-run >/dev/null || { echo "SKIP: no xvfb-run"; exit 77; }
OUT=$(mktemp /tmp/idprobe-ctest-XXXXXX.out)
trap 'rm -f "$OUT" "$OUT.applog"' EXIT

fails=0
expect() { # expect <key> <value>
  local got
  got=$(grep "^$1=" "$OUT" | head -1 | cut -d= -f2)
  if [ "$got" = "$2" ]; then echo "ok   $1=$got"
  else echo "FAIL $1: expected $2, got '${got:-<missing>}'"; fails=$((fails+1)); fi
}

case $SCEN in
solo)
  "$here/run-idprobe.sh" solo "$OUT" "$APP" "$PROBE" || { echo "runner failed"; exit 1; }
  expect bookmarkid 20
  # Allocators: first grants + Windows refusal semantics (8pu.7); pools
  # are the Windows layout since 8pu.12/.13 (markers 1-14, indicators 9-20)
  expect alloc.marker1.base 1
  expect alloc.marker1.symbol 0       # plugin slot: no host symbol defined
  expect alloc.ind1.base 9
  expect alloc.ind1.style 0           # 8pu.6: first slot carries no stale styling
  expect alloc.ind.walk9 19           # pool 9..20: walk stays inside it
  expect alloc.ind.count0.rc 0
  expect alloc.ind.count0.base -999   # INDICATOR refusal leaves *lParam untouched
  expect alloc.ind.countneg.rc 0
  expect alloc.ind.afterneg.base 20   # no pool rewind after refused negative
  expect alloc.cmd.100000.rc 0
  expect alloc.cmd.100000.base 0      # CMDID refusal zeroes *lParam
  # 8pu.15 span allocator: 9-20 full -> 27 -> 44.. ; contiguous within
  # one span; hard refusal when all three are drained
  expect alloc.span.spare.base 27
  expect alloc.span.ext.base 44
  expect alloc.span.big20.rc 0
  expect alloc.span.rest19.base 45
  expect alloc.span.exhausted.rc 0
  # 8pu.14 ceiling 63 (patch 0022) + the 0021 guard at the new max
  expect ceiling.style63 6
  expect ceiling.fill50.at1 1
  expect ceiling.cur63 63
  expect ceiling.cur64.still63 63
  # Host layout anchors (Windows parity)
  expect indic.9.style 0              # 8pu.6
  expect indic.8.fore 13395456        # links on 8 (0xCC6600 BGR), was 19
  expect indic.29.style 7             # smart highlight ROUNDBOX on 29, was 8
  expect indic.30.style 1             # spell squiggle on its final slot (8pu.4)
  expect marker.15.symbol 26          # git gutter SC_MARK_FULLRECT on 15, was 2
  expect marker.25.symbol 13          # fold-end symbol intact on 25
  expect l2.smart.ind8.at.second.word 0
  expect l2.smart.ind29.at.second.word 1
  # Change history reality: synthesized marks invisible to MARKERNEXT
  expect ch.markernext.mask01 -1
  expect ch.markernext.mask2124 -1
  expect ch.markerget.line0 8388608   # bit 23 = SC_MARKNUM_HISTORY_MODIFIED
  ;;
ch)
  "$here/run-idprobe.sh" ch "$OUT" "$APP" "$PROBE" || { echo "runner failed"; exit 1; }
  expect ch2.markerget.l2 8388608     # only the edited line is marked
  expect ch2.markerget.l0 0
  expect ch2.caret.line.after.next 2  # 8pu.5: menu finds the host change
  expect ch2.markerget.line2.after.clear 0
  expect ch2.markerget.line4.after.clear 3  # plugin markers 0/1 survive clear
  ;;
fleet)
  [ -d /home/ubuntu/.local/share/nextpad++/plugins/CSVLint ] && \
  [ -d /home/ubuntu/.local/share/nextpad++/plugins/AnalysePlugin ] || {
    echo "SKIP: fleet plugins not installed"; exit 77; }
  F1=$(mktemp /tmp/idprobe-f1-XXXXXX.txt); F2=$(mktemp /tmp/idprobe-f2-XXXXXX.txt)
  printf 'alpha,beta\n1,2\n' > "$F1"; printf 'second\n' > "$F2"
  IDPROBE_EXTRA_PLUGINS="AnalysePlugin CSVLint" IDPROBE_FILE2=$F2 \
  IDPROBE_ARGS="$F1" "$here/run-idprobe.sh" fleet "$OUT" "$APP" "$PROBE" \
    || { echo "runner failed"; rm -f "$F1" "$F2"; exit 1; }
  rm -f "$F1" "$F2"
  # FLIPPED at 8pu.12/.13 + the Phase-1 adaptive releases: AnalysePlugin
  # allocates inside 1-14 (fold margin intact), CSVLint 1.0.3 multiplexes
  # on ONE allocated indicator and leaves host indicators alone across
  # buffer round-trips. This flip is the point of the test.
  expect fleet.nextmarker.base 2      # AnalysePlugin took 1; fold untouched
  expect marker.25.symbol 13          # fold-end symbol NOT redefined any more
  expect fleet.nextind.base 10        # CSVLint's mux slot took 9
  expect l5.before.ind22 1
  expect l5.after.ind22 1             # user marks SURVIVE the round-trip
  expect l5.after.ind28 1
  expect l5.after.ind31 1
  ;;
font)
  # npplnx-y2m.2 — stylestore_resolve_font at the SCI boundary (macOS
  # 0f19c61 installedEditorFont). Needs the model face installed.
  fc-list 2>/dev/null | grep -qi "DejaVu Sans Mono" || {
    echo "SKIP: DejaVu Sans Mono not installed"; exit 77; }
  "$here/run-idprobe.sh" font "$OUT" "$APP" "$PROBE" || { echo "runner failed"; exit 1; }
  expect font.default "DejaVu Sans Mono"   # Consolas (uninstalled) resolved
  expect size.default 14                   # explicit sizes respected
  expect font.linenumber "Sans"            # deliberate proportional kept
  expect size.linenumber 12
  expect font.bracelight "DejaVu Sans Mono" # installed name passes through
  ;;
*) echo "unknown scenario $SCEN"; exit 1 ;;
esac

echo "$SCEN: $fails failure(s)"
exit $((fails > 0))
