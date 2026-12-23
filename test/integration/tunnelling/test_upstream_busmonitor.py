"""Busmonitor frames from the tunnel server that knxd is a client of (the `ipt` driver).

The test plays the remote KNXnet/IP server. knxd passes the raw frame of an
L_Busmon.ind on to its busmonitor clients; for a text busmonitor it decodes the
frame first, so a malformed frame must not stop the daemon.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

import anyio
import pytest

from knxnet_wire import (
    CONNECT_REQUEST,
    CONNECT_RESPONSE,
    HOST_UDP,
    L_BUSMON_IND,
    TUNNEL_CONNECTION,
    TUNNELLING_ACK,
    Frame,
    decode,
    hpai,
    tunnel_request,
)

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable
    from pathlib import Path

    from anyio.abc import SocketStream, UDPSocket

    from ..conftest import Processes

WAIT = 10.0
CHANNEL = 1

# eibd client protocol: EIB_OPEN_BUSMONITOR_TEXT, sent and confirmed with the same message.
OPEN_BUSMONITOR_TEXT = bytes([0, 2, 0x00, 0x11])
EIB_BUSMONITOR_PACKET = bytes([0x00, 0x14])


def with_checksum(frame: bytes) -> bytes:
    checksum = 0xFF
    for octet in frame:
        checksum ^= octet
    return frame + bytes([checksum])


# TP1 frames from 1.1.5 to group 1/0/1: a one-bit write, and an extended frame that
# ends after the reserved length octet 0xFF.
GOOD_FRAME = with_checksum(bytes([0xBC, 0x11, 0x05, 0x08, 0x01, 0xE1, 0x00, 0x81]))
RESERVED_LENGTH_FRAME = with_checksum(bytes([0x3C, 0xE0, 0x11, 0x05, 0x08, 0x01, 0xFF]))


async def expect(sock: UDPSocket, service: int) -> tuple[str, int]:
    """Wait for a frame of `service` from knxd and return the sender's address."""
    with anyio.fail_after(WAIT):
        while True:
            data, address = await sock.receive()
            if decode(data).service == service:
                return address


async def read_exactly(stream: SocketStream, size: int) -> bytes:
    data = b""
    with anyio.fail_after(WAIT):
        while len(data) < size:
            data += await stream.receive(size - len(data))
    return data


async def monitor_text(stream: SocketStream) -> str:
    """The next text busmonitor message."""
    body = await read_exactly(stream, int.from_bytes(await read_exactly(stream, 2), "big"))
    assert body[:2] == EIB_BUSMONITOR_PACKET
    return body[2:].rstrip(b"\0").decode()


@pytest.fixture
def write_config(tmp_path: Path) -> Callable[[int], str]:
    def write(upstream_port: int) -> str:
        lines = [
            "[main]",
            "name = upstream-test",
            "addr = 1.1.1",
            "client-addrs = 1.1.200:4",
            "connections = server,upstream",
            "debug = debug",
            "",
            "[debug]",
            "error-level = info",
            "",
            "[server]",
            "server = knxd_tcp",
            "port = 0",
            "",
            "[upstream]",
            "driver = ipt",
            "ip-address = 127.0.0.1",
            f"dest-port = {upstream_port}",
        ]
        config = tmp_path / "knxd.ini"
        config.write_text("\n".join(lines) + "\n")
        return str(config)

    return write


@pytest.fixture
def monitor_upstream(
    procs: Processes, tool: Callable[[str], str], write_config: Callable[[int], str]
) -> Callable[[list[bytes], int], Awaitable[list[str]]]:
    """Return a function that sends cEMI frames to knxd and returns the next `count` text busmonitor messages."""

    async def run(cemi_frames: list[bytes], count: int) -> list[str]:
        async with await anyio.create_udp_socket(local_host="127.0.0.1") as upstream:
            port = upstream.extra_attributes[anyio.abc.SocketAttribute.local_port]()
            await procs.spawn("knxd", [tool("knxd"), write_config(port)])
            host, client_port = await expect(upstream, CONNECT_REQUEST)
            crd = bytes([4, TUNNEL_CONNECTION, 0x11, 0x0A])
            response = Frame(CONNECT_RESPONSE, bytes([CHANNEL, 0]) + hpai(HOST_UDP, "127.0.0.1", port) + crd)
            await upstream.sendto(response.encode(), host, client_port)

            ports = await procs.wait_for_ports("knxd", ["server"])
            async with await anyio.connect_tcp("127.0.0.1", ports["server"]) as client:
                await client.send(OPEN_BUSMONITOR_TEXT)
                assert await read_exactly(client, len(OPEN_BUSMONITOR_TEXT)) == OPEN_BUSMONITOR_TEXT
                for seq, cemi in enumerate(cemi_frames):
                    await upstream.sendto(tunnel_request(CHANNEL, seq, cemi).encode(), host, client_port)
                    await expect(upstream, TUNNELLING_ACK)
                return [await monitor_text(client) for _ in range(count)]

    return run


def busmon_ind(frame: bytes) -> bytes:
    return bytes([L_BUSMON_IND, 0]) + frame


async def test_reserved_length_octet_in_a_monitored_frame(
    monitor_upstream: Callable[[list[bytes], int], Awaitable[list[str]]],
) -> None:
    # The length octet 0xFF used to wrap to an empty LSDU, which fails an assert in L_Data_PDU::Decode.
    frames = [busmon_ind(f) for f in (GOOD_FRAME, RESERVED_LENGTH_FRAME, GOOD_FRAME)]
    texts = await monitor_upstream(frames, 3)
    assert "from 1.1.5 to 1/0/1" in texts[0]
    assert texts[1].endswith("invalid LPDU")
    assert texts[2] == texts[0]


async def test_truncated_busmonitor_indication_is_dropped(
    monitor_upstream: Callable[[list[bytes], int], Awaitable[list[str]]],
) -> None:
    # The additional info length points past the end of the frame. knxd used to
    # pass the resulting null pointer on to its busmonitor clients.
    truncated = bytes([L_BUSMON_IND, 0xF0, 0x01, 0x02])
    texts = await monitor_upstream([busmon_ind(GOOD_FRAME), truncated, busmon_ind(GOOD_FRAME)], 2)
    assert "from 1.1.5 to 1/0/1" in texts[0]
    assert texts[1] == texts[0]
