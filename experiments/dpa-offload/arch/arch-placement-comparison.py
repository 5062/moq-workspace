"""In-relay latency (p50/p99 µs) per config and subscriber count, publisher on winterfell02 vs stark01."""
import pathlib, sys
from moq_trace.analysis.artifact import open_artifact
root = pathlib.Path(sys.argv[1])
configs = [("x86 kernel", "arch-x86-subscribers", "moq-dev-moq"), ("x86 DPDK", "arch-x86-subscribers", "moq-dev-moq-dpdk"),
           ("Arm kernel", "arch-arm-subscribers", "moq-dev-moq"), ("Arm DPDK", "arch-arm-subscribers", "moq-dev-moq-dpdk-bf3")]
q = """SELECT metric, quantile_cont(value_ns,0.5)/1e3, quantile_cont(value_ns,0.99)/1e3 FROM metrics.samples
       WHERE metric IN ('quic_full_span','quic_tail_gap') GROUP BY metric"""
def stats(db):
    if not db.exists(): return None
    with open_artifact(db) as a:
        return {m: (p50, p99) for m, p50, p99 in a.connection.execute(q).fetchall()}
fmt = lambda r, m: f"{r[m][0]:.0f} / {r[m][1]:.0f}" if r else "–"
print("| config | subs | full span: wf02 pub | full span: stark01 pub | after inbound: wf02 pub | after inbound: stark01 pub |")
print("|---|--:|--:|--:|--:|--:|")
for name, bench, relay in configs:
    for subs in (1, 25, 50, 75, 100):
        e2e, stark = (stats(root / f"{bench}{suffix}/{relay}/subscribers-{subs}/analysis.duckdb") for suffix in ("", "-stark"))
        if stark:
            print(f"| {name} | {subs} | {fmt(e2e,'quic_full_span')} | {fmt(stark,'quic_full_span')} | {fmt(e2e,'quic_tail_gap')} | {fmt(stark,'quic_tail_gap')} |")
