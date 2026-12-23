"""Connection-oriented transport (EIB_OPEN_T_CONNECTION) from an eibd client to a device.

An eibd client opens a transport connection to an individual address. A tunnel
client on the TCP tunnelling server plays the device: it sees what knxd puts on
the bus and answers in the device's name.
"""

from __future__ import annotations

import struct
from typing import TYPE_CHECKING

import anyio
import pytest

from eibd_wire import EIB_APDU_PACKET, EIB_OPEN_T_CONNECTION, message, open_socket
from knxnet_transport import DEFAULT_WAIT, LOOPBACK, QUIET_WAIT, TcpEndpoint  # ty: ignore[import-not-found]
from knxnet_wire import L_DATA_IND, L_DATA_REQ, individual_address  # ty: ignore[import-not-found]
from tunnel_session import Session  # ty: ignore[import-not-found]

if TYPE_CHECKING:
    from collections.abc import AsyncIterator, Callable
    from pathlib import Path

    from anyio.abc import SocketStream

    from ..conftest import Processes

DEVICE = individual_address(1, 1, 50)

# knxd repeats an unacknowledged telegram after 3 s, so wait a bit longer than that.
BUS_WAIT = 5.0
REPETITIONS = 3

# TPDUs, as they appear in the cEMI frame after the length byte
T_CONNECT = bytes([0x80])
T_DISCONNECT = bytes([0x81])
T_ACK_0 = bytes([0xC2])
T_ACK_1 = bytes([0xC6])
T_NAK_0 = bytes([0xC3])

# A_DeviceDescriptor_Read and its response (type 0, mask 0x1013): the APDU the client
# sees, and the same as T_Data_Connected with sequence number 0 and 1
READ = bytes([0x03, 0x00])
READ_0 = bytes([0x43, 0x00])
READ_1 = bytes([0x47, 0x00])
RESPONSE = bytes([0x03, 0x40, 0x10, 0x13])
RESPONSE_0 = bytes([0x43, 0x40, 0x10, 0x13])
RESPONSE_1 = bytes([0x47, 0x40, 0x10, 0x13])

# knxd reports the end of the connection to the client as an empty APDU.
CLOSED = message(EIB_APDU_PACKET)

CONFIG = """\
[main]
name = tconn-test
addr = 1.1.1
client-addrs = 1.1.200:4
connections = server,tcp,dummy
debug = debug

[debug]
error-level = info

[dummy]
driver = dummy

[server]
server = knxd_tcp
port = 0

[tcp]
server = tcptunsrv
port = 0
tunnel = tunnel

[tunnel]
"""


class Bus:
    """The device's view of the bus, through a tunnel."""

    def __init__(self, tunnel: Session) -> None:
        self.tunnel = tunnel
        self.peer = 0  # the address knxd uses for the connection

    async def next(self) -> bytes:
        """The next TPDU knxd sends to the device. L_Data.con frames are skipped."""
        with anyio.move_on_after(BUS_WAIT):
            while True:
                cemi = await self.tunnel.next_cemi()
                if cemi is None or cemi[0] != L_DATA_IND:
                    continue
                assert cemi[1] == 0, "additional info is not expected"
                source, destination = struct.unpack(">HH", cemi[4:8])
                assert destination == DEVICE
                assert self.peer in {0, source}, "the source address changed"
                self.peer = source
                return cemi[9:]
        raise AssertionError("nothing reached the tunnel")

    async def send(self, tpdu: bytes) -> None:
        """Send a TPDU from the device to knxd (hop count 6)."""
        header = bytes([L_DATA_REQ, 0, 0xB0, 0x60]) + struct.pack(">HH", DEVICE, self.peer)
        await self.tunnel.send_cemi(header + bytes([len(tpdu) - 1]) + tpdu)


class Client:
    """An eibd client."""

    def __init__(self, stream: SocketStream) -> None:
        self.stream = stream
        self.buffer = b""

    async def send(self, data: bytes) -> None:
        await self.stream.send(data)

    async def next(self) -> bytes:
        """The next message from knxd, framed like the result of `message()`."""
        with anyio.fail_after(DEFAULT_WAIT):
            while len(self.buffer) < 2 or len(self.buffer) < 2 + struct.unpack(">H", self.buffer[:2])[0]:
                self.buffer += await self.stream.receive()
        size = 2 + struct.unpack(">H", self.buffer[:2])[0]
        data, self.buffer = self.buffer[:size], self.buffer[size:]
        return data


@pytest.fixture
async def ends(procs: Processes, tmp_path: Path, tool: Callable[[str], str]) -> AsyncIterator[tuple[Client, Bus]]:
    """An eibd client and the bus, on the two sides of one knxd."""
    config = tmp_path / "knxd.ini"
    config.write_text(CONFIG)
    await procs.spawn("knxd", [tool("knxd"), str(config)])
    ports = await procs.wait_for_ports("knxd", ["server", "tcp"])
    endpoint = await TcpEndpoint.open(ports["tcp"])
    try:
        bus = Bus(await Session.connect(endpoint))
        async with await anyio.connect_tcp(LOOPBACK, ports["server"]) as stream:
            yield Client(stream), bus
    finally:
        await endpoint.aclose()


async def open_connection(client: Client, bus: Bus) -> None:
    """Open the connection. This has to put a T_Connect on the bus."""
    await client.send(open_socket(EIB_OPEN_T_CONNECTION, DEVICE))
    assert (await client.next())[2:4] == struct.pack(">H", EIB_OPEN_T_CONNECTION)
    assert await bus.next() == T_CONNECT
    assert bus.peer not in {0, DEVICE}


async def test_a_client_reads_a_device_descriptor(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    await client.send(message(EIB_APDU_PACKET, READ))
    assert await bus.next() == READ_0
    await bus.send(T_ACK_0)
    await bus.send(RESPONSE_0)
    assert await client.next() == message(EIB_APDU_PACKET, RESPONSE)
    assert await bus.next() == T_ACK_0, "knxd acknowledges the response"


async def test_sequence_numbers_advance_in_both_directions(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    for request, response, ack in ((READ_0, RESPONSE_0, T_ACK_0), (READ_1, RESPONSE_1, T_ACK_1)):
        await client.send(message(EIB_APDU_PACKET, READ))
        assert await bus.next() == request
        await bus.send(ack)
        await bus.send(response)
        assert await client.next() == message(EIB_APDU_PACKET, RESPONSE)
        assert await bus.next() == ack


async def test_a_request_sent_along_with_the_open_message_follows_the_t_connect(ends: tuple[Client, Bus]) -> None:
    # The client does not wait for the reply to the open message.
    client, bus = ends
    await client.send(open_socket(EIB_OPEN_T_CONNECTION, DEVICE) + message(EIB_APDU_PACKET, READ))
    assert await bus.next() == T_CONNECT
    assert await bus.next() == READ_0


async def test_the_next_request_waits_for_the_ack(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    await client.send(message(EIB_APDU_PACKET, READ) * 2)
    assert await bus.next() == READ_0
    assert await bus.tunnel.cemi_stream(QUIET_WAIT) == [], "knxd did not wait for the T_ACK"
    await bus.send(T_ACK_0)
    assert await bus.next() == READ_1


async def test_a_nak_repeats_the_request(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    await client.send(message(EIB_APDU_PACKET, READ))
    assert await bus.next() == READ_0
    await bus.send(T_NAK_0)
    with anyio.fail_after(QUIET_WAIT):  # well before the timeout would repeat it
        assert await bus.next() == READ_0


async def test_an_unacknowledged_request_is_repeated_then_the_connection_closes(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    await client.send(message(EIB_APDU_PACKET, READ))
    assert [await bus.next() for _ in range(1 + REPETITIONS)] == [READ_0] * (1 + REPETITIONS)
    assert await bus.next() == T_DISCONNECT
    assert await client.next() == CLOSED


async def test_the_client_learns_that_the_device_disconnected(ends: tuple[Client, Bus]) -> None:
    client, bus = ends
    await open_connection(client, bus)
    await bus.send(T_DISCONNECT)
    assert await client.next() == CLOSED


@pytest.mark.deviation
async def test_a_closing_client_does_not_disconnect_from_the_device(ends: tuple[Client, Bus]) -> None:
    # knxd should send a T_Disconnect. The device has to time out instead.
    client, bus = ends
    await open_connection(client, bus)
    await client.stream.aclose()
    assert await bus.tunnel.cemi_stream(QUIET_WAIT) == []
