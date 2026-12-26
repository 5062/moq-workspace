#!/usr/bin/env bash
# How few workers the improved baseline can run on: 8 up to 800 subscribers, 10 and 12 at 1,600.
R=/home/USER/moq-workspace/artifacts/e2e-software-2026-12-22-setup/run.sh
for n in 1 2 3; do bash $R $1 stage4b 15 w8-step3:{100,200,400,800}:$n w10-step3:1600:$n w12-step3:1600:$n || exit 1; done
