#!/bin/bash
# prof.sh PROFILE TAG: a run at 400 with 10 s of perf on the pool threads
bash /tmp/claude-1000/-home-USER-moq-workspace/354f85ff-2b26-41ac-95cb-5d10e21629e5/scratchpad/suite/set.sh 400 $2 $1 & sleep 30
ssh winterfell02ilom 'P=$(pgrep -f "release/moq-relay-p" | head -1); T=$(for t in /proc/$P/task/*; do grep -q moq-fanout $t/comm && basename $t; done | paste -sd,); cat /proc/sys/kernel/perf_event_paranoid; perf record -q -F 1999 -t $T -o /tmp/prep-$P.data -- sleep 10 2>&1 | tail -2; perf report -i /tmp/prep-$P.data --no-children --percent-limit 0.6 --stdio -F overhead,sym 2>/dev/null | grep -v "^#" | grep . | cut -c1-150; rm /tmp/prep-$P.data' > /tmp/claude-1000/-home-USER-moq-workspace/354f85ff-2b26-41ac-95cb-5d10e21629e5/scratchpad/suite/prof-$2.txt; wait
