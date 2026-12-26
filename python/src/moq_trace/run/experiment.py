"""Run relay latency experiments on the controller or across several hosts."""

from __future__ import annotations

import asyncio
import logging
import pathlib
import re
from collections.abc import Callable, Sequence

from ..analysis.analyze import run as analyze
from ..analysis.artifact import open_artifact
from ..capture.hosts import Process
from ..errors import ExperimentError
from ..metadata import Binaries, CommandSet, Window, Workload
from ..plot.render import render
from . import tls
from .capture import Capture, CaptureSession
from .commands import commands
from .config import ExperimentConfig
from .placement import Placement
from .provenance import write_record
from .ssh import SshPool

_log = logging.getLogger(__name__)


def _gauge(name: str, value: int) -> Callable[[str], bool]:
    """Match a peer stats line reporting exactly `value` for the gauge `name`.

    Both bench binaries report live sessions and subscriptions on one stats
    line, so the same readiness gate works for the reference peers and for the
    load generator in the moq repository.
    """

    pattern = re.compile(rf"\b{name}={value}\b")
    return lambda line: pattern.search(line) is not None


def _run_seconds(config: ExperimentConfig) -> float:
    """Wall time the workload runs, warm up and cool down included."""

    return config.warmup_seconds + config.duration_seconds + config.cooldown_seconds


async def _wait_for_workload(processes: Sequence[Process], seconds: float) -> None:
    """Keep the workload running for the full interval after readiness.

    Even a successful early exit shortens the measurement, so every workload
    process must stay alive for the whole interval.
    """

    await asyncio.wait([process.exited for process in processes], timeout=seconds, return_when=asyncio.FIRST_COMPLETED)
    for process in processes:
        if process.returncode is not None:
            raise ExperimentError(f"{process.name} exited with status {process.returncode} during the workload")


async def _capture(config: ExperimentConfig, command: CommandSet, placement: Placement) -> Capture:
    async with CaptureSession(config, placement) as capture:
        _log.info("starting the relay on %s", placement.relay.name)
        relay = await capture.start("relay", command.relay)
        if config.relay_ready_log:
            marker = config.relay_ready_log
            await relay.wait_for_line(lambda line: marker in line, repr(marker), 15)
        else:
            await relay.hold(config.relay_startup_seconds)
        await capture.begin(relay.pid)

        _log.info("starting %d subscriber(s) on %s", config.subscribers, placement.subscriber.name)
        subscriber = await capture.start("subscriber", command.subscriber)
        connected = _gauge("connections", config.subscribers)
        await subscriber.wait_for_line(connected, "subscriber connections", 20)

        _log.info("subscribers connected; starting the publisher on %s", placement.publisher.name)
        publisher = await capture.start("publisher", command.publisher)
        await publisher.wait_for_line(_gauge("connections", 1), "publisher connection", 15)
        subscribed = _gauge("subscriptions", config.subscribers)
        await subscriber.wait_for_line(
            lambda line: connected(line) and subscribed(line), "subscriber connections and subscriptions", 20
        )

        _log.info(
            "workload running for %gs (%gs warm-up, %gs measured, %gs cool-down)",
            _run_seconds(config),
            config.warmup_seconds,
            config.duration_seconds,
            config.cooldown_seconds,
        )
        monitors = await capture.start_monitoring()
        await _wait_for_workload((relay, subscriber, publisher, *monitors), _run_seconds(config))
        await capture.stop_monitoring()
        _log.info("workload finished; stopping the publisher, subscriber and relay")
        # Objects published while subscribers exit reach too few of them, and the
        # cooldown only trims so far back from the last inbound object.
        await publisher.stop(True)
        await subscriber.stop(True)
        await capture.sample_socket_drops()
        await relay.stop(config.relay_graceful_stop)
        return await capture.finish()


async def _binaries(placement: Placement) -> Binaries:
    """Name and hash the relay and publisher binaries on the hosts they ran on.

    A remote binary is named `<ssh destination>:<path>`, so a result from one
    host is never mistaken for another's.
    """

    relay, bench = placement.relay_binary(), placement.bench_binary("publisher")
    return Binaries(
        relay=placement.relay.qualify(relay),
        relay_sha256=await placement.relay.sha256(relay),
        bench=placement.publisher.qualify(bench),
        bench_sha256=await placement.publisher.sha256(bench),
    )


def _warn_missing_groups(database: pathlib.Path) -> None:
    """Name the steady-state groups the relay never measured.

    An overloaded relay or publisher can skip whole groups. The objects that did
    arrive are still measured, so the run is kept and its figures rendered.
    """

    with open_artifact(database, "run") as artifact:
        missing = [
            row[0]
            for row in artifact.connection.execute(
                "SELECT unnest(range(min(group_id)::BIGINT, max(group_id)::BIGINT + 1)) AS group_id "
                "FROM model.selected_objects JOIN model.objects USING (trace_id) "
                "EXCEPT SELECT group_id FROM model.selected_objects JOIN model.objects USING (trace_id) "
                "ORDER BY group_id"
            ).fetchall()
        ]
    if missing:
        _log.warning("steady-state groups are missing: %s", ", ".join(map(str, missing)))


async def run(
    config: ExperimentConfig, pool: SshPool, workspace: pathlib.Path = pathlib.Path(__file__).parent
) -> pathlib.Path:
    """Capture, analyze, and optionally render one workload.

    `pool` holds the ssh connections, so runs that share it log in to each
    remote host once. `workspace` is a directory in the checkout whose state the
    run records, which is the runner's own unless a suite names another. Returns
    the analysis database, or the run directory holding the peers' logs when
    tracing is off.
    """

    output = config.output.resolve()
    if output.exists():
        raise ExperimentError(f"run output already exists: {output}")
    output.mkdir(parents=True)
    _log.info("run directory: %s", output)
    placement = Placement(config, output, pool)
    await placement.connect()
    await placement.sync()
    await placement.build()
    if tls.needs_certificate(config):
        tls.generate_certificate(output)
    command = commands(config, placement, await placement.peer_cpus())
    await write_record(config, placement, command, workspace)
    capture = await _capture(config, command, placement)
    if capture.trace is None:
        if capture.monitoring is not None:
            from ..analysis.monitoring import write_summary

            await asyncio.to_thread(write_summary, capture.monitoring)
        return output
    database = output / "analysis.duckdb"
    binaries = await _binaries(placement)
    _log.info("analyzing the trace")
    await asyncio.to_thread(
        analyze,
        capture.trace,
        database,
        workload=Workload(
            subscribers=config.subscribers,
            object_size=config.object_size,
            publishers=1,
            objects_per_group=config.objects_per_group,
            fps=config.fps,
        ),
        window=Window(
            warmup_seconds=config.warmup_seconds,
            cooldown_seconds=config.cooldown_seconds,
            duration_seconds=config.duration_seconds,
        ),
        expected_pids=capture.pids,
        pid=capture.relay_pid,
        transport_profile=config.transport_profile,
        trace_events=config.trace_events,
        protocol=config.protocol,
        relay_cpu=config.relay_cpu,
        binaries=binaries,
        commands=command,
        network=capture.network,
        monitoring=capture.monitoring,
    )
    await asyncio.to_thread(_warn_missing_groups, database)
    if capture.monitoring is not None:
        from ..analysis.monitoring import write_summary

        await asyncio.to_thread(write_summary, capture.monitoring, database)
    if config.render:
        _log.info("rendering figures into %s", output / "plots")
        await asyncio.to_thread(render, database)
    return database
