from __future__ import annotations

import asyncio
import pathlib
import tempfile
import unittest
from unittest import mock

import duckdb
from cryptography import x509
from cryptography.hazmat.primitives import serialization
from pydantic import ValidationError
from run_support import placement_for, run_metadata

from moq_trace.analysis.artifact import write_metadata
from moq_trace.errors import CaptureError
from moq_trace.run import experiment, tcpdump, tls
from moq_trace.run.commands import commands
from moq_trace.run.config import ExperimentConfig, HostConfig, Hosts
from moq_trace.run.experiment import _warn_missing_groups

PROTOCOL = "moq-transport-16"


class ConfigurationTests(unittest.TestCase):
    """Configuration validation and command construction, which touch no host."""

    def test_missing_steady_state_groups_are_named_in_a_warning(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            database = pathlib.Path(directory) / "analysis.duckdb"
            with duckdb.connect(str(database)) as connection:
                write_metadata(connection, run_metadata())
                connection.execute("CREATE SCHEMA model")
                connection.execute(
                    """CREATE TABLE model.objects AS
                       SELECT unnest([4, 7]) AS trace_id, unnest([4, 7])::UBIGINT AS group_id"""
                )
                connection.execute("CREATE TABLE model.selected_objects AS SELECT trace_id FROM model.objects")
            with self.assertLogs(experiment._log, "WARNING") as logs:
                _warn_missing_groups(database)
            self.assertEqual(logs.output, [f"WARNING:{experiment._log.name}:steady-state groups are missing: 5, 6"])
            with duckdb.connect(str(database)) as connection:
                connection.execute("INSERT INTO model.objects VALUES (5, 5), (6, 6)")
                connection.execute("INSERT INTO model.selected_objects VALUES (5), (6)")
            with self.assertNoLogs(experiment._log):
                _warn_missing_groups(database)

    def test_the_relay_certificate_is_a_self_signed_localhost_pair(self) -> None:
        config = ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=("--cert", "{certificate}"))
        self.assertTrue(tls.needs_certificate(config))
        self.assertFalse(
            tls.needs_certificate(ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=()))
        )
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory)
            tls.generate_certificate(output)
            certificate = x509.load_pem_x509_certificate((output / tls.CERTIFICATE).read_bytes())
            key = serialization.load_pem_private_key((output / tls.KEY).read_bytes(), password=None)

        self.assertEqual(certificate.subject, certificate.issuer)
        self.assertEqual(certificate.public_key().public_numbers(), key.public_key().public_numbers())
        names = certificate.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
        self.assertEqual(names.get_values_for_type(x509.DNSName), ["localhost"])
        self.assertEqual([str(address) for address in names.get_values_for_type(x509.IPAddress)], ["127.0.0.1"])

    def test_peers_dial_loopback_on_the_relay_host_and_its_address_elsewhere(self) -> None:
        relay = HostConfig(ssh="me@relay.example", address="10.0.0.1", workdir="/tmp/runs")
        peer = HostConfig(ssh="me@peer.example", checkout="/srv/moq-trace", workdir="/tmp/runs")
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("run"),
            relay_bin=pathlib.Path("/opt/relay/moq-relay"),
            relay_args=("--cert", "{certificate}"),
            relay_local_host="127.0.0.1",
            hosts=Hosts(relay=relay, publisher=relay, subscriber=peer),
        )

        command = commands(config, placement_for(config))

        self.assertEqual(command.relay[0], "/opt/relay/moq-relay")
        self.assertRegex(command.relay[2], r"^/tmp/runs/run-[0-9a-f]{8}/relay.crt$")
        self.assertEqual(command.publisher[command.publisher.index("--client-connect") + 1], "https://127.0.0.1:4443")
        self.assertEqual(command.subscriber[command.subscriber.index("--client-connect") + 1], "https://10.0.0.1:4443")
        self.assertEqual(command.subscriber[0], "/srv/moq-trace/moq-bench/target/release/moq-bench")

    def test_a_local_relay_needs_a_url_for_remote_peers(self) -> None:
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("run"),
            relay_args=(),
            relay_url="https://relay.example.com:4443",
            hosts=Hosts(subscriber=HostConfig(ssh="me@peer.example", binary="/usr/bin/moq-bench")),
        )

        command = commands(config, placement_for(config))

        self.assertEqual(command.subscriber[command.subscriber.index("--client-connect") + 1], config.relay_url)
        self.assertEqual(command.publisher[command.publisher.index("--client-connect") + 1], "https://localhost:4443")

    def test_local_binaries_are_absolute_before_working_directory_changes(self) -> None:
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("run"),
            relay_bin=pathlib.Path("target/release/moq-relay"),
            relay_args=(),
            bench_bin=pathlib.Path("target/release/moq-bench"),
        )

        command = commands(config, placement_for(config))

        self.assertEqual(pathlib.Path(command.relay[0]), config.relay_bin.resolve())
        self.assertEqual(pathlib.Path(command.publisher[0]), config.bench_bin.resolve())
        self.assertEqual(pathlib.Path(command.subscriber[0]), config.bench_bin.resolve())

    def test_default_binaries_are_absolute(self) -> None:
        # Child processes run from the output directory, so a defaulted relative path
        # would resolve against the wrong directory and never start.
        config = ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=())

        self.assertTrue(config.relay_bin.is_absolute())
        self.assertTrue(config.bench_bin.is_absolute())
        self.assertEqual(config.bench_bin.name, "moq-bench")

    def test_remote_subscriber_requires_relay_url(self) -> None:
        with self.assertRaisesRegex(ValidationError, "relay_url is required"):
            ExperimentConfig(
                protocol=PROTOCOL,
                output=pathlib.Path("run"),
                relay_args=(),
                hosts=Hosts(subscriber=HostConfig(ssh="relay@example.com")),
            )

    def test_a_remote_relay_binary_is_resolved_on_its_host(self) -> None:
        remote = Hosts(relay=HostConfig(ssh="me@relay.example", checkout="/srv/relay", workdir="/tmp/runs"))
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("run"),
            relay_bin=pathlib.Path("bin/relay"),
            relay_args=(),
            hosts=remote,
        )

        self.assertEqual(config.relay_bin, pathlib.Path("bin/relay"))
        self.assertEqual(placement_for(config).relay_binary(), "/srv/relay/bin/relay")
        with self.assertRaisesRegex(ValidationError, "set relay_bin"):
            ExperimentConfig(
                protocol=PROTOCOL,
                output=pathlib.Path("run"),
                relay_args=(),
                hosts=Hosts(relay=HostConfig(ssh="me@relay.example", binary="/opt/relay")),
            )

    def test_the_relay_arguments_are_required(self) -> None:
        with self.assertRaisesRegex(ValidationError, "relay_args"):
            ExperimentConfig(output=pathlib.Path("run"))
        with self.assertRaisesRegex(ValidationError, "protocol"):
            ExperimentConfig(output=pathlib.Path("run"), relay_args=())

    def test_experiment_validates_workload_and_window(self) -> None:
        with self.assertRaises(ValidationError):
            ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), object_size=0)
        with self.assertRaises(ValidationError):
            ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), warmup_seconds=-1)

    def test_peer_commands_leave_duration_to_the_controller(self) -> None:
        config = ExperimentConfig(
            protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), subscribers=3, object_size=1024, fps=15
        )

        command = commands(config, placement_for(config))

        self.assertEqual(command.subscriber[command.subscriber.index("--connections") + 1], "3")
        # The peers count the frames after each group's keyframe.
        self.assertEqual(command.publisher[command.publisher.index("--group-size") + 1], "29")
        self.assertNotIn("--duration", command.subscriber)
        self.assertNotIn("--duration", command.publisher)
        self.assertNotIn("--keyframe-size", command.publisher)

    def test_a_keyframe_size_reaches_the_publisher_of_an_untraced_run(self) -> None:
        settings = dict(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), keyframe_size=4096)
        with self.assertRaisesRegex(ValidationError, "needs trace off"):
            ExperimentConfig(**settings)
        config = ExperimentConfig(**settings, trace=False)
        command = commands(config, placement_for(config)).publisher
        self.assertEqual(command[command.index("--keyframe-size") + 1], "4096")

    def test_an_uplink_and_subscriber_ports_reach_their_peers(self) -> None:
        settings = dict(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=())
        with self.assertRaisesRegex(ValidationError, "must exceed the 3.9 Mbit/s"):
            ExperimentConfig(**settings, uplink_mbps=3)
        config = ExperimentConfig(**settings, uplink_mbps=25, subscriber_port=20480)
        command = commands(config, placement_for(config))
        self.assertEqual(command.publisher[command.publisher.index("--uplink-mbps") + 1], "25")
        self.assertNotIn("--client-bind", command.publisher)
        self.assertEqual(command.subscriber[command.subscriber.index("--client-bind") + 1], "[::]:20480")

    def test_only_peers_on_the_relay_host_are_pinned_off_its_cpu(self) -> None:
        relay = HostConfig(ssh="me@relay.example", workdir="/tmp/runs")
        peer = HostConfig(ssh="me@peer.example", binary="/usr/bin/moq-bench", workdir="/tmp/runs")
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("run"),
            relay_args=(),
            relay_cpu=2,
            hosts=Hosts(relay=relay, publisher=relay, subscriber=peer),
        )

        command = commands(config, placement_for(config), (0, 1, 3, 4, 5, 7))

        self.assertEqual(command.relay[:3], ("taskset", "-c", "2"))
        self.assertEqual(command.publisher[:3], ("taskset", "-c", "0-1,3-5,7"))
        self.assertEqual(command.subscriber[0], "/usr/bin/moq-bench")

    def test_relay_cpu_reads_one_cpu_or_a_list(self) -> None:
        def pinned(value: object) -> tuple[int, ...] | None:
            config = ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), relay_cpu=value)
            return config.relay_cpu

        self.assertEqual(pinned(3), (3,))
        self.assertEqual(pinned("3-6"), (3, 4, 5, 6))
        self.assertEqual(pinned("7, 2,4-5,4"), (2, 4, 5, 7))
        self.assertEqual(pinned([5, 3]), (5, 3))
        for bad in ("5-3", "-1", "", "a"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                pinned(bad)
        config = ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), relay_cpu="3-10")
        command = commands(config, placement_for(config))
        self.assertEqual(command.relay[:3], ("taskset", "-c", "3-10"))

    def test_peer_cpus_exclude_a_pinned_relay_cpu_on_its_host(self) -> None:
        def peer_cpus(allowed: set[int], **overrides: object) -> tuple[int, ...] | None:
            config = ExperimentConfig(protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=(), **overrides)
            placement = placement_for(config)
            with mock.patch.object(type(placement.relay), "cpus", mock.AsyncMock(return_value=frozenset(allowed))):
                return asyncio.run(placement.peer_cpus())

        self.assertEqual(peer_cpus({0, 1, 2, 3}, relay_cpu=1), (0, 2, 3))
        self.assertEqual(peer_cpus({0, 1, 2, 3, 4}, relay_cpu="1-2,4"), (0, 3))
        self.assertIsNone(peer_cpus({0, 1, 2, 3}))
        remote = HostConfig(ssh="me@peer.example", binary="/usr/bin/moq-bench")
        separate = Hosts(publisher=remote, subscriber=remote)
        self.assertIsNone(peer_cpus({0, 1}, relay_cpu=1, hosts=separate, relay_url="https://relay:4443"))
        with self.assertRaisesRegex(CaptureError, "relay_cpu 1-2 includes CPUs .* does not allow"):
            peer_cpus({0, 1}, relay_cpu="1-2")
        with self.assertRaisesRegex(CaptureError, "no CPU besides relay_cpu 0"):
            peer_cpus({0}, relay_cpu=0)

    def test_custom_relay_arguments_expand_run_paths(self) -> None:
        config = ExperimentConfig(
            protocol=PROTOCOL,
            output=pathlib.Path("configured"),
            relay_args=("--port", "{port}", "--certificate_file", "{certificate}", "--version", "{protocol}"),
            port=19667,
        )

        relay = commands(config, placement_for(config, pathlib.Path("actual"))).relay

        self.assertEqual(relay[1:3], ("--port", "19667"))
        self.assertEqual(relay[4], "actual/relay.crt")
        self.assertEqual(relay[6], PROTOCOL)

    def test_qlog_arguments_follow_the_qlog_switch(self) -> None:
        config = ExperimentConfig(
            protocol=PROTOCOL, output=pathlib.Path("run"), relay_args=("--x",), relay_qlog_args=("--qlog-dir", "{qlog}")
        )
        placement = placement_for(config, pathlib.Path("actual"))
        self.assertEqual(commands(config, placement).relay[1:], ("--x",))

        config = config.model_copy(update={"qlog": True})
        self.assertEqual(commands(config, placement).relay[1:], ("--x", "--qlog-dir", "actual/qlog"))

    def test_readiness_gauges_match_whole_values(self) -> None:
        connected = experiment._gauge("connections", 1)
        self.assertTrue(connected("INFO stats connections=1 subscriptions=0"))
        self.assertFalse(connected("INFO stats connections=10 subscriptions=0"))

    def test_sudo_reads_a_password_from_stdin_only_when_one_is_given(self) -> None:
        with mock.patch.object(tcpdump, "_sudo_password", None):
            self.assertEqual(tcpdump.sudo(), (["sudo", "-n"], None))
        with mock.patch.object(tcpdump, "_sudo_password", "s3cret"):
            self.assertEqual(tcpdump.sudo(), (["sudo", "-S", "-p", ""], b"s3cret\n"))

    def test_the_sudo_password_leaves_the_environment(self) -> None:
        with (
            mock.patch.dict(tcpdump.os.environ, {tcpdump.SUDO_PASSWORD_ENVIRONMENT: "s3cret"}),
            mock.patch.object(tcpdump, "_sudo_password", None),
        ):
            self.assertEqual(tcpdump.take_sudo_password(), "s3cret")
            self.assertNotIn(tcpdump.SUDO_PASSWORD_ENVIRONMENT, tcpdump.os.environ)
            self.assertEqual(tcpdump.take_sudo_password(), "s3cret")
