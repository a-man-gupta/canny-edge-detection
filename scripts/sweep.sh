#!/bin/bash
# Measurements behind the report. Run from the repository root on ece024 (make sweep).
# Writes results/sizes.csv, results/threads.csv, results/l1.csv, results/ports.csv
# (all raw runs; scripts/plot.py takes the best repeat of each configuration).
#
# ece024 is shared with other users, and their jobs can only slow a run down. So every
# configuration is measured REPEATS times (each a median of TRIALS frames) and the plots use
# the fastest repeat. L1 kernels are run on several cores and the best core is used (a busy
# hyper-thread sibling halves a core's throughput).
#
# Threads are pinned one per physical core (OMP_PLACES=cores, OMP_PROC_BIND=close): 1-8 threads
# stay on socket 0, 16 threads use both sockets. Every frame is checked against the scalar
# baseline (the program exits on any difference).
set -euo pipefail
TRIALS=${TRIALS:-21}
REPEATS=${REPEATS:-5}
CORES=${CORES:-"2 4 6 8 10 12 14"}
mkdir -p results
export OMP_PLACES=cores OMP_PROC_BIND=close

field() { sed -n "s/.* $1=\([^ ]*\).*/\1/p"; }   # pull key=value out of the RESULT line

# ---------- 1. image sizes: baseline vs pipeline (1 and 16 threads) ----------
echo "repeat,width,height,baseline_ms,threads,filter_ms,track_ms,total_ms" > results/sizes.csv
for rep in $(seq $REPEATS); do
  for size in 640x360 1280x720 1920x1080 2560x1440 3840x2160 7680x4320; do
    w=${size%x*}; h=${size#*x}
    for t in 1 16; do
      bt=0; [ $t -eq 1 ] && bt=3
      line=$(BASELINE_TRIALS=$bt ./build/canny_frame.x $w $h $t $TRIALS inputs/earth-$size.raw | grep RESULT)
      echo "$rep,$w,$h,$(echo "$line" | field baseline_ms),$t,$(echo "$line" | field filter_ms),$(echo "$line" | field track_ms),$(echo "$line" | field total_ms)" >> results/sizes.csv
    done
  done
  echo "sizes repeat $rep done"
done

# ---------- 2. thread scaling at 1080p and 4K ----------
echo "repeat,width,height,threads,filter_ms,track_ms,total_ms" > results/threads.csv
for rep in $(seq $REPEATS); do
  for size in 1920x1080 3840x2160; do
    w=${size%x*}; h=${size#*x}
    for t in 1 2 4 8 12 16; do
      line=$(BASELINE_TRIALS=0 ./build/canny_frame.x $w $h $t $TRIALS inputs/earth-$size.raw | grep RESULT)
      echo "$rep,$w,$h,$t,$(echo "$line" | field filter_ms),$(echo "$line" | field track_ms),$(echo "$line" | field total_ms)" >> results/threads.csv
    done
  done
  echo "threads repeat $rep done"
done

# ---------- 3. kernels on L1-resident data, one pinned core ----------
echo "core,kernel,cycles_per_pixel,ops_per_cycle" > results/l1.csv   # hysteresis: 256 x 8 = 2048-pixel tile
for c in $CORES; do
  for k in gaussian sobel nms; do
    line=$(taskset -c $c ./build/l1_$k.x | tail -1)   # hot_bytes .. cpp X int_ops_per_cycle Y
    echo "$c,$k,$(echo "$line" | awk '{print $4}'),$(echo "$line" | awk '{print $6}')" >> results/l1.csv
  done
  for mode in sparse dense; do   # cycles per call, reference ops per cycle (median of 9)
    taskset -c $c ./build/l1_hysteresis.x $mode | tail -9 | sort -t, -k5 -n | sed -n 5p |
      awk -F, -v m=$mode -v c=$c '{printf "%s,hysteresis_%s,%.4f,%s\n", c, m, $4 / 2048, $5}' >> results/l1.csv
  done
done
echo "l1 done"

# ---------- 4. where the cycles go: PMU events per cycle for the filter kernels ----------
# UOPS_DISPATCHED_PORT.PORT_0/1/5 (ALU), PORT_2/3 (loads), PORT_4 (store data),
# UOPS_ISSUED.ANY (front end, 4 per cycle max), MEM_INST_RETIRED.SPLIT_LOADS.
echo "core,kernel,event,per_cycle" > results/ports.csv
for c in $CORES; do
  for k in gaussian sobel nms; do
    for ev in p0:0x01a1 p1:0x02a1 p5:0x20a1 p2:0x04a1 p3:0x08a1 p4:0x10a1 issued:0x010e split_loads:0x41d0; do
      v=$(CANNY_RAW_EVENT=${ev#*:} taskset -c $c ./build/l1_$k.x 20000 5 | grep '^trial' |
          awk '{print $6}' | sort -n | sed -n 3p)
      echo "$c,$k,${ev%%:*},$v" >> results/ports.csv
    done
  done
done
echo "results written to results/"
