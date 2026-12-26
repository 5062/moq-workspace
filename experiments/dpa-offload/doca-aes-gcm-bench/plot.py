"""Plot the DOCA AES-GCM benchmark results (scripts/doca-aes-gcm-bench.c, BF3, 1200 B, CPU 3)."""

import pathlib
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

OUT = pathlib.Path(sys.argv[1])
OUT.mkdir(parents=True, exist_ok=True)

BLUE, ORANGE, AQUA = "#2a78d6", "#eb6834", "#1baf7a"
SURFACE, INK, INK2, GRID = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"

# 3 s run, one key.
DEPTH = [1, 4, 16, 64, 256]
DOCA_NS = [1847, 561, 330, 321, 322]
P50_US = [1.7, 2.1, 5.3, 21.6, 87.0]
P99_US = [1.9, 2.5, 5.6, 25.0, 92.3]
OPENSSL_NS = 1029

# 2 s runs, key rotated every packet.
KEYS = [1, 600, 4096, 16384]
KEY_OPENSSL = [1030, 1049, 1061, 1063]
KEY_D16 = [333, 324, 334, 335]
KEY_D64 = [332, 333, 351, 356]

plt.rcParams.update(
    {
        "figure.facecolor": SURFACE,
        "axes.facecolor": SURFACE,
        "axes.edgecolor": GRID,
        "axes.labelcolor": INK2,
        "axes.titlecolor": INK,
        "axes.titlesize": 12,
        "axes.titleweight": "bold",
        "axes.titlelocation": "left",
        "axes.grid": True,
        "axes.axisbelow": True,
        "grid.color": GRID,
        "grid.linewidth": 0.8,
        "xtick.color": INK2,
        "ytick.color": INK2,
        "font.size": 10,
        "lines.linewidth": 2,
        "lines.solid_capstyle": "round",
        "legend.frameon": False,
        "legend.labelcolor": INK2,
        "legend.handlelength": 4,
    }
)


def style(axis, xlabel, ylabel):
    axis.set_xlabel(xlabel)
    axis.set_ylabel(ylabel)
    for side in ("top", "right"):
        axis.spines[side].set_visible(False)
    axis.tick_params(length=0)


def line(axis, x, y, color, label, **kwargs):
    axis.plot(x, y, color=color, label=label, marker="o", markersize=7, markeredgecolor=SURFACE, markeredgewidth=2, **kwargs)


def depth_axis(axis):
    axis.set_xscale("log", base=2)
    axis.set_xticks(DEPTH, [str(d) for d in DEPTH])
    axis.minorticks_off()


# 1. CPU time per packet.
fig, axis = plt.subplots(figsize=(7, 4.2))
line(axis, DEPTH, DOCA_NS, BLUE, "DOCA AES-GCM engine")
axis.axhline(OPENSSL_NS, color=ORANGE, label="OpenSSL on the Arm core")
depth_axis(axis)
axis.set_ylim(0, 2000)
axis.set_title("CPU time per packet: the engine wins from 4 packets in flight")
style(axis, "Packets in flight (queue depth)", "Core time per 1200 B packet (ns)")
axis.annotate("1847 ns", (1, 1847), xytext=(8, 0), textcoords="offset points", va="center", color=INK)
axis.annotate("322 ns, 3.2× less CPU", (256, 322), xytext=(0, 12), textcoords="offset points", ha="right", color=INK)
axis.annotate("1029 ns", (256, OPENSSL_NS), xytext=(0, 6), textcoords="offset points", ha="right", color=INK)
axis.legend(loc="upper right", bbox_to_anchor=(1, 0.9))
fig.tight_layout()
fig.savefig(OUT / "cpu-per-packet.png", dpi=150)

# 2. Latency.
fig, axis = plt.subplots(figsize=(7, 4.2))
line(axis, DEPTH, P99_US, BLUE, "p99", linestyle=(0, (4, 2)))
line(axis, DEPTH, P50_US, BLUE, "p50")
depth_axis(axis)
axis.set_yscale("log")
axis.set_yticks([1, 2, 5, 10, 20, 50, 100], ["1", "2", "5", "10", "20", "50", "100"])
axis.minorticks_off()
axis.set_title("Engine latency per packet grows with queue depth")
style(axis, "Packets in flight (queue depth)", "Submit to completion (µs, log scale)")
for d, p50, p99 in zip(DEPTH, P50_US, P99_US):
    if d in (1, 16):
        axis.annotate(f"{p50:g} µs", (d, p50), xytext=(10, -12), textcoords="offset points", ha="left", color=INK)
axis.legend(loc="upper left", title="DOCA, 1200 B", title_fontsize=9)
fig.tight_layout()
fig.savefig(OUT / "latency.png", dpi=150)

# 3. Key rotation.
fig, axis = plt.subplots(figsize=(7, 4.2))
line(axis, KEYS, KEY_OPENSSL, ORANGE, "OpenSSL on the Arm core")
line(axis, KEYS, KEY_D64, AQUA, "DOCA, 64 in flight")
line(axis, KEYS, KEY_D16, BLUE, "DOCA, 16 in flight")
axis.set_xscale("log")
axis.set_xticks(KEYS, ["1", "600", "4,096", "16,384"])
axis.minorticks_off()
axis.set_ylim(0, 1200)
axis.set_title("Rotating keys per packet barely costs anything")
style(axis, "Distinct keys, rotated every packet (log scale)", "Core time per 1200 B packet (ns)")
axis.annotate("1063 ns", (16384, 1063), xytext=(0, 10), textcoords="offset points", ha="center", color=INK)
axis.annotate("356 ns", (16384, 356), xytext=(0, 10), textcoords="offset points", ha="center", color=INK)
axis.annotate("335 ns", (16384, 335), xytext=(0, -18), textcoords="offset points", ha="center", color=INK)
axis.axvline(600, color=INK2, linewidth=0.8)
axis.text(600, 1150, " 600 subscribers", color=INK2, va="top")
axis.legend(loc="center left", bbox_to_anchor=(0, 0.62))
fig.tight_layout()
fig.savefig(OUT / "key-rotation.png", dpi=150)

# Table view, so nothing depends on reading the marks.
rows = ["depth,doca_core_ns,openssl_core_ns,p50_us,p99_us"]
rows += [f"{d},{n},{OPENSSL_NS},{a},{b}" for d, n, a, b in zip(DEPTH, DOCA_NS, P50_US, P99_US)]
rows += ["", "keys,openssl_core_ns,doca_depth16_core_ns,doca_depth64_core_ns"]
rows += [f"{k},{o},{a},{b}" for k, o, a, b in zip(KEYS, KEY_OPENSSL, KEY_D16, KEY_D64)]
(OUT / "measurements.csv").write_text("\n".join(rows) + "\n")
print(*sorted(p.name for p in OUT.iterdir()))
