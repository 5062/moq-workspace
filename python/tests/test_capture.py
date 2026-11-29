from __future__ import annotations

import json
import pathlib
import tempfile
import time
import unittest
from unittest import mock

from run_support import FakeRemote, command_set, peer, placement_for

from moq_trace.errors import CaptureError
from moq_trace.manifest import MANIFEST, read_manifest
from moq_trace.metadata import CommandSet
from moq_trace.run import capture, experiment, monitoring, placement, sysctl, tcpdump
from moq_trace.run.config import ExperimentConfig, HostConfig, Hosts, Sync
from moq_trace.run.experiment import ExperimentError


class PacketCaptureTests(unittest.IsolatedAsyncioTestCase):
    async def test_the_sudo_password_reaches_the_capture_only_on_stdin(self) -> None:
        host = mock.Mock(user="me")
        host.start = mock.AsyncMock()
        with mock.patch.object(tcpdump, "_sudo_password", "s3cret"):
            await tcpdump.start_packet_capture(host, "/tmp/capture", 4443, pathlib.Path("tcpdump.log"))

        name, argv, cwd, _log = host.start.call_args.args
        self.assertEqual((name, cwd), ("tcpdump", "/tmp/capture"))
        self.assertEqual(host.start.call_args.kwargs["stdin"], b"s3cret\n")
        self.assertNotIn("s3cret", " ".join(argv))
        self.assertEqual(argv[argv.index("-w") + 1], "/tmp/capture/relay.pcap")
        self.assertEqual(argv[argv.index("-Z") + 1], "me")

    async def test_the_sudo_password_reaches_sysctl_only_on_stdin(self) -> None:
        host = mock.Mock()
        host.start = mock.AsyncMock()
        host.start.return_value.wait = mock.AsyncMock(return_value=0)
        with mock.patch.object(tcpdump, "_sudo_password", "s3cret"):
            await sysctl.set_socket_buffers(host, sysctl.RUN_BUFFERS, "/tmp/run", pathlib.Path("sysctl.log"))

        _name, argv, _cwd, _log = host.start.call_args.args
        self.assertEqual(host.start.call_args.kwargs["stdin"], b"s3cret\n")
        self.assertNotIn("s3cret", " ".join(argv))
        self.assertEqual(argv[4:7], ["sysctl", "-w", "net.core.rmem_default=8388608"])

    async def test_each_socket_buffer_is_read_by_name_so_it_can_be_restored(self) -> None:
        host = mock.Mock(run=mock.AsyncMock(return_value="1\n2\n3\n4\n"))
        sizes = await sysctl.socket_buffers(host)

        self.assertEqual(sizes, {"rmem_default": 1, "rmem_max": 2, "wmem_default": 3, "wmem_max": 4})
        self.assertEqual(sysctl.sysctl_command(sizes, ["sudo", "-n"])[-1], "net.core.wmem_max=4")

    def test_relay_socket_drops_sum_every_socket_on_its_port(self) -> None:
        header = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout"
        header += " inode ref pointer drops\n"
        rest = "07 00000000:00000000 00:00000000 00000000 1000 0 11 2 0000000000000000"
        v6 = "00000000000000000000000000000000"
        tables = (
            f"{header} 1: 0100007F:115B 00000000:0000 {rest} 3\n 2: 0100007F:0035 00000000:0000 {rest} 9\n"
            f"{header} 1: {v6}:115B {v6}:0000 {rest} 490\n"
        )
        self.assertEqual(capture.udp_drops(tables, 4443), 493)
        with self.assertRaisesRegex(CaptureError, "no UDP socket is bound to port 4444"):
            capture.udp_drops(tables, 4444)


class MonitoringClockTests(unittest.IsolatedAsyncioTestCase):
    async def test_a_host_offset_is_its_clock_minus_the_relays(self) -> None:
        def host(ahead_ns: int) -> mock.Mock:
            async def read(_script: str) -> str:
                return str(time.clock_gettime_ns(time.CLOCK_MONOTONIC) + ahead_ns)

            stand_in = mock.Mock(python="python3", run=read)
            stand_in.name = "host"
            return stand_in

        relay, peer = host(5_000_000_000), host(12_000_000_000)
        where = mock.Mock(relay=relay, host={"relay": relay, "subscriber": peer}.__getitem__)
        config = ExperimentConfig(
            output=pathlib.Path("run"), relay_args=(), protocol="moq-transport-16", monitor_resources=False
        )
        monitor = monitoring.Monitoring(config, where, {"relay": mock.Mock(pid=1), "subscriber": mock.Mock(pid=2)})
        await monitor.start()

        relay_entry, peer_entry = monitor.hosts
        self.assertEqual(relay_entry.offset_ns, 0)
        self.assertAlmostEqual(peer_entry.offset_ns, 7_000_000_000, delta=peer_entry.uncertainty_ns)


class CaptureTests(unittest.IsolatedAsyncioTestCase):
    """Run the capture with local stand-in roles and recorded remote hosts."""

    async def asyncSetUp(self) -> None:
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(mock.patch.object(placement, "RemoteHost", FakeRemote))
        self.buffers = self.enterContext(mock.patch.object(capture, "set_socket_buffers", autospec=True))
        self.original = {"rmem_max": 1}
        self.enterContext(mock.patch.object(capture, "socket_buffers", autospec=True, return_value=self.original))

    def _config(self, **overrides) -> ExperimentConfig:
        fields = {
            "output": self.root / "run",
            "relay_args": (),
            "protocol": "moq-transport-16",
            "warmup_seconds": 0,
            "duration_seconds": 0.2,
            "cooldown_seconds": 0,
        }
        fields.update(overrides)
        return ExperimentConfig(**fields)

    def _remote(self, name: str, **fields) -> HostConfig:
        return HostConfig(ssh=f"me@{name}", workdir=str(self.root / name), **fields)

    async def _capture(self, config: ExperimentConfig, command: CommandSet | None = None):
        config.output.mkdir()
        where = placement_for(config)
        return where, await experiment._capture(config, command or command_set(subscribers=config.subscribers), where)

    async def test_a_local_capture_runs_the_full_interval_and_records_every_role(self) -> None:
        config = self._config(trace=False, subscribers=2)
        started = time.monotonic()
        _, result = await self._capture(config)

        self.assertGreaterEqual(time.monotonic() - started, 0.2)
        self.assertIsNone(result.trace)
        self.assertEqual(len(set(result.pids)), 3)
        self.assertEqual(result.pids[0], result.relay_pid)
        for role in ("relay", "subscriber", "publisher"):
            self.assertTrue((config.output / f"{role}.log").exists())

    async def test_a_traced_capture_tracks_local_peers(self) -> None:
        with mock.patch.object(capture, "LttngSession", autospec=True) as session_class:
            _, result = await self._capture(self._config())

        session = session_class.return_value
        self.assertEqual(result.trace, self._config().output / "trace")
        session.start.assert_awaited_once_with([result.relay_pid], None)
        self.assertEqual(session.track.await_args_list, [mock.call(result.pids[1]), mock.call(result.pids[2])])
        session.finish.assert_awaited_once()

    async def test_resource_collectors_record_local_and_remote_processes_and_stop_cleanly(self) -> None:
        config = self._config(
            trace=False,
            monitor_peers=True,
            monitor_goodput=False,
            monitor_interval_seconds=0.05,
            hosts=Hosts(subscriber=self._remote("peer")),
            relay_url="https://relay:4443",
        )
        _, result = await self._capture(config)
        manifest = json.loads(result.monitoring.read_text())
        self.assertEqual(len(manifest["hosts"]), 2)
        sampled = set()
        for host in manifest["hosts"]:
            rows = [json.loads(line) for line in (config.output / host["resources"]).read_text().splitlines()]
            sampled.update(row["role"] for row in rows)
            self.assertGreaterEqual(len(rows), 2)
            self.assertTrue(all(host["roles"][row["role"]] == row["pid"] for row in rows))
        self.assertEqual(sampled, {"relay", "publisher", "subscriber"})
        self.assertGreater(manifest["end_ns"], manifest["start_ns"])

    async def test_monitoring_can_be_disabled_for_overhead_controls(self) -> None:
        config = self._config(trace=False, monitor_resources=False, monitor_goodput=False)
        _, result = await self._capture(config)
        self.assertIsNone(result.monitoring)
        self.assertFalse(list(config.output.glob("resources-*.jsonl")))

    async def test_a_failed_recording_open_closes_the_partial_session(self) -> None:
        with mock.patch.object(capture, "LttngSession", autospec=True) as session_class:
            session = session_class.return_value
            session.open.side_effect = CaptureError("channel creation failed")
            with self.assertRaisesRegex(CaptureError, "channel creation failed"):
                await self._capture(self._config())
            session.close.assert_awaited_once()
            session.start.assert_not_awaited()

    async def test_workload_failure_closes_recorders_without_publishing_a_manifest(self) -> None:
        config = self._config(capture_packets=True, duration_seconds=5)
        packet_capture = mock.Mock(stop=mock.AsyncMock())
        with (
            mock.patch.object(capture, "LttngSession", autospec=True) as session_class,
            mock.patch.object(capture, "start_packet_capture", mock.AsyncMock(return_value=packet_capture)),
        ):
            publisher = ("sh", "-c", "echo connections=1; sleep 0.1; exit 0")
            with self.assertRaisesRegex(ExperimentError, "publisher exited"):
                await self._capture(config, command_set(publisher=publisher))
            session_class.return_value.close.assert_awaited_once()
            session_class.return_value.finish.assert_not_awaited()
            # SIGINT, which sudo relays; SIGKILL would orphan tcpdump.
            packet_capture.stop.assert_awaited_once_with(True)
            self.assertFalse((config.output / MANIFEST).exists())

    async def test_a_remote_subscriber_is_not_recorded(self) -> None:
        config = self._config(trace=False, hosts=Hosts(subscriber=self._remote("peer")), relay_url="https://r:4443")
        where, result = await self._capture(config)

        # The session records the relay's host, which the subscriber is not on.
        self.assertEqual(len(result.pids), 2)
        self.assertTrue(where.directory(where.subscriber).startswith(str(self.root / "peer")))

    async def test_a_remote_relay_is_traced_on_its_host_and_copied_back(self) -> None:
        # The host's environment applies under the profile's.
        host = self._remote("relay", env={"HOST_SETTING": "here", "RELAY_SETTING": "host"})
        config = self._config(hosts=Hosts(relay=host), qlog=True, relay_env={"RELAY_SETTING": "on"})
        with mock.patch.object(capture, "LttngSession", autospec=True) as session_class:
            relay = (
                "sh",
                "-c",
                'trap \'exit 0\' INT; echo "$QLOGDIR" "$RELAY_SETTING" "$HOST_SETTING"; echo listening; '
                "while :; do sleep 0.02; done",
            )
            where, result = await self._capture(config, command_set(relay=relay))

        relay_directory = where.directory(where.relay)
        session_class.assert_called_once_with(where.relay, f"{relay_directory}/trace")
        self.assertEqual(where.relay.scripts[1], f"mkdir -p {relay_directory} {relay_directory}/qlog")
        self.assertEqual(where.relay.fetched, [(relay_directory, ["trace", "qlog"])])
        self.assertEqual((config.output / "relay.log").read_text().splitlines()[0], f"{relay_directory}/qlog on here")
        # Neither peer shares the relay's host, so only the relay is recorded.
        self.assertEqual(result.pids, (result.relay_pid,))
        manifest = read_manifest(result.network)
        self.assertEqual((manifest.pcap, manifest.qlog_dir), (None, "qlog"))

    async def test_a_local_packet_capture_is_copied_into_the_run(self) -> None:
        tcpdump_process = mock.Mock()
        tcpdump_process.stop = mock.AsyncMock()

        async def start(host, directory, port, log):
            pathlib.Path(directory, "relay.pcap").write_bytes(b"pcap")
            log.write_text("1 packet captured\n1 packet received by filter\n0 packets dropped by kernel\n")
            return tcpdump_process

        config = self._config(trace=False, capture_packets=True)
        # The stand-in relay binds no socket, so its drop count is supplied.
        with (
            mock.patch.object(capture, "start_packet_capture", side_effect=start) as start_capture,
            mock.patch.object(capture, "udp_drops", return_value=7) as udp_drops,
        ):
            where, _ = await self._capture(config)

        host, directory, port, _log = start_capture.call_args.args
        self.assertEqual((host, directory, port), (where.relay, where.capture_directory(), config.port))
        # Once to finish the capture, then again by cleanup, which finds it stopped.
        self.assertEqual(tcpdump_process.stop.await_args_list, [mock.call(True)] * 2)
        self.assertEqual((config.output / "relay.pcap").read_bytes(), b"pcap")
        self.assertFalse(pathlib.Path(directory).exists())
        manifest = read_manifest(config.output / MANIFEST)
        self.assertEqual((manifest.pcap, manifest.capture_log), ("relay.pcap", "tcpdump.log"))
        self.assertEqual(manifest.key_logs, ("subscriber.keylog", "publisher.keylog"))
        self.assertEqual((udp_drops.call_args.args[1], manifest.relay_socket_drops), (config.port, 7))

    async def test_peers_log_their_tls_secrets_beside_a_packet_capture(self) -> None:
        tcpdump_process = mock.Mock()
        tcpdump_process.stop = mock.AsyncMock()

        async def start(host, directory, port, log):
            pathlib.Path(directory, "relay.pcap").write_bytes(b"pcap")
            log.write_text("1 packet captured\n1 packet received by filter\n0 packets dropped by kernel\n")
            return tcpdump_process

        config = self._config(
            trace=False, capture_packets=True, hosts=Hosts(subscriber=self._remote("peer")), relay_url="https://r:4443"
        )
        # Each peer reports where it was told to write its key log.
        subscriber = ("sh", "-c", "echo keylog=$SSLKEYLOGFILE; " + " ".join(command_set().subscriber[2:]))
        publisher = ("sh", "-c", "echo keylog=$SSLKEYLOGFILE; " + " ".join(command_set().publisher[2:]))
        with (
            mock.patch.object(capture, "start_packet_capture", side_effect=start),
            mock.patch.object(capture, "udp_drops", return_value=0),
        ):
            where, _ = await self._capture(config, command_set(subscriber=subscriber, publisher=publisher))

        remote = where.directory(where.subscriber)
        self.assertIn(f"keylog={remote}/subscriber.keylog", (config.output / "subscriber.log").read_text())
        self.assertIn(f"keylog={config.output}/publisher.keylog", (config.output / "publisher.log").read_text())
        self.assertIn((remote, ["subscriber.keylog"]), where.subscriber.fetched)

    async def test_every_host_gets_run_buffers_before_the_relay_and_its_own_back_after_the_peers(self) -> None:
        config = self._config(trace=False, hosts=Hosts(subscriber=self._remote("peer")), relay_url="https://r:4443")
        where, _ = await self._capture(config)

        sizes = [(call.args[0], call.args[1]) for call in self.buffers.call_args_list]
        run, original = sysctl.RUN_BUFFERS, self.original
        relay, peer = where.relay, where.subscriber
        self.assertEqual(sizes, [(relay, run), (peer, run), (peer, original), (relay, original)])

    async def test_the_publisher_stops_before_the_subscribers(self) -> None:
        stops = self.root / "stops"

        def role(name: str, gauges: str) -> tuple[str, ...]:
            body = f"trap 'echo {name} >> {stops}; exit 0' INT; echo {gauges}; while :; do sleep 0.02; done"
            return ("sh", "-c", body)

        publisher = role("publisher", "connections=1 subscriptions=0")
        subscriber = role("subscriber", "connections=1 subscriptions=1")
        await self._capture(self._config(trace=False), command_set(publisher=publisher, subscriber=subscriber))

        self.assertEqual(stops.read_text().split(), ["publisher", "subscriber"])

    async def test_a_startup_delay_replaces_the_log_marker(self) -> None:
        config = self._config(trace=False, relay_ready_log="", relay_startup_seconds=1)
        with self.assertRaisesRegex(CaptureError, "relay exited with status 5 during startup"):
            await self._capture(config, command_set(relay=peer(exit_status=5)))

    async def test_a_peer_that_exits_early_fails_the_run_and_stops_the_rest(self) -> None:
        config = self._config(trace=False, duration_seconds=5)
        publisher = ("sh", "-c", "echo connections=1; sleep 0.1; exit 0")
        started = time.monotonic()
        with self.assertRaisesRegex(ExperimentError, "publisher exited with status 0 during the workload"):
            await self._capture(config, command_set(publisher=publisher))
        self.assertLess(time.monotonic() - started, 4)

    async def test_each_remote_checkout_syncs_once_with_its_roles_submodules(self) -> None:
        relay = HostConfig(ssh="me@relay.example", checkout="/srv/ws/relays/quiche", workdir="/tmp/runs")
        shared = HostConfig(ssh="me@relay.example", checkout="/srv/ws", workdir="/tmp/runs")
        peer = HostConfig(ssh="me@peer.example", checkout="/srv/ws", workdir="/tmp/runs")
        sync = Sync(
            repository="https://example.com/ws.git",
            revision="a" * 40,
            submodules=("toolkit",),
            relay_submodules=("relays/quiche", "toolkit"),
            relay_root="/srv/ws",
        )
        config = self._config(sync=sync, hosts=Hosts(relay=relay, publisher=shared, subscriber=peer))
        with mock.patch.object(FakeRemote, "build", autospec=True) as build:
            await placement_for(config).sync()

        synced = {(call.args[0].name, call.args[1]): call.args[2].splitlines()[-3] for call in build.await_args_list}
        # The publisher shares the relay's host and checkout, so that host syncs
        # once with the relay's submodules as well as its own.
        self.assertEqual(
            synced,
            {
                ("me@relay.example", "/srv/ws"): "git submodule update --init --recursive -- toolkit relays/quiche",
                ("me@peer.example", "/srv/ws"): "git submodule update --init --recursive -- toolkit",
            },
        )
        self.assertEqual({call.kwargs["what"] for call in build.await_args_list}, {"checkout"})

    async def test_a_relay_outside_the_synced_checkout_is_left_alone(self) -> None:
        relay = HostConfig(ssh="me@relay.example", checkout="/opt/relay", workdir="/tmp/runs")
        sync = Sync(repository="https://example.com/ws.git", revision="a" * 40)
        config = self._config(sync=sync, hosts=Hosts(relay=relay))
        with mock.patch.object(FakeRemote, "build", autospec=True) as build:
            await placement_for(config).sync()
            await placement_for(self._config(hosts=Hosts(relay=relay))).sync()
        build.assert_not_awaited()

    async def test_a_failed_checkout_says_to_push(self) -> None:
        peer = HostConfig(ssh="me@peer.example", checkout="/srv/ws", workdir="/tmp/runs")
        sync = Sync(repository="https://example.com/ws.git", revision="a" * 40)
        config = self._config(sync=sync, hosts=Hosts(publisher=peer), relay_url="https://relay:4443")
        failure = CaptureError("checkout on me@peer.example failed with status 128; see sync.log")
        with mock.patch.object(FakeRemote, "build", autospec=True, side_effect=failure):
            with self.assertRaisesRegex(CaptureError, "status 128; see sync.log. .*so push them first"):
                await placement_for(config).sync()

    async def test_building_runs_once_per_host_and_checkout(self) -> None:
        relay = HostConfig(ssh="me@relay.example", checkout="/srv/relay", workdir="/tmp/runs")
        peer = HostConfig(ssh="me@peer.example", checkout="/srv/moq-trace", workdir="/tmp/runs")
        config = self._config(
            relay_build="make relay",
            bench_build="make peers",
            hosts=Hosts(relay=relay, publisher=peer, subscriber=peer),
        )
        with mock.patch.object(FakeRemote, "build", autospec=True) as build:
            await placement_for(config).build()

        self.assertEqual(
            [call.args[1:3] for call in build.await_args_list],
            [("/srv/relay", "make relay"), ("/srv/moq-trace", "make peers")],
        )

    async def test_a_remote_host_without_a_build_command_is_rejected(self) -> None:
        relay = HostConfig(ssh="me@relay.example", checkout="/srv/relay")
        with self.assertRaisesRegex(CaptureError, "no build command for the relay.*set relay_build"):
            await placement_for(self._config(hosts=Hosts(relay=relay))).build()
        peer = HostConfig(ssh="me@peer.example", checkout="/srv/moq-trace")
        with self.assertRaisesRegex(CaptureError, "no build command for the publisher.*set bench_build"):
            await placement_for(self._config(hosts=Hosts(publisher=peer), relay_url="https://relay:4443")).build()

    async def test_every_host_is_connected_once(self) -> None:
        relay = HostConfig(ssh="me@relay.example")
        peer = HostConfig(ssh="me@peer.example")
        config = self._config(hosts=Hosts(relay=relay, publisher=peer, subscriber=peer))
        with mock.patch.object(FakeRemote, "connect", autospec=True) as connect:
            await placement_for(config).connect()

        self.assertEqual(
            sorted(call.args[0].name for call in connect.await_args_list), ["me@peer.example", "me@relay.example"]
        )
