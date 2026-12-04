"""Connection-oriented transport (EIB_OPEN_T_CONNECTION) from a knxd client to a device.

A knxd client on the `knxd_unix` socket opens a transport connection to an
individual address. A tunnel client on the TCP tunnelling server plays the
device: it sees what knxd puts on the bus and answers in the device's name.
"""

from __future__ import annotations

import struct
from typing import TYPE_CHECKING

import anyio

from knxnet_transport import DEFAULT_WAIT
from knxnet_wire import L_DATA_IND, L_DATA_REQ, format_individual, individual_address
from server_config import Server
from tunnel_session import Session

if TYPE_CHECKING:
    from collections.abc import Callable
    from pathlib import Path

    from anyio.abc import SocketStream

    from server_config import NewEndpoint

    from ..conftest import Processes

DEVICE = individual_address(1, 1, 50)

# knxd client protocol (src/include/eibtypes.h)
EIB_OPEN_T_CONNECTION = 0x0020
EIB_APDU_PACKET = 0x0025

# TPCI/APCI, as they appear in the cEMI frame after the length byte
T_CONNECT = bytes([0x80])
T_ACK_0 = bytes([0xC2])
DESCRIPTOR_READ = bytes([0x03, 0x00])  # A_DeviceDescriptor_Read, type 0
DESCRIPTOR_RESPONSE = bytes([0x03, 0x40, 0x10, 0x13])  # A_DeviceDescriptor_Response, mask 0x1013


def client_frame(kind: int, payload: bytes = b"") -> bytes:
    return struct.pack(">HH", len(payload) + 2, kind) + payload


async def client_read(stream: SocketStream) -> tuple[int, bytes]:
    data = b""
    with anyio.fail_after(DEFAULT_WAIT):
        while len(data) < 2 or len(data) < 2 + struct.unpack(">H", data[:2])[0]:
            data += await stream.receive()
    size = struct.unpack(">H", data[:2])[0]
    assert len(data) == 2 + size, f"unexpected extra data {data.hex()}"
    return struct.unpack(">H", data[2:4])[0], data[4:]


def device_says(source: int, destination: int, tpdu: bytes) -> bytes:
    """cEMI L_Data.req from `source` to an individual `destination` (hop count 6)."""
    return bytes([L_DATA_REQ, 0, 0xB0, 0x60]) + struct.pack(">HH", source, destination) + bytes([len(tpdu) - 1]) + tpdu


async def on_bus(tunnel: Session) -> tuple[int, int, bytes]:
    """Next L_Data.ind on the tunnel: (source, destination, TPDU). L_Data.con frames are skipped."""
    while (cemi := await tunnel.next_cemi()) is not None:
        if cemi[0] == L_DATA_IND:
            assert cemi[1] == 0, "additional info is not expected"
            source, destination = struct.unpack(">HH", cemi[4:8])
            return source, destination, cemi[9:]
    raise AssertionError("nothing reached the tunnel")


async def test_t_connection_reads_a_device_descriptor(
    procs: Processes, tmp_path: Path, tool: Callable[[str], str], new_endpoint: NewEndpoint
) -> None:
    client_path = tmp_path / "knxd.sock"
    config = tmp_path / "knxd.ini"
    config.write_text(
        "\n".join(
            [
                "[main]",
                "name = tconn-test",
                "addr = 1.1.1",
                "client-addrs = 1.1.200:4",
                "connections = tcp,dummy,client",
                "debug = debug",
                "[debug]",
                "error-level = info",
                "[dummy]",
                "driver = dummy",
                "[tcp]",
                "server = tcptunsrv",
                "port = 0",
                "tunnel = tunnel",
                "[tunnel]",
                "[client]",
                "server = knxd_unix",
                f"path = {client_path}",
            ]
        )
        + "\n"
    )
    await procs.spawn("knxd", [tool("knxd"), str(config)])
    await procs.wait_for_socket(client_path)
    ports = await procs.wait_for_ports("knxd", ["tcp"])
    tunnel = await Session.connect(await new_endpoint(Server(0, ports["tcp"], ""), "tcp"))

    async with await anyio.connect_unix(client_path) as client:
        await client.send(client_frame(EIB_OPEN_T_CONNECTION, struct.pack(">HB", DEVICE, 0)))
        assert (await client_read(client))[0] == EIB_OPEN_T_CONNECTION

        # Opening the connection puts a T_Connect on the bus.
        own, destination, tpdu = await on_bus(tunnel)
        assert (destination, tpdu) == (DEVICE, T_CONNECT), (format_individual(destination), tpdu.hex())
        assert own not in {0, DEVICE}

        await client.send(client_frame(EIB_APDU_PACKET, DESCRIPTOR_READ))
        assert await on_bus(tunnel) == (own, DEVICE, bytes([0x43, 0x00])), "T_Data_Connected seq 0"

        await tunnel.send_cemi(device_says(DEVICE, own, T_ACK_0))
        await tunnel.send_cemi(device_says(DEVICE, own, bytes([0x43, 0x40, 0x10, 0x13])))
        assert await client_read(client) == (EIB_APDU_PACKET, DESCRIPTOR_RESPONSE)
        assert await on_bus(tunnel) == (own, DEVICE, T_ACK_0), "knxd acknowledges the response"
