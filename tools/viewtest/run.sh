#!/bin/bash
# viewtest with the fix off, counting only, and on; the last lines are what Glidepath's log says
cd "$(dirname "$0")/out" || exit 1
cp ../../../dist/winmm.dll .
for m in 0 2 1 ${EXTRA}; do
  rm -f glidepath.log glidepath_safemode.txt
  printf '[Fix]\r\nDirectStreamViews = %s\r\n[Advanced]\r\nLoadD3D12Early = 0\r\n[Diagnostics]\r\nLogging = 2\r\nSpikeMs = %s\r\n[Overlay]\r\nOverlay = 0\r\n' $m ${SPIKE:-10} > glidepath.ini
  echo "== DirectStreamViews = $m"; ./viewtest.exe ${1:-1000} ${2:-300} $3; echo "exit $?"
  grep -a 'STREAM VIEWS\|DirectStreamViews' glidepath.log
done
