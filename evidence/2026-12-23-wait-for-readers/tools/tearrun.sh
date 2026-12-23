#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 defcom5-rockchip
# tearrun.sh LABEL SECONDS CLIP [VAR=VALUE ...] -- [mpv options ...]      (run as root on the board)
# Plays CLIP full screen in the desktop session of user plaid (its environment taken from plasmashell, minus
# PWD/OLDPWD), waits 8 s, counts torn pictures on screen with tearread.py for SECONDS, asks mpv for its drop
# counters, quits mpv. VAR=VALUE pairs go into mpv's environment (LIBVA_DRIVERS_PATH, RKVA_*, RK_VAAPI_LOG).
# Results: $D/runs/LABEL.{txt,samples,mpvlog}. Changes no setting; leaves nothing running.
set -u
D=/dev/shm/flick; R=$D/runs; mkdir -p $R; chmod 777 $R
L=$1; T=$2; CLIP=$3; shift 3
EXTRA=(); while [ $# -gt 0 ] && [ "$1" != "--" ]; do EXTRA+=("$1"); shift; done; [ "${1:-}" = "--" ] && shift
pid=$(pgrep -u plaid -x plasmashell | head -1); [ -n "$pid" ] || { echo "$L: no desktop session"; exit 1; }
ENVV=(); while IFS= read -r -d "" kv; do case $kv in PWD=*|OLDPWD=*) ;; *) ENVV+=("$kv");; esac; done < /proc/$pid/environ
[ -r /etc/environment.d/60-rockchip-vaapi.conf ] && while IFS= read -r kv; do case $kv in [A-Z]*=*) ENVV+=("$kv");; esac; done < /etc/environment.d/60-rockchip-vaapi.conf
SOCK=$D/$L.sock; rm -f $SOCK $R/$L.mpvlog
cd $D
runuser -u plaid -- env -i "${ENVV[@]}" "${EXTRA[@]}" mpv --fs --loop-file=inf --osc=no --osd-level=0 --no-input-default-bindings \
	--input-ipc-server=$SOCK --log-file=$R/$L.mpvlog "$@" "$CLIP" >/dev/null 2>&1 &
MP=$!
sleep 8
python3 $D/tearread.py "$T" "$L" $R/$L.samples > $R/$L.txt 2>&1
python3 - "$SOCK" >> $R/$L.txt 2>&1 <<'PY'
import socket, sys, json
s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(sys.argv[1])
f = s.makefile("rw")
vals = {}
for i, p in enumerate(["frame-drop-count", "decoder-frame-drop-count", "hwdec-current", "current-vo", "estimated-vf-fps", "video-params/pixelformat", "video-params/gamma"]):
    f.write(json.dumps({"command": ["get_property", p], "request_id": i}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if r.get("request_id") == i: vals[p] = r.get("data", r.get("error")); break
print("   mpv: " + ", ".join(f"{k} {v}" for k, v in vals.items()))
f.write(json.dumps({"command": ["quit"]}) + "\n"); f.flush()
PY
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $MP 2>/dev/null || break; sleep 0.5; done
kill $MP 2>/dev/null; wait $MP 2>/dev/null
echo "   env: ${EXTRA[*]:-none}; mpv args: $*; profile: $(grep -c 'Applying auto profile: pidesktop-kde' $R/$L.mpvlog) x pidesktop-kde" >> $R/$L.txt
rm -f $SOCK
cat $R/$L.txt
