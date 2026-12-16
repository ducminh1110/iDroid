#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# tools/panel.py against the panel link of the device ANDROID_SERIAL names, forwarded to
# another local port than the one tools/panel.py uses (27042): for a second device beside
# the one that port belongs to. The app's system serves the link on TCP only with
# `--panel-port 27042` in its files/ikernel.args (otherwise on its private socket alone).
#   scripts/panel.sh shot out.png | tap X Y | swipe X0 Y0 X1 Y1 SECONDS | key home | wake | sleep S ...
#   PANEL_PORT  the local port (27142)
HERE=$(cd "$(dirname "$0")" && pwd)
PORT=${PANEL_PORT:-27142}
adb forward tcp:$PORT tcp:27042 > /dev/null
exec python3 -c '
import runpy, socket, sys
port, script = int(sys.argv[1]), sys.argv[2]
connect = socket.create_connection
socket.create_connection = lambda a, *k, **kw: connect((a[0], port), *k, **kw)
sys.argv = [script] + sys.argv[3:]
runpy.run_path(script, run_name="__main__")
' "$PORT" "$HERE/../tools/panel.py" "$@"
