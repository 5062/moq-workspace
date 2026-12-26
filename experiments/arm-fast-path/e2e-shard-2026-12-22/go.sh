# Usage: go.sh <worktree> <tag> <subscriber env JSON> <variant>:<subscribers>:<round>... ; with the fault probe beside the first run
U=/home/USER/moq-workspace/artifacts/e2e-shard-2026-12-22-setup; W=$1; export TAG=$2 TEMP_SUB_ENV="$3"; shift 3
ssh -o BatchMode=yes USER@winterfell01 'python3 /var/tmp/relay-faults.py' > $U/faults-$TAG.txt 2>&1 & bash $U/env.sh $W "$@"; wait; cat $U/faults-$TAG.txt
