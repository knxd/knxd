"""The virtual busmonitor shows telegrams from knxd's own clients as valid TP1 frames.

Such a telegram never arrived as a frame, so knxd has to pick the format: a standard
frame has a 4-bit length field, anything longer needs an extended frame.
"""

from __future__ import annotations

import struct
from functools import reduce
from operator import xor
from typing import TYPE_CHECKING

import anyio
import pytest

from eibd_wire import (
    EIB_APDU_PACKET,
    EIB_BUSMONITOR_PACKET,
    EIB_INVALID_REQUEST,
    EIB_OPEN_T_GROUP,
    EIB_OPEN_VBUSMONITOR,
    message,
    open_socket,
)

if TYPE_CHECKING:
    from anyio.abc import SocketStream

    from .conftest import EibdServer

WAIT = 3.0
GROUP = 0x0A03
CLIENT_ADDRESSES = range(0x11C8, 0x11CC)


async def read_message(stream: SocketStream) -> tuple[int, bytes]:
    """The next message from knxd: its type and body."""
    data = b""
    with anyio.fail_after(WAIT):
        while len(data) < 2 or len(data) < 2 + struct.unpack(">H", data[:2])[0]:
            data += await stream.receive()
    return struct.unpack(">H", data[2:4])[0], data[4:]


def tp1_frame(source: int, lsdu: bytes) -> bytes:
    """The TP1 frame for a group telegram with low priority and hop count 6."""
    addresses = struct.pack(">HH", source, GROUP)
    length = len(lsdu) - 1
    if length <= 0x0F:
        frame = b"\xbc" + addresses + bytes([0xE0 | length]) + lsdu
    else:
        frame = b"\x3c\xe0" + addresses + bytes([length]) + lsdu
    return frame + bytes([reduce(xor, frame) ^ 0xFF])


@pytest.mark.parametrize(
    "size",
    [
        pytest.param(16, id="longest-standard-frame"),
        pytest.param(17, id="shortest-extended-frame"),
        pytest.param(255, id="longest-extended-frame"),
    ],
)
async def test_a_client_telegram_is_shown_as_a_valid_frame(eibd_server: EibdServer, size: int) -> None:
    port, _ = eibd_server
    lsdu = b"\x00\x80" + bytes(range(1, size - 1))
    async with (
        await anyio.connect_tcp("127.0.0.1", port) as monitor,
        await anyio.connect_tcp("127.0.0.1", port) as client,
    ):
        await monitor.send(message(EIB_OPEN_VBUSMONITOR))
        reply, _ = await read_message(monitor)
        if reply == EIB_INVALID_REQUEST:
            pytest.skip("knxd was built without the busmonitor")
        await client.send(open_socket(EIB_OPEN_T_GROUP, GROUP, write_only=True))
        assert (await read_message(client))[0] == EIB_OPEN_T_GROUP
        await client.send(message(EIB_APDU_PACKET, lsdu))

        kind, frame = await read_message(monitor)
        assert kind == EIB_BUSMONITOR_PACKET
        source = struct.unpack(">H", frame[1:3] if frame[0] & 0x80 else frame[2:4])[0]
        assert source in CLIENT_ADDRESSES
        assert frame == tp1_frame(source, lsdu)
