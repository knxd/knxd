/*
    EIBD eib bus access and management daemon
    Copyright (C) 2005-2011 Martin Koegler <mkoegler@auto.tuwien.ac.at>

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "udptunserver.h"
#include "eibnetserver.h"

#include <cassert>

UdpTunChannel::UdpTunChannel (EIBnetServer *parent, uint8_t channelID,
                              const EIBnet_ConnectRequest & r1)
  : TunChannel (parent->t, channelID)
  , parent (parent)
  , nat (r1.nat)
  , daddr (r1.daddr)
  , caddr (r1.caddr)
{
  timeout.set <UdpTunChannel,&UdpTunChannel::timeout_cb> (this);
  sendtimeout.set <UdpTunChannel,&UdpTunChannel::sendtimeout_cb> (this);
  send_trigger.set<UdpTunChannel,&UdpTunChannel::send_trigger_cb>(this);
  send_trigger.start();
  timeout.start(parent->keepalive, 0);
}

UdpTunChannel::~UdpTunChannel()
{
  TRACEPRINTF (t, 8, "CloseS");
}

void UdpTunChannel::sendTunnelRequest (const CArray& cemi, bool notify)
{
  if (notify)
    {
      assert (!do_send_next);
      do_send_next = true;
    }
  queue (cemi);
}

void UdpTunChannel::sendConfigRequest (const CArray& cemi)
{
  queue (cemi);
}

void UdpTunChannel::queue (const CArray& cemi)
{
  out.push (cemi);
  if (! retries)
    send_trigger.send();
}

void UdpTunChannel::linkStopped (bool err)
{
  stop (err);
}

void UdpTunChannel::sendtimeout_cb(ev::timer &, int)
{
  // Repeats before disconnecting: 03_08_03 2.3 (management), 03_08_04 2.6.1 (tunnelling)
  const int repeats = service->type == CT_CONFIG ? 3 : 1;
  if (retries <= repeats)
    {
      send_trigger.send();
      return;
    }
  CArray p = out.get ();
  t->TracePacket (2, "dropped no-ACK", p.size(), p.data());
  stop(true);
}

void UdpTunChannel::send_trigger_cb(ev::async &, int)
{
  if (out.empty ())
    return;
  EIBNetIPPacket p;
  if (service->type == CT_CONFIG)
    {
      EIBnet_ConfigRequest r;
      r.channel = channelID;
      r.seqno = sno;
      r.CEMI = out.front ();
      p = r.ToPacket (IPV4_UDP);
    }
  else
    {
      EIBnet_TunnelRequest r;
      r.channel = channelID;
      r.seqno = sno;
      r.CEMI = out.front ();
      p = r.ToPacket (IPV4_UDP);
    }
  retries ++;
  sendtimeout.start(service->type == CT_CONFIG ? DEVICE_CONFIGURATION_REQUEST_TIMEOUT
                    : TUNNELING_REQUEST_TIMEOUT, 0);
  parent->mcast->SendToClient (p, daddr);
}

void UdpTunChannel::timeout_cb(ev::timer &, int)
{
  stop(true);
}

void UdpTunChannel::send_disconnect()
{
  if (channelID > 0)
    {
      EIBnet_DisconnectRequest r;
      r.channel = channelID;
      if (GetSourceAddress (t, &caddr, &r.caddr))
        {
          r.caddr.sin_port = parent->Port;
          r.nat = nat;
          parent->SendToClient (r.ToPacket (IPV4_UDP), caddr);
        }
    }
}

void UdpTunChannel::stop(bool err)
{
  TRACEPRINTF (t, 8, "Stop Conn %d", channelID);
  if (!disconnected)
    send_disconnect();
  disconnected = true;
  timeout.stop();
  sendtimeout.stop();
  send_trigger.stop();
  retries = 0;
  parent->drop_connection (std::static_pointer_cast<UdpTunChannel>(shared_from_this()));
  TunChannel::stop(err);
}

void UdpTunChannel::reset_timer()
{
  timeout.set(parent->keepalive, 0);
}

void UdpTunChannel::tunnel_request(EIBnet_TunnelRequest &r1, EIBNetIPSocket *isock)
{
  EIBnet_TunnelACK r2;
  r2.channel = r1.channel;
  r2.seqno = r1.seqno;

  if (rno == ((r1.seqno + 1) & 0xff))
    {
      TRACEPRINTF (t, 8, "Lost ACK for %d", rno);
      isock->SendToClient (r2.ToPacket (IPV4_UDP), daddr);
      return;
    }
  if (rno != r1.seqno)
    {
      TRACEPRINTF (t, 8, "Wrong sequence %d<->%d",
                   r1.seqno, rno);
      return;
    }
  r2.status = service->handleTunnelRequest(r1);
  if (r2.status == E_NO_ERROR) // the client's repeat of a refused frame is refused again
    rno++;
  isock->SendToClient (r2.ToPacket (IPV4_UDP), daddr);

  reset_timer(); // presumably the client is alive if it can send
}

void UdpTunChannel::tunnel_response (EIBnet_TunnelACK &r1)
{
  TRACEPRINTF (t, 8, "TUNNEL_ACK");
  acked (r1.seqno, r1.status,
         service->type == CT_STANDARD || service->type == CT_BUSMONITOR);
}

void UdpTunChannel::config_response (EIBnet_ConfigACK &r1)
{
  TRACEPRINTF (t, 8, "CONFIG_ACK");
  acked (r1.seqno, r1.status, service->type == CT_CONFIG);
}

void UdpTunChannel::acked (uint8_t seqno, uint8_t status, bool type_ok)
{
  if (sno != seqno)
    {
      TRACEPRINTF (t, 8, "Wrong sequence %d<->%d",
                   seqno, sno);
      return;
    }
  if (! retries)
    {
      TRACEPRINTF (t, 8, "Unexpected ACK");
      return;
    }
  if (!type_ok)
    {
      TRACEPRINTF (t, 8, "Unexpected Connection Type");
      return;
    }
  if (status != 0)
    {
      TRACEPRINTF (t, 8, "Wrong status %d", status);
      sendtimeout.stop();
      sendtimeout_cb(sendtimeout, 0);
      return;
    }
  sno++;

  out.get ();
  sendtimeout.stop();
  reset_timer(); // presumably the client is alive if it can ack
  retries = 0;
  next();
}

void UdpTunChannel::next ()
{
  if (!out.empty())
    send_trigger.send();
  else if (do_send_next)
    {
      do_send_next = false;
      service->sent();
    }
}

void UdpTunChannel::config_request(EIBnet_ConfigRequest &r1, EIBNetIPSocket *isock)
{
  EIBnet_ConfigACK r2;
  if (rno == ((r1.seqno + 1) & 0xff))
    {
      r2.channel = r1.channel;
      r2.seqno = r1.seqno;
      isock->SendToClient (r2.ToPacket (IPV4_UDP), daddr);
      return;
    }
  if (rno != r1.seqno)
    {
      TRACEPRINTF (t, 8, "Wrong sequence %d<->%d",
                   r1.seqno, rno);
      return;
    }
  r2.channel = r1.channel;
  r2.seqno = r1.seqno;
  r2.status = service->handleConfigRequest(r1);
  if (r2.status == E_NO_ERROR) // the client's repeat of a refused frame is refused again
    rno++;
  isock->SendToClient (r2.ToPacket (IPV4_UDP), daddr);

  reset_timer();
}
