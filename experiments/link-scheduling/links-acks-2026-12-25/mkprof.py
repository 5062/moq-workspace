"""Temporary profiles for the acknowledgement test: one binary, MOQ_ACK_EVERY unset or set, pool and ordinary relay."""
import pathlib, re
def make(src, dst, every):
    t = pathlib.Path(f"profiles/{src}.toml").read_text()
    t, n = re.subn(r"(?m)^relay_build = .*$", 'relay_build = "sha256sum target/dpdk/release/moq-relay-ack && git -C ../../deps/quinn rev-parse HEAD"', t); assert n == 1
    t, n = re.subn(r"target/dpdk/release/moq-relay\"", 'target/dpdk/release/moq-relay-ack"', t); assert n == 1, n
    if every: t, n = re.subn(r"(?m)^relay_env = \{ ", f'relay_env = {{ MOQ_ACK_EVERY = "{every}", ', t); assert n == 1
    pathlib.Path(f"profiles/{dst}.toml").write_text(t)
make("moq-dev-moq-dpdk-bf3-fast", "gate-ack-usual", None)
make("moq-dev-moq-dpdk-bf3-fast", "gate-ack-10", "10,5")
make("moq-dev-moq-dpdk-bf3-fast", "gate-ack-40", "40,10")
make("moq-dev-moq-dpdk-bf3", "gate-ack-ord", None)
make("moq-dev-moq-dpdk-bf3", "gate-ack-ord-10", "10,5")
