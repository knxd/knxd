"""A KNXnet/IP reply address that cannot be served must not stop the daemon.

Every KNXnet/IP request says where its answer should go (the HPAI). knxd uses
that address without checking it. When it is a broadcast address the reply
cannot be sent, because the socket does not set SO_BROADCAST; an address without
a route fails too. knxd used to treat repeated send errors as a
failure of its own socket, so one such request ended the whole daemon.

Reported as "Anyone on the network can stop the daemon with one message",
fault B. Packets to a client that cannot be sent are now dropped.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

import anyio
import pytest

from knxnet_wire import (
    CONNECTIONSTATE_REQUEST,
    DESCRIPTION_REQUEST,
    DISCONNECT_REQUEST,
    E_NO_ERROR,
    HOST_UDP,
    L_DATA_CON,
    L_DATA_REQ,
    Frame,
    channel_request,
    connect_request,
    group_write_cemi,
    hpai,
    parse_connect_response,
    tunnel_cri,
)
from server_config import GROUP
from tunnel_session import Session

if TYPE_CHECKING:
    from server_config import NewEndpoint, Server, StartServer

    from ..conftest import Processes

# The report's reply address: 255.255.255.255, UDP, port 40000 (0x9c40).
BROADCAST_HPAI = hpai(HOST_UDP, "255.255.255.255", 40000)

# The report's address and the broadcast address of the loopback network.
BAD_ADDRESSES = ["255.255.255.255", "127.255.255.255"]

# How long a daemon that is going to stop may take, in seconds.
DIE_WAIT = 2.0


async def assert_still_serving(server: Server, new_endpoint: NewEndpoint, procs: Processes) -> None:
    """knxd neither exits nor stops confirming the telegrams of a new client."""
    proc = procs.process("knxd")
    with anyio.move_on_after(DIE_WAIT):
        await proc.wait()
    assert proc.returncode is None, "knxd stopped because of a bad reply address"
    session = await Session.connect(await new_endpoint(server, "udp"))
    await session.send_cemi(group_write_cemi(L_DATA_REQ, GROUP))
    confirmation = await session.next_cemi()
    assert confirmation is not None, "no L_Data.con"
    assert confirmation[0] == L_DATA_CON


async def test_connect_with_a_natural_reply_address_is_answered(knxd_server: Server, new_endpoint: NewEndpoint) -> None:
    # The control case: a CONNECT_REQUEST whose reply address is the sender's
    # own (the endpoint's HPAI) is answered normally and keeps the daemon alive.
    endpoint = await new_endpoint(knxd_server, "udp")
    frame = connect_request(endpoint.protocol, tunnel_cri(0x02), endpoint.own_hpai(), endpoint.own_hpai())
    response = parse_connect_response(await endpoint.request(frame))
    assert response.status == E_NO_ERROR
    await endpoint.expect_silence()


async def test_connect_with_a_broadcast_reply_address(
    knxd_server: Server, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    endpoint = await new_endpoint(knxd_server, "udp")
    await endpoint.send(connect_request(endpoint.protocol, tunnel_cri(0x02), BROADCAST_HPAI, BROADCAST_HPAI))
    await assert_still_serving(knxd_server, new_endpoint, procs)


async def test_tunnel_with_a_broadcast_data_endpoint(
    knxd_server: Server, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    # The connection itself works, but knxd cannot send telegrams to the client.
    endpoint = await new_endpoint(knxd_server, "udp")
    frame = connect_request(endpoint.protocol, tunnel_cri(0x02), endpoint.own_hpai(), BROADCAST_HPAI)
    assert parse_connect_response(await endpoint.request(frame)).status == E_NO_ERROR
    sender = await Session.connect(await new_endpoint(knxd_server, "tcp"))
    await sender.send_cemi(group_write_cemi(L_DATA_REQ, GROUP))
    await assert_still_serving(knxd_server, new_endpoint, procs)


@pytest.mark.multicast
async def test_description_with_a_broadcast_reply_address(
    start_server: StartServer, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    # Needs discovery, which joins the multicast group.
    server = await start_server(discover=True)
    endpoint = await new_endpoint(server, "udp")
    await endpoint.send(Frame(DESCRIPTION_REQUEST, BROADCAST_HPAI))
    await assert_still_serving(server, new_endpoint, procs)


@pytest.mark.parametrize("address", BAD_ADDRESSES)
@pytest.mark.parametrize("service", [CONNECTIONSTATE_REQUEST, DISCONNECT_REQUEST])
async def test_channel_request_with_a_bad_reply_address(
    knxd_server: Server, new_endpoint: NewEndpoint, procs: Processes, service: int, address: str
) -> None:
    # Channel 77 does not exist; knxd answers that with an error status, so no connection is needed.
    endpoint = await new_endpoint(knxd_server, "udp")
    await endpoint.send(channel_request(service, endpoint.protocol, 77, hpai(HOST_UDP, address, 40000)))
    await assert_still_serving(knxd_server, new_endpoint, procs)
