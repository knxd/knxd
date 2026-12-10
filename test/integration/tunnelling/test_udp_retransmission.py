"""UDP-only: retransmission of unacknowledged server requests.

Tunnelling: 1 s timeout, one repeat (03_08_04 clause 2.6.1).
Management: 10 s timeout, three repeats (03_08_03 clause 2.3).
"""

from __future__ import annotations

import time
from typing import TYPE_CHECKING

import anyio

from knxnet_transport import UdpEndpoint
from knxnet_wire import (
    DEVICE_CONFIGURATION_REQUEST,
    DISCONNECT_REQUEST,
    E_CONNECTION_ID,
    E_DATA_CONNECTION,
    E_TUNNELLING_LAYER,
    TUNNEL_LINKLAYER,
    TUNNELLING_REQUEST,
    Frame,
    config_ack,
    parse_sequenced,
    tunnel_ack,
)
from server_config import PROP_READ, REQUEST
from tunnel_session import Session

if TYPE_CHECKING:
    from server_config import NewEndpoint, Server

RETRY_AFTER = 1.0  # TUNNELING_REQUEST_TIMEOUT
MANAGEMENT_RETRY_AFTER = 10.0  # DEVICE_CONFIGURATION_REQUEST_TIMEOUT


async def sender_and_receiver(server: Server, new_endpoint: NewEndpoint) -> tuple[Session, Session, UdpEndpoint]:
    """Two tunnels; `receiver`'s endpoint is used raw, so its requests stay unacknowledged."""
    endpoints = [await new_endpoint(server, "udp"), await new_endpoint(server, "udp")]
    sender = await Session.connect(endpoints[0], TUNNEL_LINKLAYER)
    receiver = await Session.connect(endpoints[1], TUNNEL_LINKLAYER)
    assert isinstance(endpoints[1], UdpEndpoint)
    return sender, receiver, endpoints[1]


async def test_unanswered_server_request_is_repeated_once_with_the_same_sequence(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    sender, _, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    first = await endpoint.request_next()
    started = time.monotonic()
    with anyio.fail_after(RETRY_AFTER + 1):
        second = await endpoint.recv()
    assert second == first, "the repetition must be identical (same sequence counter)"
    assert RETRY_AFTER - 0.2 <= time.monotonic() - started <= RETRY_AFTER + 0.8
    with anyio.fail_after(RETRY_AFTER + 1):
        last = await endpoint.recv()
    assert last.service == DISCONNECT_REQUEST, "a request is repeated only once"
    await endpoint.expect_silence()


async def test_server_disconnects_when_the_repetition_is_not_acked(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    sender, receiver, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    frames = await endpoint.drain(3.5)
    assert [f.service for f in frames] == [TUNNELLING_REQUEST, TUNNELLING_REQUEST, DISCONNECT_REQUEST]
    assert frames[2].body[0] == receiver.channel
    assert await receiver.connection_state() == E_CONNECTION_ID


async def test_ack_with_error_status_is_handled_like_a_missing_ack(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    sender, receiver, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    first = await endpoint.request_next()
    request = parse_sequenced(first, TUNNELLING_REQUEST)
    await endpoint.send(tunnel_ack(receiver.channel, request.seq, E_TUNNELLING_LAYER))
    with anyio.fail_after(RETRY_AFTER / 2):
        repeat = await endpoint.recv()
    assert repeat == first, "the request is repeated at once"
    await endpoint.send(tunnel_ack(receiver.channel, request.seq, E_TUNNELLING_LAYER))
    with anyio.fail_after(RETRY_AFTER / 2):
        last = await endpoint.recv()
    assert last.service == DISCONNECT_REQUEST
    assert await receiver.connection_state() == E_CONNECTION_ID


async def test_ack_with_wrong_sequence_does_not_complete_the_request(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    sender, receiver, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    first = parse_sequenced(await endpoint.request_next(), TUNNELLING_REQUEST)
    await endpoint.send(tunnel_ack(receiver.channel, (first.seq + 1) & 0xFF))
    with anyio.fail_after(RETRY_AFTER + 1):
        repeat = await endpoint.recv()
    assert parse_sequenced(repeat, TUNNELLING_REQUEST).seq == first.seq


async def test_second_server_request_waits_for_the_ack_of_the_first(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    sender, receiver, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    await sender.send_cemi(REQUEST)
    first = parse_sequenced(await endpoint.request_next(), TUNNELLING_REQUEST)
    await endpoint.expect_silence(0.5)  # only one request is outstanding
    await endpoint.send(tunnel_ack(receiver.channel, first.seq))
    second = parse_sequenced(await endpoint.request_next(), TUNNELLING_REQUEST)
    assert second.seq == (first.seq + 1) & 0xFF


async def unacked_management_answer(server: Server, new_endpoint: NewEndpoint) -> tuple[Session, UdpEndpoint, Frame]:
    """A management channel whose M_PropRead.con from the server is left unacknowledged."""
    endpoint = await new_endpoint(server, "udp")
    assert isinstance(endpoint, UdpEndpoint)
    session = await Session.connect(endpoint, None)
    await session.send_cemi(PROP_READ)
    answer = await endpoint.request_next()
    assert answer.service == DEVICE_CONFIGURATION_REQUEST
    return session, endpoint, answer


async def test_unanswered_management_request_is_repeated_after_ten_seconds(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    _, endpoint, first = await unacked_management_answer(knxd_server, new_endpoint)
    started = time.monotonic()
    with anyio.fail_after(MANAGEMENT_RETRY_AFTER + 1):
        second = await endpoint.recv()
    assert second == first, "the repetition must be identical (same sequence counter)"
    assert time.monotonic() - started >= MANAGEMENT_RETRY_AFTER - 0.2


async def test_management_ack_with_error_status_is_repeated_three_times_then_disconnects(
    knxd_server: Server, new_endpoint: NewEndpoint
) -> None:
    session, endpoint, first = await unacked_management_answer(knxd_server, new_endpoint)
    request = parse_sequenced(first, DEVICE_CONFIGURATION_REQUEST)
    for _ in range(3):
        await endpoint.send(config_ack(session.channel, request.seq, E_DATA_CONNECTION))
        with anyio.fail_after(RETRY_AFTER / 2):
            repeat = await endpoint.recv()
        assert repeat == first, "the request is repeated at once"
    await endpoint.send(config_ack(session.channel, request.seq, E_DATA_CONNECTION))
    with anyio.fail_after(RETRY_AFTER / 2):
        last = await endpoint.recv()
    assert last.service == DISCONNECT_REQUEST
    assert await session.connection_state() == E_CONNECTION_ID


async def test_acknowledged_request_is_not_repeated(knxd_server: Server, new_endpoint: NewEndpoint) -> None:
    sender, receiver, endpoint = await sender_and_receiver(knxd_server, new_endpoint)
    await sender.send_cemi(REQUEST)
    request = parse_sequenced(await endpoint.request_next(), TUNNELLING_REQUEST)
    await endpoint.send(tunnel_ack(receiver.channel, request.seq))
    await endpoint.expect_silence(RETRY_AFTER + 1)
    assert await receiver.connection_state() == 0
