"""The description of a network capture that the runner writes and the analyzer reads.

The runner and the analyzer share this contract and nothing else about network
capture, so it lives outside both: the run layer must not import the ingesters.
"""

from __future__ import annotations

import pathlib
from typing import Annotated, Literal

from pydantic import Field

from .errors import TraceError
from .metadata import ArtifactModel

# File the runner writes into a run directory to describe its network capture.
MANIFEST = "network.json"

# Environment variable that tells a relay where to write qlog. Cloudflare quiche
# and several other QUIC stacks read the same name.
QLOG_ENVIRONMENT = "QLOGDIR"

MONITORING_MANIFEST = "monitoring.json"


class MonitoringHost(ArtifactModel):
    """Host-local clocks mapped to the relay clock with an explicit error bound."""

    host: str
    roles: dict[Literal["relay", "publisher", "subscriber"], int]
    # Host monotonic minus relay monotonic; zero on the relay host.
    offset_ns: int
    uncertainty_ns: int = Field(ge=0)
    resources: str | None = None
    resource_roles: tuple[Literal["relay", "publisher", "subscriber"], ...] = ()


class MonitoringManifest(ArtifactModel):
    """Portable sidecars, including endpoint logs, usable without a live host."""

    schema_version: Literal[1] = 1
    hosts: tuple[MonitoringHost, ...]
    start_ns: int = Field(ge=0)
    end_ns: int = Field(ge=0)
    interval_seconds: float = Field(gt=0)
    subscribers: int = Field(gt=0)
    goodput: bool


class ThreadSample(ArtifactModel):
    """Raw procfs counters of one thread. TID plus start ticks identifies one thread lifetime."""

    tid: int = Field(gt=0)
    name: str
    start_ticks: int = Field(ge=0)
    user_ticks: int = Field(ge=0)
    system_ticks: int = Field(ge=0)


class ResourceSample(ArtifactModel):
    """Raw procfs counters. PID plus start ticks identifies one process lifetime."""

    schema_version: Literal[2]
    role: Literal["relay", "publisher", "subscriber"]
    pid: int = Field(gt=0)
    start_ticks: int = Field(ge=0)
    monotonic_ns: int = Field(ge=0)
    clock_ticks: int = Field(gt=0)
    user_ticks: int = Field(ge=0)
    system_ticks: int = Field(ge=0)
    rss_bytes: int = Field(ge=0)
    # Threads alive at the sample; exited threads' CPU stays in the process counters.
    threads: tuple[ThreadSample, ...] = Field(min_length=1)


class DeliverySample(ArtifactModel):
    """Cumulative payload counters from one reference peer connection."""

    schema_version: Literal[1]
    monotonic_ns: int = Field(ge=0)
    pid: int = Field(gt=0)
    connection: int = Field(ge=0)
    bytes: int = Field(ge=0)
    objects: int = Field(ge=0)


class LatencySample(ArtifactModel):
    """The cumulative publish-to-receive histogram of a subscriber's even or odd connections, on its host clock.

    Each bucket is `(lower_ns, frames, keyframes)`, at most 1.6% wide, and only
    non-empty buckets are listed. `frames` includes the keyframes.
    """

    schema_version: Literal[3]
    monotonic_ns: int = Field(ge=0)
    pid: int = Field(gt=0)
    connections: Literal["even", "odd"]
    buckets: tuple[tuple[Annotated[int, Field(ge=0)], Annotated[int, Field(gt=0)], Annotated[int, Field(ge=0)]], ...]


class NetworkManifest(ArtifactModel):
    """What the runner captured beside a trace, and how to place it on the trace clock.

    Paths are relative to the manifest's directory, so a run directory can move.
    """

    relay_port: int = Field(gt=0, le=65_535)
    # CLOCK_REALTIME minus CLOCK_MONOTONIC, sampled when the capture started and
    # again when it stopped. Linux slews both clocks together, so the two differ
    # only when the realtime clock was stepped during the run.
    realtime_offset_ns: int
    realtime_offset_end_ns: int
    # The largest error of either offset sample.
    realtime_offset_uncertainty_ns: int = Field(ge=0)
    # Interfaces whose packets a capture on `any` records twice, once leaving and
    # once arriving, so only the arriving copy is kept.
    loopback_ifindexes: tuple[int, ...] = ()
    pcap: str | None = None
    # tcpdump's own report, which counts the datagrams the kernel dropped.
    capture_log: str | None = None
    # The TLS key logs of the peers, which decrypt the capture.
    key_logs: tuple[str, ...] = ()
    qlog_dir: str | None = None
    # Datagrams the kernel dropped at the relay's UDP sockets, chiefly because a
    # receive buffer was full, read after the peers stopped. The capture holds
    # these datagrams although the relay never received them.
    relay_socket_drops: int | None = Field(default=None, ge=0)


def read_manifest(path: pathlib.Path) -> NetworkManifest:
    """Read and validate a network manifest."""

    try:
        return NetworkManifest.model_validate_json(path.read_text())
    except (OSError, ValueError) as error:
        raise TraceError(f"failed to read network manifest {path}: {error}") from error
