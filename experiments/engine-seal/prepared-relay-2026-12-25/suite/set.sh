#!/bin/bash
# set.sh SUBS TAG PROFILE...: one run of each profile in turn
n=$1 tag=$2; shift 2
for r in "$@"; do nix develop /home/USER/moq-workspace --command bash /tmp/claude-1000/-home-USER-moq-workspace/354f85ff-2b26-41ac-95cb-5d10e21629e5/scratchpad/suite/run.sh prepared-relay-2026-12-25/$tag-$r $r $n 2>&1 | grep -i "fail\|error\|busy"; done
python3 /tmp/claude-1000/-home-USER-moq-workspace/354f85ff-2b26-41ac-95cb-5d10e21629e5/scratchpad/suite/sum.py "$tag-*"
