"""Fixtures for tests of the eibd client protocol (the `knxd_tcp` TCP server).

`eibd_server` starts one knxd with a `knxd_tcp` server on port 0 (its real port is
reported in the log, like the tunnelling fixtures) and a `dummy:` backend. Tests
then speak the eibd client protocol to it over TCP, from `eibd_wire`.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

import pytest

if TYPE_CHECKING:
    from collections.abc import Callable
    from pathlib import Path

    from ..conftest import Processes

    # The fixture returns the port of the knxd_tcp server and the process manager,
    # so tests can check whether knxd is still running after a malicious message.
    EibdServer = tuple[int, Processes]


@pytest.fixture
async def eibd_server(procs: Processes, tmp_path: Path, tool: Callable[[str], str]) -> EibdServer:
    lines = [
        "[main]",
        "name = eibd-test",
        "addr = 1.1.1",
        "client-addrs = 1.1.200:4",
        "connections = server,dummy",
        "debug = debug",
        "",
        "[debug]",
        "error-level = info",
        "",
        "[dummy]",
        "driver = dummy",
        "",
        "[server]",
        "server = knxd_tcp",
        "port = 0",
    ]
    config = tmp_path / "knxd.ini"
    config.write_text("\n".join(lines) + "\n")
    await procs.spawn("knxd", [tool("knxd"), str(config)])
    ports = await procs.wait_for_ports("knxd", ["server"])
    return ports["server"], procs
