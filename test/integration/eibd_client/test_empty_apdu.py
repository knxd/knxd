"""Empty and oversized APDU packets on the eibd client protocol must not stop the daemon.

A client message of type EIB_APDU_PACKET (0x0025) with no data reaches
T_Data_*_PDU::ToPacket() through the open sockets; when the APDU is empty
that function starts with `assert (tsdu.size() > 0)`. A default build keeps
assertions enabled, so one empty packet used to abort the daemon with SIGABRT.
Reported as "Anyone on the network can stop the daemon with one message",
fault A: the shipped systemd/knxd.socket listens on TCP 6720 on every
interface, so any machine on the network can reach this port.

Affected sockets, per the report: broadcast (0x0023, tpdu.cpp:108),
individual (0x0021, tpdu.cpp:224), group (0x0022, tpdu.cpp:166) and a
group packet with an address and no APDU (0x0027). The connection socket
(0x0020) is not affected.

The client handlers now reject an APDU that is empty or longer than 255 bytes
like a message of the wrong type; these tests require the daemon to survive.
"""

from __future__ import annotations

import contextlib
from typing import TYPE_CHECKING

import anyio
import pytest

from eibd_wire import (
    EIB_APDU_PACKET,
    EIB_GROUP_PACKET,
    EIB_INVALID_REQUEST,
    EIB_OPEN_T_BROADCAST,
    EIB_OPEN_T_CONNECTION,
    EIB_OPEN_T_GROUP,
    EIB_OPEN_T_INDIVIDUAL,
    EIB_OPEN_T_TPDU,
    GROUP_WRITE_1,
    message,
    open_group_socket,
    open_socket,
)

if TYPE_CHECKING:
    from anyio.abc import SocketStream

    from ..conftest import Processes
    from .conftest import EibdServer

# How long to wait for a reply, and how long for a crashed daemon to exit, in seconds.
WAIT = 3.0
DIE_WAIT = 1.0

# The report's messages: a T_GROUP socket for 1/2/3 with the write-only flag set,
# an empty data packet, and the same packet with a valid one-byte APDU.
OPEN_GROUP = open_socket(EIB_OPEN_T_GROUP, write_only=True)
OPEN_GROUP_SOCKET = open_group_socket()
EMPTY_APDU = message(EIB_APDU_PACKET)
GROUP_WRITE = message(EIB_APDU_PACKET, GROUP_WRITE_1)

# The open messages of the sockets the report lists as affected.
AFFECTED_SOCKETS = [
    pytest.param(OPEN_GROUP, id="group"),
    pytest.param(open_socket(EIB_OPEN_T_BROADCAST, write_only=True), id="broadcast"),
    pytest.param(open_socket(EIB_OPEN_T_INDIVIDUAL, write_only=True), id="individual"),
]

# A group write with one byte more than the 255 a frame can carry.
OVERSIZED_APDU = b"\x00\x80" + bytes(254)
OPEN_TPDU = open_socket(EIB_OPEN_T_TPDU, address=0)
TPDU_ADDRESS = b"\x11\x05"


async def open_and_send(port: int, open_message: bytes, data_message: bytes) -> None:
    """Open a connection on the eibd client port and send one data message.

    Fails if knxd closes the connection while opening the socket; a data reply
    is not expected for any message used here, so the rest is checked by the caller
    through the process status.
    """
    stream: SocketStream = await anyio.connect_tcp("127.0.0.1", port)
    try:
        await stream.send(open_message)
        with anyio.fail_after(WAIT):
            try:
                await stream.receive(100)
            except (anyio.EndOfStream, anyio.BrokenResourceError, ConnectionResetError):
                raise AssertionError("knxd closed the connection while opening the socket") from None
        await stream.send(data_message)
        # Give knxd time to react; the connection may be closed, so just drain.
        with (
            anyio.move_on_after(WAIT),
            contextlib.suppress(anyio.EndOfStream, anyio.BrokenResourceError, ConnectionResetError),
        ):
            await stream.receive(100)
    finally:
        await stream.aclose()


async def knxd_alive(procs: Processes) -> bool:
    """True if knxd does not exit within DIE_WAIT. Reaps the exit status of a dead process.

    A crashing knxd closes its connections before its exit status is available, so
    this has to wait a moment even when the connection is already gone.
    """
    proc = procs.process("knxd")
    with anyio.move_on_after(DIE_WAIT):
        await proc.wait()
    return proc.returncode is None


async def test_group_write_with_data_keeps_the_daemon_running(eibd_server: EibdServer) -> None:
    # The control case: an ordinary APDU packet does not stop the daemon.
    # knxd does not answer a group write on a write-only socket, so the
    # reply is silence, not a message (see the PoC output in the report).
    port, procs = eibd_server
    await open_and_send(port, OPEN_GROUP, GROUP_WRITE)
    assert await knxd_alive(procs), "knxd died on a valid APDU packet"


async def test_empty_apdu_on_a_group_socket_keeps_the_daemon_running(eibd_server: EibdServer) -> None:
    # One empty APDU packet on an open group socket used to abort knxd (SIGABRT
    # in T_Data_Group_PDU::ToPacket). Fault A of the report.
    port, procs = eibd_server
    await open_and_send(port, OPEN_GROUP, EMPTY_APDU)
    assert await knxd_alive(procs), "knxd died on an empty APDU packet"


@pytest.mark.parametrize("open_message", AFFECTED_SOCKETS)
async def test_empty_apdu_on_open_sockets_keeps_knxd_running(eibd_server: EibdServer, open_message: bytes) -> None:
    # The same fault through the sockets the report lists: broadcast (0x0023)
    # and individual (0x0021).
    port, procs = eibd_server
    await open_and_send(port, open_message, EMPTY_APDU)
    assert await knxd_alive(procs), "knxd died on an empty APDU packet"


async def test_group_packet_without_an_apdu_keeps_the_daemon_running(eibd_server: EibdServer) -> None:
    # A group packet (0x0027) with an address and no APDU used to abort knxd the
    # same way, through A_GroupSocket::recv_Data -> GroupSocket::recv_Data.
    port, procs = eibd_server
    await open_and_send(port, OPEN_GROUP_SOCKET, message(EIB_GROUP_PACKET, b"\x0a\x03"))
    assert await knxd_alive(procs), "knxd died on a group packet without an APDU"


async def test_empty_tpdu_keeps_the_daemon_running(eibd_server: EibdServer) -> None:
    # A TPDU packet with an address and no TPDU used to fail an assert in L_Data_to_CM_TP1.
    port, procs = eibd_server
    await open_and_send(port, OPEN_TPDU, message(EIB_APDU_PACKET, TPDU_ADDRESS))
    assert await knxd_alive(procs), "knxd died on an empty TPDU"


@pytest.mark.parametrize(
    ("open_message", "data_message"),
    [
        *(pytest.param(*p.values, message(EIB_APDU_PACKET, OVERSIZED_APDU), id=p.id) for p in AFFECTED_SOCKETS),
        pytest.param(
            open_socket(EIB_OPEN_T_CONNECTION, address=0x1105),
            message(EIB_APDU_PACKET, OVERSIZED_APDU),
            id="connection",
        ),
        pytest.param(OPEN_TPDU, message(EIB_APDU_PACKET, TPDU_ADDRESS + OVERSIZED_APDU), id="tpdu"),
        pytest.param(OPEN_GROUP_SOCKET, message(EIB_GROUP_PACKET, b"\x0a\x03" + OVERSIZED_APDU), id="group-socket"),
    ],
)
async def test_oversized_apdu_keeps_the_daemon_running(
    eibd_server: EibdServer, open_message: bytes, data_message: bytes
) -> None:
    # A 256-byte APDU used to fail an assert in L_Data_to_CM_TP1.
    port, procs = eibd_server
    await open_and_send(port, open_message, data_message)
    assert await knxd_alive(procs), "knxd died on a 256-byte APDU"


async def test_empty_apdu_without_a_socket_is_rejected(eibd_server: EibdServer) -> None:
    # An APDU packet before any socket was opened must be rejected, not crash the daemon.
    port, procs = eibd_server
    stream: SocketStream = await anyio.connect_tcp("127.0.0.1", port)
    try:
        await stream.send(EMPTY_APDU)
        # The reject reply is one message: 2-byte length 2, then the type 0x0000.
        reply = b""
        while len(reply) < 4:
            with anyio.fail_after(WAIT):
                try:
                    reply += await stream.receive(4 - len(reply))
                except (anyio.EndOfStream, anyio.BrokenResourceError, ConnectionResetError):
                    raise AssertionError("knxd closed the connection instead of rejecting the message") from None
        assert reply == message(EIB_INVALID_REQUEST), "knxd did not reject the message"
        assert await knxd_alive(procs), "knxd died on an APDU packet without an open socket"
    finally:
        await stream.aclose()
