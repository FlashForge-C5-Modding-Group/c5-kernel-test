#!/bin/sh
# Record what the CPUs do while Klipper (re)connects to its MCUs, to find
# reactor stalls: scheduler switches/wakeups, IRQs, block I/O, page faults
# that hit the disk, with ftrace (needs a kernel with CONFIG_FTRACE, e.g.
# config/observe.fragment).
#
#   sh trace-klipper.sh [SECONDS] [restart|firmware|none]
#
# restart   (default) Klipper RESTART through Moonraker when tracing starts
# firmware  FIRMWARE_RESTART instead (the MCUs reset and reconnect)
# none      just record, e.g. while you start a print
#
# Writes /usr/data/logs/trace-<stamp>.txt plus the klippy PID list next to it.
set -eu
SECS=${1:-30}
MODE=${2:-restart}
T=/sys/kernel/tracing
[ -d "$T/events" ] || mount -t tracefs nodev "$T" 2>/dev/null || true
[ -f "$T/trace" ] || { echo "no tracefs at $T (kernel without ftrace?)" >&2; exit 1; }
OUTDIR=/usr/data/logs
STAMP=$(date +%Y%m%d-%H%M%S)
OUT=$OUTDIR/trace-$STAMP.txt
mkdir -p "$OUTDIR"

echo 0 > "$T/tracing_on"
echo > "$T/trace"
echo nop > "$T/current_tracer"
echo 4096 > "$T/buffer_size_kb"   # per CPU: 8 MB of RAM while it runs
echo 0 > "$T/events/enable"
for e in sched/sched_switch sched/sched_wakeup sched/sched_process_exec \
         irq/irq_handler_entry irq/irq_handler_exit irq/softirq_entry irq/softirq_exit \
         block/block_rq_issue block/block_rq_complete \
         syscalls/sys_enter_fsync syscalls/sys_enter_fdatasync; do
    [ -d "$T/events/$e" ] && echo 1 > "$T/events/$e/enable"
done

moonraker() { wget -q -O /dev/null --post-data='' "http://127.0.0.1:7125/$1" 2>/dev/null || true; }

echo 1 > "$T/tracing_on"
echo "tracing $SECS s ($MODE)"
case "$MODE" in
    restart) moonraker printer/restart ;;
    firmware) moonraker printer/firmware_restart ;;
esac
sleep "$SECS"
echo 0 > "$T/tracing_on"

# klippy's PIDs/threads, to pick its reactor thread out of the trace
for p in /proc/[0-9]*; do
    tr '\0' ' ' < "$p/cmdline" 2>/dev/null | grep -q 'klippy/klippy.py' || continue
    for t in "$p"/task/*; do
        echo "${p#/proc/} ${t##*/} $(cat "$t/comm")"
    done
done > "$OUT.pids"
cat "$T/trace" > "$OUT"
echo > "$T/trace"
echo 0 > "$T/events/enable"
echo 1408 > "$T/buffer_size_kb"
echo "wrote $OUT ($(wc -l < "$OUT") lines) and $OUT.pids"
