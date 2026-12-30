#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# ab_test.sh <directory on the NVMe> [seconds] [pairs] - load the module and
# compare recover=N with recover=Y under the same reads. Needs root. The module
# is unloaded at the end, nothing is installed.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:?directory on the NVMe}
seconds=${2:-60}
pairs=${3:-3}
par=/sys/module/nvme_irq_guard/parameters
[[ $EUID == 0 ]] || { echo "run as root" >&2; exit 1; }
[[ -f $here/nvme_irq_guard.ko && -x $here/tools/read_stall ]] || { echo "run make and make tools first" >&2; exit 1; }
[[ ! -d $par ]] || { echo "the module is already loaded" >&2; exit 1; }
# The kernel log is a ring: count what is newer than a time stamp, not the total.
uptime_now() { cut -d' ' -f1 /proc/uptime; }
since() { dmesg | awk -v t="$1" -F'[][]' '$2 + 0 >= t' | grep -cE "$2" || true; }
polled='completion polled'
bad='nvme.*(aborting|reset controller|I/O error)|nvme_irq_guard.*(does not|no vector)|BUG:|Oops|Call trace'
stuck() { tr ',' '\n' <$par/stuck | awk '{s += $1} END {print s + 0}'; }
unload() { [[ ! -d $par ]] || rmmod nvme_irq_guard; }

sync
insmod "$here/nvme_irq_guard.ko" recover=N
trap unload EXIT
dmesg | grep nvme_irq_guard | tail -n 1
start=$(uptime_now)
printf '%-8s %-8s %-8s %-8s %s\n' recover stuck woken polled reads
for ((i = 0; i < pairs; i++)); do
  for on in N Y; do
    echo $on >$par/recover
    s0=$(stuck) w0=$(cat $par/woken) t0=$(uptime_now)
    r=$("$here/tools/read_stall" "$dir" "$seconds")
    # requests that are still waiting end at the block layer timeout
    printf '%-8s %-8s %-8s %-8s %s\n' $on $(($(stuck) - s0)) $(($(cat $par/woken) - w0)) "$(since "$t0" "$polled")" "$r"
  done
done
echo "per queue: $(cat $par/stuck)"
echo "longest wait $(cat $par/max_wait_us) us (both settings), looks skipped $(cat $par/skipped), new kernel complaints $(since "$start" "$bad")"
