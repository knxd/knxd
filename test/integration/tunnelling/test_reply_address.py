"""A KNXnet/IP reply address that cannot be served must not stop the daemon.

Every KNXnet/IP request says where its answer should go (the HPAI). knxd uses
that address without checking it (EIBnettoIP in src/libserver/cm_ip.cpp): when
it is a broadcast address, the reply cannot be sent, because the socket does
not set SO_BROADCAST. The failed send stays in the queue and is retried until,
after more than five consecutive errors, EIBnetServer::error_cb() in
src/libserver/eibnetserver.cpp stops the whole daemon.

Reported as "Anyone on the network can stop the daemon with one message",
fault B: one request with 255.255.255.255 as the reply address ends knxd
(exit status 1, "Link down, terminating"), taking down the KNXnet/IP server,
the client port and every bus connection with it.

These tests pin the fault: they send such a request and require the daemon to
stay alive. Until undeliverable replies are dropped instead of stopping the
daemon, the deviation-marked tests fail — see the markers.
"""

from __future__ import annotations

import contextlib
from typing import TYPE_CHECKING

import anyio
import pytest

from knxnet_wire import (
    CONNECTIONSTATE_REQUEST,
    DESCRIPTION_REQUEST,
    E_NO_ERROR,
    Frame,
    channel_request,
    connect_request,
    hpai,
    parse_connect_response,
    tunnel_cri,
)
from tunnel_session import Session

if TYPE_CHECKING:
    from knxnet_transport import Endpoint
    from server_config import NewEndpoint, Server, StartServer

    from ..conftest import Processes

# The report's reply address: 255.255.255.255, UDP, port 40000 (0x9c40).
BROADCAST_HPAI = hpai(0x01, "255.255.255.255", 40000)

# How long to wait for a reply, and how long for the daemon to die, in seconds.
WAIT = 3.0
DIE_WAIT = 15.0


async def wait_for_exit(procs: Processes) -> int:
    """Wait for knxd to exit and return its exit status."""
    proc = procs.process("knxd")
    with anyio.fail_after(DIE_WAIT):
        return await proc.wait()


async def drain_until_closed(endpoint: Endpoint) -> None:
    """Wait for frames until the server stops sending or the socket closes."""
    with (
        anyio.move_on_after(WAIT),
        contextlib.suppress(anyio.EndOfStream, ConnectionResetError, OSError),
    ):
        await endpoint.recv()


async def test_connect_with_a_natural_reply_address_is_answered(knxd_server: Server, new_endpoint: NewEndpoint) -> None:
    # The control case: a CONNECT_REQUEST whose reply address is the sender's
    # own (the endpoint's HPAI) is answered normally and keeps the daemon alive.
    endpoint = await new_endpoint(knxd_server, "udp")
    frame = connect_request(endpoint.protocol, tunnel_cri(0x02), endpoint.own_hpai(), endpoint.own_hpai())
    response = parse_connect_response(await endpoint.request(frame))
    assert response.status == E_NO_ERROR
    await endpoint.expect_silence()


@pytest.mark.deviation
async def test_connect_with_a_broadcast_reply_address_stops_the_daemon(
    knxd_server: Server, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    # One CONNECT_REQUEST with 255.255.255.255 as the reply address: knxd cannot
    # send the reply (no SO_BROADCAST on its socket), counts the send errors and
    # terminates. Fault B of the denial-of-service report.
    endpoint = await new_endpoint(knxd_server, "udp")
    frame = connect_request(endpoint.protocol, tunnel_cri(0x02), BROADCAST_HPAI, BROADCAST_HPAI)
    await endpoint.send(frame)
    # The reply cannot arrive; the daemon stops, closing the control socket.
    await drain_until_closed(endpoint)
    assert await wait_for_exit(procs) == 1, "knxd survived a broadcast reply address"


@pytest.mark.deviation
@pytest.mark.multicast
async def test_description_with_a_broadcast_reply_address_stops_the_daemon(
    start_server: StartServer, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    # The report lists a search, a description and a connect request with
    # 255.255.255.255 as the reply address as equally fatal. Description is the
    # variant that needs no route lookup before answering, so it is the one
    # tested with discovery on (which joins the multicast group); search and
    # connect depend on a route to the reply address and are covered by the
    # connect and connectionstate tests below.
    server = await start_server(discover=True)
    endpoint = await new_endpoint(server, "udp")
    await endpoint.send(Frame(DESCRIPTION_REQUEST, BROADCAST_HPAI))
    await drain_until_closed(endpoint)
    assert await wait_for_exit(procs) == 1, "knxd survived a broadcast reply address"


@pytest.mark.deviation
async def test_connectionstate_with_a_broadcast_reply_address_stops_the_daemon(
    knxd_server: Server, new_endpoint: NewEndpoint, procs: Processes
) -> None:
    # A CONNECTIONSTATE_REQUEST for an open channel with 255.255.255.255 as the
    # reply address: the reply cannot be sent, which stops the daemon.
    endpoint = await new_endpoint(knxd_server, "udp")
    session = await Session.connect(endpoint)
    request = channel_request(CONNECTIONSTATE_REQUEST, endpoint.protocol, session.channel, BROADCAST_HPAI)
    await endpoint.send(request)
    await drain_until_closed(endpoint)
    assert await wait_for_exit(procs) == 1, "knxd survived a broadcast reply address"
