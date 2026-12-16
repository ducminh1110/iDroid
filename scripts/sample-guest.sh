#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Waits until guest program NAME uses more than TICKS CPU ticks, then samples it for 3 s
# with simpleperf (cpu-clock) and prints the hottest file offsets.
#   sh sample-guest.sh NAME [TICKS] [WAIT_SECONDS]
name=$1; ticks=${2:-500}; wait=${3:-120}
cd /data/local/tmp/idroid || exit 1
i=0
while [ $i -lt $wait ]; do
  line=$(sh guest-ps.sh | grep " $name " | head -1)
  if [ -n "$line" ]; then
    cpu=$(echo "$line" | cut -d" " -f4)
    if [ "$cpu" -gt "$ticks" ]; then
      p=$(echo "$line" | cut -d" " -f1)
      echo "sampling $line"
      su 0 simpleperf record -e cpu-clock --call-graph fp -p "$p" --duration 3 -o /data/local/tmp/perf.data >/dev/null 2>&1
      su 0 simpleperf report -i /data/local/tmp/perf.data -g caller --sort dso,vaddr_in_file 2>/dev/null | head -60
      exit 0
    fi
  fi
  sleep 2; i=$((i + 2))
done
echo "no $name above $ticks ticks"
