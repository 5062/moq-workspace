"""Four-way table: arch x socket x subscribers, from the two arch-* benches."""

import json
import pathlib
import sys

from moq_trace.analysis.artifact import open_artifact

root = pathlib.Path(sys.argv[1])
configs = [
    ("x86", "kernel", "arch-x86-subscribers/moq-dev-moq"),
    ("x86", "DPDK", "arch-x86-subscribers/moq-dev-moq-dpdk"),
    ("Arm", "kernel", "arch-arm-subscribers/moq-dev-moq"),
    ("Arm", "DPDK", "arch-arm-subscribers/moq-dev-moq-dpdk-bf3"),
]
print("| arch | socket | subs | e2e p50 ms | e2e p99 ms | e2e p99.9 ms | relay p50 µs | relay p99 µs | relay CPU cores | goodput Mbit/s | expected |")
print("|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|")
for arch, socket, rel in configs:
    for subs in (1, 25, 50, 75, 100):
        run = root / rel / f"subscribers-{subs}"
        if not (run / "monitoring-summary.json").exists():
            continue
        s = json.loads((run / "monitoring-summary.json").read_text())
        lat = s["latency"][0] if s["latency"] else {}
        cpu = next(r["mean_cpu_cores"] for r in s["resources"] if r["role"] == "relay")
        with open_artifact(run / "analysis.duckdb") as a:
            p50, p99 = a.connection.execute(
                "SELECT quantile_cont(value_ns, 0.5) / 1e3, quantile_cont(value_ns, 0.99) / 1e3 "
                "FROM metrics.samples WHERE metric = 'quic_full_span'"
            ).fetchone()
        expected = subs * 16384 * 30 * 8 / 1e6
        ms = lambda k: f"{lat[k] / 1e6:.2f}" if k in lat else "–"  # noqa: E731
        print(
            f"| {arch} | {socket} | {subs} | {ms('p50_ns')} | {ms('p99_ns')} | {ms('p999_ns')} | {p50:.0f} | {p99:.0f} "
            f"| {cpu:.2f} | {s['total_goodput_bytes_per_second'] * 8 / 1e6:.1f} | {expected:.1f} |"
        )
