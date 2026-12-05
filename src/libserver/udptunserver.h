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

/**
 * @file
 * @ingroup KNX_03_08_01
 * KNXnet/IP
 * @{
 */

#ifndef UDPTUN_SERVER_H
#define UDPTUN_SERVER_H

#include <ev++.h>

#include "eibnetip.h"
#include "tunchannel.h"

class EIBnetServer;

/** Tunnelling channel over UDP: sequence counters, ACKs, retries and heartbeat */
class UdpTunChannel : public TunChannel
{
public:
  UdpTunChannel (EIBnetServer *parent, uint8_t channelID, const EIBnet_ConnectRequest & r1);
  virtual ~UdpTunChannel ();
  void stop(bool err) override;

  void sendTunnelRequest(const CArray& cemi, bool notify = false) override;
  void sendConfigRequest(const CArray& cemi) override;
  void linkStopped(bool err) override;
  bool confirmsLate() const override
  {
    return true;
  }
  bool unregistersLinkLater() const override
  {
    return true;
  }

  EIBnetServer *parent;

  int retries = 0;
  bool nat;

  ev::timer timeout;
  void timeout_cb(ev::timer &w, int revents);
  void send_disconnect();
  bool disconnected = false; // the client knows the channel is gone

  ev::timer sendtimeout;
  void sendtimeout_cb(ev::timer &w, int revents);
  ev::async send_trigger;
  void send_trigger_cb(ev::async &w, int revents);
  bool do_send_next = false;
  Queue < CArray > out;
  void reset_timer();

  struct sockaddr_in daddr;
  struct sockaddr_in caddr;

  // handle various packets from the connection
  void tunnel_request(EIBnet_TunnelRequest &r1, EIBNetIPSocket *isock);
  void tunnel_response(EIBnet_TunnelACK &r1);
  void config_request(EIBnet_ConfigRequest &r1, EIBNetIPSocket *isock);
  void config_response (EIBnet_ConfigACK &r1);

private:
  void queue (const CArray& cemi);
  void next ();
  void acked (uint8_t seqno, uint8_t status, bool type_ok);
};

using UdpTunChannelPtr = std::shared_ptr<UdpTunChannel>;

#endif

/** @} */
