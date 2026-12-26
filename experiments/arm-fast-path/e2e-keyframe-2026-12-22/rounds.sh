#!/usr/bin/env bash
# Keyframes at every size for three rounds, order alternating, then one round of equal-size objects.
R=/home/USER/moq-workspace/artifacts/e2e-keyframe-2026-12-22-setup/run.sh
bash $R $1 w15:1600:kf:1 {w8,fast8}:{100,400}:kf:1 || exit 1
bash $R $1 {fast8,w8}:{100,400}:kf:2 {w15,fast8,w10}:1600:kf:2 || exit 1
bash $R $1 {w8,fast8}:{100,400}:kf:3 {w10,fast8,w15}:1600:kf:3 || exit 1
bash $R $1 {fast8,w8}:{100,400}:flat:1 {fast8,w10,w15}:1600:flat:1
