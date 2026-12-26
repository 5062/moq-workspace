"""In-relay latency (quic_full_span, read to send) p50/p99 vs subscribers, publisher on stark01."""

import pathlib
import statistics

from matplotlib import pyplot as plt

from moq_trace.analysis.artifact import open_artifact

root = pathlib.Path(__file__).parent
subs = (1, 25, 50, 75, 100)
# Categorical slots 1-4 of the dataviz reference palette, fixed order.
configs = [
    ("x86 kernel", "arch-x86-subscribers-stark", "moq-dev-moq", "#2a78d6", "o"),
    ("x86 DPDK", "arch-x86-subscribers-stark", "moq-dev-moq-dpdk", "#eb6834", "s"),
    ("Arm kernel", "arch-arm-subscribers-stark", "moq-dev-moq", "#1baf7a", "^"),
    ("Arm DPDK", "arch-arm-subscribers-stark", "moq-dev-moq-dpdk-bf3", "#eda100", "D"),
]
# Repeated 75-subscriber runs; the line takes the median with the sweep's run.
repeats = ("arch-arm-75-repeat", "arch-arm-75-repeat2", "arch-arm-75-repeat3", "arch-arm-75-repeat4")


def quantiles(db: pathlib.Path) -> tuple[float, float]:
    with open_artifact(db) as a:
        return a.connection.execute(
            "SELECT quantile_cont(value_ns, 0.5) / 1e6, quantile_cont(value_ns, 0.99) / 1e6 "
            "FROM metrics.samples WHERE metric = 'quic_full_span'"
        ).fetchone()


fig, axes = plt.subplots(1, 2, figsize=(12, 4.5), sharex=True)
for name, bench, relay, color, marker in configs:
    q = [quantiles(root / f"{bench}/{relay}/subscribers-{n}/analysis.duckdb") for n in subs]
    extra = [quantiles(db) for r in repeats if bench.startswith("arch-arm") and (db := root / r / relay / "analysis.duckdb").exists()]
    at75 = [q[subs.index(75)], *extra]
    for col, ax in enumerate(axes):
        line = [v[col] for v in q]
        line[subs.index(75)] = statistics.median(v[col] for v in at75)
        ax.plot(subs, line, color=color, marker=marker, markersize=6, lw=2, label=name)
for ax, stat in zip(axes, ("p50", "p99"), strict=True):
    ax.set_title(stat, fontsize=10, loc="left")
    ax.set_xticks(subs)
    ax.set_xlabel("subscribers")
    ax.set_ylabel("in-relay latency (ms)")
    ax.set_ylim(bottom=0)
    ax.grid(alpha=0.25)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
axes[0].legend(frameon=False)
fig.suptitle(
    "moq-dev relay, read-to-send latency per object copy (16 KiB, 30 fps)\n"
    "Arm at 75 subscribers: median of repeated runs (kernel 5, DPDK 2)",
    fontsize=11,
)
fig.tight_layout()
fig.savefig(root / "arch-relay-latency.png", dpi=150)
