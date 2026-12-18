#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run the native-probe battery on the Intel root and print one result line per program.
# Usage: run-battery.sh [ROOT]   (or ROOT=/path run-battery.sh)
# PROBE overrides the native-probe binary path; BATTERY_LOGDIR overrides the log directory.
set -u
here=$(cd "$(dirname "$0")" && pwd)
PROBE=${PROBE:-$here/native-probe}
if [ $# -ge 1 ]; then
    ROOT=$1
else
    ROOT=${ROOT:-}
fi
if [ -z "$ROOT" ]; then
    d=$here
    while [ "$d" != "/" ]; do
        if [ -d "$d/firmware-root-intel/root" ]; then ROOT=$d/firmware-root-intel/root; break; fi
        d=$(dirname "$d")
    done
fi
if [ -z "$ROOT" ] || [ ! -d "$ROOT" ]; then
    echo "ROOT not found" >&2; exit 2
fi
if [ ! -x "$PROBE" ]; then
    echo "probe binary not found: $PROBE" >&2; exit 2
fi
LOGDIR=${BATTERY_LOGDIR:-./battery-logs.$$}
mkdir -p "$LOGDIR"
DYLD=$ROOT/usr/lib/dyld

# program|arg1|arg2|... (empty arg fields allowed)
PROGRAMS=(
    "/bin/echo|a|b"
    "/bin/pwd"
    "/usr/bin/true"
    "/usr/bin/false"
    "/bin/ls|/"
    "/bin/cat|/etc/hosts"
    "/usr/bin/uname|-a"
    "/usr/bin/env"
    "/bin/hostname"
    "/usr/bin/id"
    "/bin/date"
    "/usr/bin/wc|/etc/hosts"
    "/usr/bin/basename|/a/b"
    "/bin/sh|-c|echo hi"
    "/bin/zsh|-c|echo hi"
)

for spec in "${PROGRAMS[@]}"; do
    IFS='|' read -r -a parts <<< "$spec"
    prog=${parts[0]}
    gargs=("${parts[@]:1}")
    hostprog=$ROOT$prog
    argdisp=""
    for a in "${gargs[@]}"; do argdisp+="$a "; done
    if [ ! -e "$hostprog" ]; then
        printf 'prog=%s args="%s" result=MISSING traps=0 wall=0.00s\n' "$prog" "${argdisp% }"
        continue
    fi
    if [ ! -s "$hostprog" ]; then
        printf 'prog=%s args="%s" result=NOT_A_PROGRAM(0-byte) traps=0 wall=0.00s\n' "$prog" "${argdisp% }"
        continue
    fi
    safe=$(printf '%s' "$prog" | tr '/ ' '__')
    log="$LOGDIR/$safe.log"
    t0=$(date +%s.%N)
    (
        ulimit -v 8000000
        if [ ${#gargs[@]} -gt 0 ]; then
            timeout -s KILL 20 "$PROBE" "$DYLD" "$hostprog" -- "${gargs[@]}" > "$log" 2>&1
        else
            timeout -s KILL 20 "$PROBE" "$DYLD" "$hostprog" > "$log" 2>&1
        fi
    )
    rc=$?
    t1=$(date +%s.%N)
    wall=$(awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%.2f", b - a }')
    traps=$(sed -n 's/^trapped calls recorded: //p' "$log" | tail -1)
    reason=$(sed -n 's/^STOP REASON: //p' "$log" | tail -1)
    if [ -n "$reason" ]; then
        result=$reason
    elif [ "$rc" -eq 137 ] || [ "$rc" -eq 124 ]; then
        result="KILLED_EXTERNAL(rc=$rc)"
    else
        result="NO_STOP_REASON(rc=$rc)"
    fi
    printf 'prog=%s args="%s" result="%s" traps=%s wall=%ss\n' \
        "$prog" "${argdisp% }" "$result" "${traps:-?}" "$wall"
done
