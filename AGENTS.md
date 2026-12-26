# MoQ workspace development

This workspace owns local development/testing tools and coordinates pinned
instrumentation, transport, and relay forks. These tools are not an upstream
integration or a product for independent consumers.

## Python tooling

`python/` owns `moq_trace`: decoding, analysis, artifact schemas, plotting,
capture helpers, verification, the experiment runner, and the Rust CTF reader in
`python/native/`. The `run` layer holds the `moq-trace` command line and the
runner: experiment workloads, relay launch profiles, local/SSH host placement,
checkout synchronization, and capture orchestration.

Keep imports flowing from `decode` to `analysis` to `plot` to `run`; lower layers
never import higher ones. `capture` holds host, process, LTTng, and resource
collection primitives, imports no other layer, and is used by `run`;
`capture/resources.py` runs on remote hosts and imports only the standard
library. Root modules `errors`, `labels`, `manifest`, and `metadata` are shared
contracts and import none of those layers. Only `run` may import SSH or host
orchestration code, so re-analyzing an existing capture requires no SSH or live
hosts. `python/tests/test_layering.py` enforces
the direction.

Correlate providers by process, direction, connection ID, stream ID, and half-open
byte ranges. IDs are process-local; one recording may contain several processes.
Timestamps use the host monotonic clock. Analyze one process's slice and retain
its thread context so work on different threads is not treated as nested work.

Provider schemas and artifact schemas describe the current checkout. Reject
unknown events, fields, or schema versions; re-record or re-analyze older data
instead of adding compatibility layers or migrations. Coordinate provider/facade
changes in `moq-trace/` with the workspace reader and integration checks.

Relay profiles contain launch settings only. Workload settings are shared across
all relays in a bench. Keep relay-specific behavior in profile data rather than
branches on relay names in the runner or analysis.

## Ideas and experiments

Each idea has one short name and one row in the ledger in `docs/README.md`.

- Use the name for its `experiments/<idea>/` folder, its branch in the workspace
  and in every fork it touches, and its `artifacts/<idea>/<date>-<run>/` runs.
  Older ideas keep the branch and run names the ledger lists.
- Add the row before the first experiment. Keep one plan in
  `docs/proposals/<date>-<idea>.md`, with its status and verdict at the top.
- Commit scripts, probe patches, and small results to `experiments/<idea>/<run>/`.
  `artifacts/` is not in git. This repository is public, so replace login names and
  leave out host files and secrets.
- With each run, save the workspace and fork commits, any uncommitted diff, and the
  settings. Do not delete a run that a document cites.
- An idea ends with a verdict in its row, also when it is dropped. Merge adopted
  code, behind a setting if it is optional; tag and drop the other branches.
- Work on one idea per worktree, not in a checkout that another session is using.

## Checks

Run commands through `nix develop --command just RECIPE`. `fix-tools` formats the
Python tools and native decoder. `check-tools` tests the
Python tooling, including the runner, the native decoder, and the bench suite. `check-contract` runs the toolkit's
unit checks and compares actual Rust/C++ captures. `check-bench` also checks the
reference peers. `check-all` is the gate for changes to committed submodule pins.

Keep each submodule's changes in that repository; update workspace pins after
its commits exist. Implementation repositories own hook placement. See each
repository's own instructions before changing its source.
