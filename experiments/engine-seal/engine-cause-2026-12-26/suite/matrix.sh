#!/bin/bash
S=$(dirname "$0")
for i in 1 2 3; do for r in software-ab-noreg engine-ab-reg software-ab-reg engine-ab-noreg; do
  $S/run.sh engine-seal-2026-12-25/m400-$i-$r $r 400 2>&1 | grep -i "fail\|error\|busy"
done; done
for i in 1 2; do for n in 100 1600; do for r in engine-ab-reg software-ab-reg; do
  $S/run.sh engine-seal-2026-12-25/m$n-$i-$r $r $n 2>&1 | grep -i "fail\|error\|busy"
done; done; done
