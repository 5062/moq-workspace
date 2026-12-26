"""moq-trace without the sysctl step, which needs a sudo password on the hosts: the relay's
DPDK socket has no kernel buffer, and the peers keep their host's default one."""
import sys
from moq_trace.run import capture, cli

async def leave(*_):
    pass

capture.set_socket_buffers = leave
sys.exit(cli.main())
