#!/bin/bash
# $1 = mode (solo|fleet), $2 = output file, extra env via IDPROBE_*
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$(realpath -m "$2"); rm -f "$OUT"
TMPHOME=$(mktemp -d)
mkdir -p $TMPHOME/.local/share/nextpad++/plugins/IdProbe
cp $root/tests/idprobe/IdProbe.so $TMPHOME/.local/share/nextpad++/plugins/IdProbe/
if [ "${IDPROBE_EXTRA_PLUGINS:-}" ]; then
  for p in $IDPROBE_EXTRA_PLUGINS; do
    cp -r /home/ubuntu/.local/share/nextpad++/plugins/$p $TMPHOME/.local/share/nextpad++/plugins/
  done
fi
unset WAYLAND_DISPLAY
HOME=$TMPHOME GDK_BACKEND=x11 GTK_A11Y=none \
IDPROBE_MODE=$1 IDPROBE_OUT=$OUT IDPROBE_FILE2=${IDPROBE_FILE2:-} \
xvfb-run -a bash -c "
  cd $root
  ./build/Nextpad++ ${IDPROBE_ARGS:-} > ${OUT}.applog 2>&1 &
  P=\$!
  for i in \$(seq 1 40); do [ -s $OUT ] && sleep 4 && break; sleep 1; done
  kill \$P 2>/dev/null; sleep 1; kill -9 \$P 2>/dev/null
"
rm -rf $TMPHOME
