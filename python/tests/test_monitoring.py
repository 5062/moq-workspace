from __future__ import annotations

import json
import os
import pathlib
import tempfile
import threading
import unittest

import duckdb

from moq_trace.analysis import monitoring, sql
from moq_trace.analysis.network import capture_statistics
from moq_trace.capture import resources
from moq_trace.errors import TraceError
from moq_trace.manifest import MonitoringHost, MonitoringManifest, ResourceSample
from moq_trace.plot.monitoring import plot_monitoring, plot_sweep


class MonitoringTests(unittest.TestCase):
    def setUp(self):
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.db = self.enterContext(duckdb.connect(":memory:"))
        self.db.execute(sql.read("monitoring/schema"))
        self.path = self.root / "monitoring.json"
        manifest = MonitoringManifest(
            hosts=(
                MonitoringHost(
                    host="relay",
                    roles={"relay": 10},
                    resources="resources.jsonl",
                    resource_roles=("relay",),
                    offset_ns=0,
                    uncertainty_ns=0,
                ),
                MonitoringHost(
                    host="peer", roles={"subscriber": 10}, offset_ns=100_000_000_000, uncertainty_ns=1_000_000
                ),
            ),
            start_ns=1_000_000_000,
            end_ns=5_000_000_000,
            interval_seconds=1.0,
            subscribers=2,
            goodput=True,
        )
        self.path.write_text(manifest.model_dump_json())
        self.samples = [
            dict(
                schema_version=2,
                role="relay",
                pid=10,
                start_ticks=123,
                monotonic_ns=second * 1_000_000_000,
                clock_ticks=100,
                user_ticks=second * 100,
                system_ticks=second * 50,
                rss_bytes=second * 1024,
                threads=[
                    dict(tid=10, name="relay", start_ticks=123, user_ticks=second * 60, system_ticks=0),
                    dict(tid=11, name="worker", start_ticks=124, user_ticks=second * 40, system_ticks=second * 50),
                    # Starts after the first samples, so it has fewer intervals.
                    *(
                        [dict(tid=12, name="late", start_ticks=300, user_ticks=second * 10, system_ticks=0)]
                        if second >= 3
                        else []
                    ),
                ],
            )
            for second in (0, 1, 3, 5, 6)
        ]
        self.deliveries = [
            dict(
                schema_version=1,
                monotonic_ns=(100 + second) * 1_000_000_000,
                pid=10,
                connection=connection,
                bytes=second * 1000 * (connection + 1),
                objects=second * 10 * (connection + 1),
            )
            for second in (0, 1, 3, 5, 6)
            for connection in (0, 1)
        ]
        # Cumulative histograms; the 3 ms bucket first appears inside the window.
        self.latencies = [
            dict(
                schema_version=3,
                monotonic_ns=(100 + second) * 1_000_000_000,
                pid=10,
                connections=connections,
                buckets=buckets,
            )
            for second in (1, 3, 5, 6)
            for connections, buckets in (
                ("even", [[1_000_000, 10 * second, 0]]),
                ("odd", [[2_000_000, second, second]] + ([[3_000_000, 1, 1]] if second >= 5 else [])),
            )
        ]

    def _ingest(self):
        (self.root / "resources.jsonl").write_text("".join(json.dumps(row) + "\n" for row in self.samples))
        (self.root / "subscriber.log").write_text(
            "readiness log\n"
            + "".join("MOQ_BENCH_DELIVERY " + json.dumps(row) + "\n" for row in self.deliveries)
            + "".join("MOQ_BENCH_LATENCY " + json.dumps(row) + "\n" for row in self.latencies)
        )
        monitoring.ingest(
            self.db,
            self.path,
            monitoring.read_manifest(self.path),
            origin_ns=0,
            start_ns=1_000_000_000,
            end_ns=5_000_000_000,
            subscribers=2,
        )

    def test_real_intervals_process_identity_remote_clock_fanout_and_offline_plot(self):
        self._ingest()
        row = self.db.execute(
            "SELECT covered_seconds, user_cpu_seconds, system_cpu_seconds, mean_cpu_cores, "
            "sampled_max_rss_bytes, rss_growth_bytes FROM monitoring.resource_summary"
        ).fetchone()
        self.assertEqual(row, (4.0, 4.0, 2.0, 1.5, 5120, 4096))
        row = self.db.execute(
            "SELECT sampled_threads, busiest_thread_mean_cpu_cores, busiest_thread_max_cpu_cores "
            "FROM monitoring.resource_summary"
        ).fetchone()
        self.assertEqual(row, (3, 0.9, 0.9))
        rows = self.db.execute(
            "SELECT tid, name, covered_seconds, mean_cpu_cores FROM monitoring.thread_summary ORDER BY tid"
        ).fetchall()
        self.assertEqual(rows, [(10, "relay", 4.0, 0.6), (11, "worker", 4.0, 0.9), (12, "late", 2.0, 0.1)])
        rows = self.db.execute(
            "SELECT connection, covered_seconds, bytes, objects, bytes_per_second "
            "FROM monitoring.delivery_summary ORDER BY connection"
        ).fetchall()
        self.assertEqual(rows, [(0, 4.0, 4000, 40, 1000.0), (1, 4.0, 8000, 80, 2000.0)])
        output = self.root / "monitoring.png"
        plot_monitoring(output, "test", self.db)
        self.assertGreater(output.stat().st_size, 1000)
        monitoring.write_summary(self.path)
        summary = json.loads((self.root / "monitoring-summary.json").read_text())
        self.assertEqual(summary["total_goodput_bytes_per_second"], 3000.0)

    def _share_publisher_host(self):
        manifest = monitoring.read_manifest(self.path)
        relay, peer = manifest.hosts
        peer = peer.model_copy(update={"roles": {"publisher": 11, "subscriber": 10}})
        self.path.write_text(manifest.model_copy(update={"hosts": (relay, peer)}).model_dump_json())

    def _clear(self):
        for table in ("window", "hosts", "resources", "threads", "deliveries", "latencies"):
            self.db.execute(f"DELETE FROM monitoring.{table}")

    def test_latency_is_kept_only_when_publisher_shares_the_clock(self):
        self._ingest()
        self.assertEqual(self.db.execute("SELECT count(*) FROM monitoring.latencies").fetchone(), (0,))
        self._clear()
        self._share_publisher_host()
        self._ingest()
        rows = self.db.execute(
            "SELECT connections, objects, covered_seconds, frames, p50_ns, p90_ns, p99_ns, p999_ns, max_ns "
            "FROM monitoring.latency_summary ORDER BY connections, objects"
        ).fetchall()
        self.assertEqual(
            rows,
            [
                ("all", "all", 4.0, 45, 1_000_000, 2_000_000, 3_000_000, 3_000_000, 3_000_000),
                ("all", "keyframe", 4.0, 5, 2_000_000, 3_000_000, 3_000_000, 3_000_000, 3_000_000),
                ("all", "other", 4.0, 40, 1_000_000, 1_000_000, 1_000_000, 1_000_000, 1_000_000),
                ("even", "all", 4.0, 40, 1_000_000, 1_000_000, 1_000_000, 1_000_000, 1_000_000),
                ("even", "other", 4.0, 40, 1_000_000, 1_000_000, 1_000_000, 1_000_000, 1_000_000),
                ("odd", "all", 4.0, 5, 2_000_000, 3_000_000, 3_000_000, 3_000_000, 3_000_000),
                ("odd", "keyframe", 4.0, 5, 2_000_000, 3_000_000, 3_000_000, 3_000_000, 3_000_000),
            ],
        )

    def test_sweep_figure_renders_from_summaries(self):
        self._share_publisher_host()
        self._ingest()
        monitoring.write_summary(self.path)
        summary = self.root / "monitoring-summary.json"
        output = self.root / "plots/subscribers.png"
        plot_sweep(output, "test", "subscribers", [(4, summary, 4000.0), (1, summary, 1000.0)])
        self.assertGreater(output.stat().st_size, 1000)

    def test_latency_reset_and_missing_histograms_are_rejected(self):
        self._share_publisher_host()
        self.latencies[4]["buckets"] = [[1_000_000, 1, 0]]
        with self.assertRaisesRegex(TraceError, "latency time/counters"):
            self._ingest()
        self._clear()
        self.latencies = []
        with self.assertRaisesRegex(TraceError, "missing latency"):
            self._ingest()

    def test_counter_reset_and_pid_reuse_are_rejected(self):
        for field, value in (("user_ticks", 0), ("start_ticks", 999), ("monotonic_ns", 1_000_000_000)):
            with self.subTest(field=field):
                old = self.samples[2][field]
                self.samples[2][field] = value
                with self.assertRaisesRegex(TraceError, "identity|monotonic"):
                    self._ingest()
                self.samples[2][field] = old
                for table in ("window", "hosts", "resources", "threads", "deliveries"):
                    self.db.execute(f"DELETE FROM monitoring.{table}")

    def test_thread_counter_reset_duplicate_and_missing_main_thread_are_rejected(self):
        cases = (
            (lambda threads: threads[1].update(user_ticks=0), "thread counters"),
            (lambda threads: threads.append(dict(threads[1])), "duplicated"),
            (lambda threads: threads.pop(0), "main thread"),
        )
        for change, message in cases:
            with self.subTest(message=message):
                old = [dict(thread) for thread in self.samples[2]["threads"]]
                change(self.samples[2]["threads"])
                with self.assertRaisesRegex(TraceError, message):
                    self._ingest()
                self.samples[2]["threads"] = old
                for table in ("window", "hosts", "resources", "threads", "deliveries"):
                    self.db.execute(f"DELETE FROM monitoring.{table}")

    def test_collector_reads_its_own_threads(self):
        stopped = threading.Event()
        worker = threading.Thread(target=stopped.wait, name="moq-test-worker")
        worker.start()
        try:
            row = ResourceSample.model_validate_json(json.dumps(resources.sample("relay", os.getpid())))
        finally:
            stopped.set()
            worker.join()
        self.assertIn(os.getpid(), [thread.tid for thread in row.threads])
        self.assertIn("moq-test-worker"[:15], [thread.name for thread in row.threads])

    def test_unknown_schema_fields_and_missing_connection_are_rejected(self):
        self.samples[0]["unknown"] = 1
        with self.assertRaisesRegex(TraceError, "Extra inputs"):
            self._ingest()
        self.samples[0].pop("unknown")
        for table in ("window", "hosts", "resources", "threads", "deliveries"):
            self.db.execute(f"DELETE FROM monitoring.{table}")
        self.deliveries = [row for row in self.deliveries if row["connection"] == 0]
        with self.assertRaisesRegex(TraceError, "missing delivered"):
            self._ingest()

    def test_capture_drops_are_separate_and_missing_interface_is_unknown(self):
        path = self.root / "tcpdump.log"
        path.write_text("10 packets captured\n12 packets received by filter\n2 packets dropped by kernel\n")
        self.assertEqual(
            capture_statistics(path), dict(captured=10, received_by_filter=12, kernel_drops=2, interface_drops=None)
        )
        path.write_text("tcpdump did not finish\n")
        with self.assertRaisesRegex(TraceError, "did not exit cleanly"):
            capture_statistics(path)
