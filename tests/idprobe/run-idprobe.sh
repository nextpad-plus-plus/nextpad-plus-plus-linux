#!/bin/bash
# IdProbe scenario runner (npplnx-8pu.10).
#   run-idprobe.sh <mode> <out-file> [app-binary] [probe-so]
# mode: solo | fleet | ch   (see IdProbe.c header)
# Env: IDPROBE_EXTRA_PLUGINS (fleet: names copied from the real user
#      fleet), IDPROBE_FILE2, IDPROBE_ARGS (extra app argv).
# Isolated mktemp HOME; REAL session bus (dbus-run-session stalls 13-25s
# on portals and the app dies before plugins load — 8pu.1 lesson).
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
MODE=$1
OUT=$(realpath -m "$2"); rm -f "$OUT"
APP=${3:-$root/build/Nextpad++}
PROBE=${4:-$root/tests/idprobe/IdProbe.so}
TMPHOME=$(mktemp -d)
mkdir -p "$TMPHOME/.local/share/nextpad++/plugins/IdProbe"
cp "$PROBE" "$TMPHOME/.local/share/nextpad++/plugins/IdProbe/IdProbe.so"
if [ "$MODE" = font ]; then
  # npplnx-y2m.2 — a user theme naming an uninstalled face (Consolas), a
  # deliberate proportional one (Sans) and an installed monospace; the
  # config preset activates it.
  mkdir -p "$TMPHOME/.local/share/nextpad++/themes"
  cat > "$TMPHOME/.local/share/nextpad++/themes/FontProbe.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8" ?>
<NotepadPlus>
    <GlobalStyles>
        <WidgetStyle name="Default Style" styleID="32" fgColor="000000" bgColor="FFFFFF" fontName="Consolas" fontStyle="0" fontSize="14" />
        <WidgetStyle name="Line number margin" styleID="33" fgColor="808080" bgColor="E4E4E4" fontName="Sans" fontStyle="0" fontSize="12" />
        <WidgetStyle name="Brace highlight style" styleID="34" fgColor="FF8000" bgColor="FFFFFF" fontName="DejaVu Sans Mono" fontStyle="1" fontSize="13" />
    </GlobalStyles>
</NotepadPlus>
EOF
  cat > "$TMPHOME/.local/share/nextpad++/config.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8" ?>
<NotepadPlus>
    <GUIConfigs>
        <GUIConfig name="DarkMode" enable="no" darkModeAuto="no" theme="FontProbe" />
    </GUIConfigs>
</NotepadPlus>
EOF
fi
if [ "${IDPROBE_EXTRA_PLUGINS:-}" ]; then
  for p in $IDPROBE_EXTRA_PLUGINS; do
    cp -r "/home/ubuntu/.local/share/nextpad++/plugins/$p" \
          "$TMPHOME/.local/share/nextpad++/plugins/" 2>/dev/null || true
  done
fi
unset WAYLAND_DISPLAY
HOME=$TMPHOME GDK_BACKEND=x11 GTK_A11Y=none \
IDPROBE_MODE=$MODE IDPROBE_OUT=$OUT IDPROBE_FILE2=${IDPROBE_FILE2:-} \
xvfb-run -a bash -c "
  cd '$root'
  '$APP' ${IDPROBE_ARGS:-} > '${OUT}.applog' 2>&1 &
  P=\$!
  if [ '$MODE' = ch ]; then
    for i in \$(seq 1 40); do grep -q 'caret.line.before' '$OUT' 2>/dev/null && break; sleep 1; done
    sleep 1
    gapplication action org.nextpad.NextpadPP change-next
    for i in \$(seq 1 15); do grep -q 'after.next' '$OUT' 2>/dev/null && break; sleep 1; done
    sleep 1
    gapplication action org.nextpad.NextpadPP change-clear
    for i in \$(seq 1 15); do grep -q 'after.clear' '$OUT' 2>/dev/null && break; sleep 1; done
    sleep 1
  else
    for i in \$(seq 1 40); do [ -s '$OUT' ] && sleep 4 && break; sleep 1; done
  fi
  kill \$P 2>/dev/null; sleep 1; kill -9 \$P 2>/dev/null
"
rm -rf "$TMPHOME"
[ -s "$OUT" ]
