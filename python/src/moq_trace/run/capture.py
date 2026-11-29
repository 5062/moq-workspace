"""Own recording resources, role processes, and collection for one workload."""

from __future__ import annotations

import contextlib
import dataclasses
import json
import logging
import pathlib
import shlex
from collections.abc import Sequence

from ..analysis.network import capture_statistics
from ..capture.hosts import Clock, Host, Process
from ..capture.lttng import LttngSession
from ..errors import CaptureError
from ..manifest import MANIFEST, QLOG_ENVIRONMENT, NetworkManifest
from ..metadata import TRACE_EVENT_SETS
from . import tls
from .config import ExperimentConfig
from .monitoring import Monitoring
from .placement import ROLES, Placement
from .sysctl import RUN_BUFFERS, set_socket_buffers, socket_buffers
from .tcpdump import start_packet_capture, stop_packet_capture

_log = logging.getLogger(__name__)


@dataclasses.dataclass(frozen=True)
class Capture:
    """One CTF recording and the processes it holds.

    `trace` is `None` when the run had tracing off and recorded nothing.
    `network` is the manifest describing the packet capture and qlog taken
    beside the trace.
    """

    trace: pathlib.Path | None
    relay_pid: int
    pids: tuple[int, ...]
    network: pathlib.Path
    monitoring: pathlib.Path | None = None


def _key_log(role: str) -> str:
    """The file a peer writes its TLS secrets to, named for its role."""

    return f"{role}.keylog"


def udp_drops(tables: str, port: int) -> int:
    """Sum the `drops` column of the sockets bound to `port` in `/proc/net/udp` and `udp6` text.

    The kernel counts a datagram there when it cannot queue it on the socket,
    chiefly because the socket's receive buffer is full.
    """

    drops = None
    for line in tables.splitlines():
        fields = line.split()
        if len(fields) != 13 or fields[0] == "sl":
            continue
        if int(fields[1].rsplit(":", 1)[1], 16) == port:
            drops = (drops or 0) + int(fields[12])
    if drops is None:
        raise CaptureError(f"no UDP socket is bound to port {port}")
    return drops


async def _network_manifest(
    config: ExperimentConfig,
    output: pathlib.Path,
    relay: Host,
    start: Clock,
    roles: Sequence[str],
    socket_drops: int | None,
) -> pathlib.Path:
    """Describe the run's network capture so analysis can place it on the trace clock.

    The clocks and interfaces are the relay host's, because the capture and the
    trace are both taken there. The offset is sampled again now that the run
    has stopped, so analysis can reject a run whose realtime clock was stepped.
    """

    end = await relay.clock()
    manifest = NetworkManifest(
        relay_port=config.port,
        realtime_offset_ns=start.offset_ns,
        realtime_offset_end_ns=end.offset_ns,
        realtime_offset_uncertainty_ns=max(start.uncertainty_ns, end.uncertainty_ns),
        loopback_ifindexes=start.loopback_ifindexes,
        pcap="relay.pcap" if config.capture_packets else None,
        capture_log="tcpdump.log" if config.capture_packets else None,
        key_logs=tuple(_key_log(role) for role in roles) if config.capture_packets else (),
        qlog_dir="qlog" if config.qlog else None,
        relay_socket_drops=socket_drops,
    )
    path = output / MANIFEST
    path.write_text(manifest.model_dump_json(indent=2) + "\n")
    return path


class CaptureSession:
    """Keep capture and process cleanup active through startup and collection.

    The runner controls workload readiness and stop order. This module owns
    recording, environments, process tracking, and copying host files back.
    """

    def __init__(self, config: ExperimentConfig, placement: Placement) -> None:
        self.config = config
        self.placement = placement
        self.output = placement.output
        self.relay = placement.relay
        self.directory = placement.directory(self.relay)
        self.cleanup = contextlib.AsyncExitStack()
        self.session: LttngSession | None = None
        self.tcpdump: Process | None = None
        self.socket_drops: int | None = None
        self.tracked: list[int] = []
        self.relay_pid = 0
        self.roles: dict[str, Process] = {}
        self.monitor: Monitoring | None = None
        self.monitoring_path: pathlib.Path | None = None

    async def __aenter__(self) -> CaptureSession:
        await self.cleanup.__aenter__()
        try:
            await self._open()
        except BaseException:
            await self.cleanup.aclose()
            raise
        return self

    async def __aexit__(self, *exc) -> None:
        await self.cleanup.__aexit__(*exc)

    async def _open(self) -> None:
        for host in dict.fromkeys(map(self.placement.host, ROLES)):
            _log.info("setting socket buffers on %s", host.name)
            directory = self.placement.directory(host)
            name = host.name.replace("/", "_")
            original = await socket_buffers(host)
            await set_socket_buffers(host, RUN_BUFFERS, directory, self.output / f"sysctl-{name}.log")
            # Registered first, so it runs after every role process has closed.
            self.cleanup.push_async_callback(
                set_socket_buffers, host, original, directory, self.output / f"sysctl-reset-{name}.log"
            )
        self.clock = await self.relay.clock()
        directories = [self.directory, f"{self.directory}/qlog"] if self.config.qlog else [self.directory]
        await self.relay.run(f"mkdir -p {shlex.join(directories)}")
        for name in (tls.CERTIFICATE, tls.KEY):
            if (self.output / name).exists():
                await self.relay.put(self.output / name, f"{self.directory}/{name}")
        if self.config.trace:
            self.session = LttngSession(self.relay, f"{self.directory}/trace")
            self.cleanup.push_async_callback(self.session.close)
            await self.session.open()
        if self.config.capture_packets:
            _log.info("starting the packet capture on %s", self.relay.name)
            directory = self.placement.capture_directory()
            await self.relay.run(f"mkdir -m 700 -p {shlex.quote(directory)}")
            # Removed even when the run fails: a capture fills the relay host's disk within a few runs.
            self.cleanup.push_async_callback(self.relay.run, f"rm -rf {shlex.quote(directory)}")
            self.tcpdump = await start_packet_capture(
                self.relay, directory, self.config.port, self.output / "tcpdump.log"
            )
            self.cleanup.push_async_callback(stop_packet_capture, self.tcpdump)

    async def start(self, role: str, command: Sequence[str]) -> Process:
        """Start a role with its capture environment and retain cleanup ownership."""

        host = self.placement.host(role)
        directory = self.placement.directory(host)
        host_config = getattr(self.config.hosts, role)
        env = dict(host_config.env) if host_config is not None else {}
        if role == "relay":
            env.update(self.config.relay_env)
        if role == "subscriber" and self.config.monitor_goodput:
            env["MOQ_BENCH_DELIVERY"] = "1"
        if role == "relay" and self.config.qlog:
            env[QLOG_ENVIRONMENT] = f"{directory}/qlog"
        elif role != "relay" and self.config.capture_packets:
            # Every relay connection ends at a peer, whose secrets decrypt it.
            env["SSLKEYLOGFILE"] = f"{directory}/{_key_log(role)}"
        process = await host.start(role, command, directory, self.output / f"{role}.log", env=env or None)
        self.cleanup.push_async_callback(process.close)
        self.roles[role] = process
        if role != "relay" and host is self.relay:
            if self.session is not None:
                await self.session.track(process.pid)
            self.tracked.append(process.pid)
        return process

    async def start_monitoring(self) -> Sequence[Process]:
        if not (self.config.monitor_resources or self.config.monitor_goodput):
            return ()
        self.monitor = Monitoring(self.config, self.placement, self.roles)
        self.cleanup.push_async_callback(self.monitor.close)
        await self.monitor.start()
        return self.monitor.collectors

    async def stop_monitoring(self) -> None:
        if self.monitor is not None:
            self.monitoring_path = await self.monitor.finish()

    async def begin(self, relay_pid: int) -> None:
        """Begin tracing after relay readiness and before peers are spawned."""

        if self.session is not None:
            _log.info("waiting for the relay's trace providers, then starting the trace")
            await self.session.wait_for_provider(relay_pid)
            await self.session.start([relay_pid], TRACE_EVENT_SETS[self.config.trace_events])
        self.relay_pid = relay_pid
        self.tracked.append(relay_pid)

    async def sample_socket_drops(self) -> None:
        """Read the relay socket's kernel drops once the peers stop and before the relay does.

        The count lives only as long as the socket, and once the peers stop no
        datagram reaches it, so this is every drop the capture can contain.
        """

        if self.tcpdump is not None:
            tables = await self.relay.run("cat /proc/net/udp; cat /proc/net/udp6 2>/dev/null || true")
            self.socket_drops = udp_drops(tables, self.config.port)

    async def finish(self) -> Capture:
        """Finalize and collect recording files after workload processes stop."""

        if self.tcpdump is not None:
            await self.tcpdump.stop(True)
            statistics = capture_statistics(self.output / "tcpdump.log")
            (self.output / "capture-statistics.json").write_text(json.dumps(statistics, indent=2) + "\n")
        if self.session is not None:
            await self.session.finish()
        recorded = [
            name for name, present in (("trace", self.session is not None), ("qlog", self.config.qlog)) if present
        ]
        if recorded:
            await self.relay.fetch(self.directory, recorded, self.output)
        roles = ("subscriber", "publisher")
        if self.tcpdump is not None:
            directory = self.placement.capture_directory()
            await self.relay.fetch(directory, ["relay.pcap"], self.output)
            for role in roles:
                host = self.placement.host(role)
                await host.fetch(self.placement.directory(host), [_key_log(role)], self.output)
        manifest = await _network_manifest(self.config, self.output, self.relay, self.clock, roles, self.socket_drops)
        return Capture(
            trace=None if self.session is None else self.output / "trace",
            relay_pid=self.relay_pid,
            pids=tuple(self.tracked),
            network=manifest,
            monitoring=self.monitoring_path,
        )
