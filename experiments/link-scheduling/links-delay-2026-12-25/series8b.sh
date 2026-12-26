#!/usr/bin/env bash
# The long-queue run that series8's first try did not really make, once series8 is done.
until grep -qx "done" /tmp/claude-1000/-home-USER-moq-workspace/c3413d31-cd19-46da-8184-29e4f9c0da35/tasks/bdmnsikfn.output; do pgrep -f "series8[.]sh" > /dev/null || { echo "series8 ended early"; exit 1; }; sleep 3; done
SECS=60 /tmp/claude-1000/-home-USER-moq-workspace/c3413d31-cd19-46da-8184-29e4f9c0da35/scratchpad/diag.sh why-longq-3 gate-pool "10 100" 2000
echo done
