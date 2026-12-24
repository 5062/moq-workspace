"""The exact argv each role of a run starts with."""

from __future__ import annotations

from collections.abc import Sequence

from .. import labels
from ..capture.hosts import Host
from ..errors import CaptureError
from ..metadata import CommandSet
from . import tls
from .config import ExperimentConfig
from .placement import Placement


def _relay_url(config: ExperimentConfig, placement: Placement, peer: Host) -> str:
    """The URL a peer dials: loopback on the relay's host, the relay's address elsewhere."""

    if peer is placement.relay:
        return f"https://{config.relay_local_host}:{config.port}"
    if config.relay_url is not None:
        return config.relay_url
    # The configuration requires `relay_url` for a remote peer of a local relay.
    return f"https://{config.hosts.relay.reachable_address}:{config.port}"


def _peer(config: ExperimentConfig, placement: Placement, role: str, cpus: Sequence[int] | None) -> list[str]:
    # Only a peer sharing the relay's host can contend for the relay's CPU.
    pin = ["taskset", "-c", labels.cpus(cpus)] if cpus and placement.host(role) is placement.relay else []
    return [
        *pin,
        placement.bench_binary(role),
        "--client-connect",
        _relay_url(config, placement, placement.host(role)),
        "--client-backend",
        "quinn",
        "--client-version",
        config.protocol,
        "--client-tls-disable-verify",
        # Spread subscriber handshakes before readiness and measurement
        # The single publisher starts immediately, as does any single subscriber
        "--startup",
        "2s",
        "--report",
        "200ms",
        "--fps",
        str(config.fps),
        "--frame-size",
        str(config.object_size),
        *(["--keyframe-size", str(config.keyframe_size)] if config.keyframe_size is not None else []),
        # The peers count the frames after each group's keyframe.
        "--group-size",
        str(config.objects_per_group - 1),
    ]


def _relay(config: ExperimentConfig, placement: Placement) -> list[str]:
    directory = placement.directory(placement.relay)
    values = {
        "port": str(config.port),
        "protocol": config.protocol,
        "output": directory,
        "certificate": f"{directory}/{tls.CERTIFICATE}",
        "key": f"{directory}/{tls.KEY}",
        "qlog": f"{directory}/qlog",
    }
    arguments = (*config.relay_args, *config.relay_qlog_args) if config.qlog else config.relay_args
    try:
        relay = [placement.relay_binary(), *(argument.format_map(values) for argument in arguments)]
    except KeyError as error:
        raise CaptureError(f"unknown relay argument placeholder: {error.args[0]}") from error
    if config.relay_cpu is not None:
        relay[:0] = ["taskset", "-c", labels.cpus(config.relay_cpu)]
    return relay


def commands(config: ExperimentConfig, placement: Placement, peer_cpus: Sequence[int] | None = None) -> CommandSet:
    """Construct exact argv arrays, each as it runs on its role's host, without a shell.

    `peer_cpus`, from `Placement.peer_cpus`, confines the peers on the relay's host.
    """

    publisher = _peer(config, placement, "publisher", peer_cpus)
    publisher.extend(["--name", "relay-latency", "--connections", "1", "--broadcasts", "1", "--subscribe", "0"])
    if config.uplink_mbps is not None:
        publisher.extend(["--uplink-mbps", str(config.uplink_mbps)])
    subscriber = _peer(config, placement, "subscriber", peer_cpus)
    if config.subscriber_port is not None:
        subscriber.extend(["--client-bind", f"[::]:{config.subscriber_port}"])
    # One session per subscriber, each taking a single subscription, so the relay
    # emits `subscribers` copies of every group for the analysis to compare against.
    subscriber.extend(
        [
            "--name",
            "relay-latency-subscribers",
            "--connections",
            str(config.subscribers),
            "--broadcasts",
            "0",
            "--subscribe",
            "1",
        ]
    )
    return CommandSet(relay=tuple(_relay(config, placement)), publisher=tuple(publisher), subscriber=tuple(subscriber))
