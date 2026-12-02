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

#ifndef EIBNET_ROUTER_H
#define EIBNET_ROUTER_H

#include "link.h"
#include "eibnetip.h"

/** EIBnet/IP routing backend */
DRIVER(EIBNetIPRouter,ip)
{
  /** EIBnet/IP socket */
  EIBNetIPSocket *sock;

  std::string interface;
  std::string multicastaddr;
  uint16_t port;
  bool monitor;
  int multicast_ttl = 0;

  void read_cb(EIBNetIPPacket *p);
  void stop_();

  /** ROUTING_BUSY flow control (03_08_05 2.3.5): hold sending until then */
  ev::timer busy_timer;
  ev::tstamp busy_until = 0;
  unsigned busy_count = 0;
  LDataPtr held;
  void routing_busy(const CArray &data);
  void busy_cb(ev::timer &w, int revents);
public:
  EIBNetIPRouter (const LinkConnectPtr_& c, IniSectionPtr& s);
  virtual ~EIBNetIPRouter ();
  bool setup();
  void start();
  void stop(bool err);

  void send_L_Data (LDataPtr l);

};

#endif
