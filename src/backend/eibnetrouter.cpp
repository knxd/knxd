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
#include <net/if.h>
#include <sys/socket.h>

#include "eibnetrouter.h"
#include "emi.h"
#include "config.h"
#include "cm_tp1.h"

EIBNetIPRouter::EIBNetIPRouter (const LinkConnectPtr_& c, IniSectionPtr& s)
  : HWBusDriver(c,s)
{
  t->setAuxName("ip");
  busy_timer.set<EIBNetIPRouter,&EIBNetIPRouter::busy_cb>(this);
}

void
EIBNetIPRouter::start()
{
  struct sockaddr_in baddr;
  struct ip_mreqn mcfg;
  TRACEPRINTF (t, 2, "Open");
  memset (&baddr, 0, sizeof (baddr));
#ifdef HAVE_SOCKADDR_IN_LEN
  baddr.sin_len = sizeof (baddr);
#endif
  baddr.sin_family = AF_INET;
  baddr.sin_port = htons (port);
  baddr.sin_addr.s_addr = htonl (INADDR_ANY);
  sock = new EIBNetIPSocket (baddr, t);
  if (!sock->init ())
    goto err_out;
  sock->on_recv.set<EIBNetIPRouter,&EIBNetIPRouter::read_cb>(this);

  if (! sock->SetInterface(interface))
    {
      ERRORPRINTF (t, E_ERROR | 58, "interface %s not recognized", interface);
      goto err_out;
    }
  if (multicast_ttl != 0)
    sock->SetMulticastTTL(multicast_ttl);

  sock->recvall = 2;
  if (GetHostIP (t, &sock->sendaddr, multicastaddr) == 0)
    goto err_out;
  sock->sendaddr.sin_port = htons (port);
  if (!GetSourceAddress (t, &sock->sendaddr, &sock->localaddr))
    goto err_out;
  sock->localaddr.sin_port = sock->sendaddr.sin_port;

  mcfg.imr_multiaddr = sock->sendaddr.sin_addr;
  mcfg.imr_address.s_addr = htonl (INADDR_ANY);
  mcfg.imr_ifindex = if_nametoindex(interface.c_str());
  if (!sock->SetMulticast (mcfg))
    goto err_out;
  TRACEPRINTF (t, 2, "Opened");
  HWBusDriver::start();
  return;

err_out:
  delete sock;
  sock = 0;
  stopped(true);
}

void
EIBNetIPRouter::stop(bool err)
{
  stop_();
  HWBusDriver::stop(err);
}

void
EIBNetIPRouter::stop_()
{
  busy_timer.stop();
  held.reset();
  if (sock)
    {
      delete sock;
      sock = nullptr;
    }
}

EIBNetIPRouter::~EIBNetIPRouter ()
{
  stop_();
  TRACEPRINTF (t, 2, "Destroy");
}

bool
EIBNetIPRouter::setup()
{
  if (!assureFilter("pace"))
    return false;
  if(!HWBusDriver::setup())
    return false;
  multicastaddr = cfg->value("multicast-address","224.0.23.12");
  port = cfg->value("port",3671);
  interface = cfg->value("interface","");
  monitor = cfg->value("monitor",false);
  multicast_ttl = cfg->value("multicast-ttl", 0);
  return true;
}

void
EIBNetIPRouter::send_L_Data (LDataPtr l)
{
  ev::tstamp now = ev::now(EV_DEFAULT);
  if (now < busy_until)
    {
      // send_Next() is only called once the frame is out, which holds the queue
      held = std::move(l);
      busy_timer.start(busy_until - now, 0);
      return;
    }
  EIBNetIPPacket p;
  p.data = L_Data_ToCEMI (0x29, l);
  p.service = ROUTING_INDICATION;
  sock->Send (p);
  send_Next();
}

void
EIBNetIPRouter::busy_cb(ev::timer &, int)
{
  if (held)
    send_L_Data (std::move(held));
}

void
EIBNetIPRouter::routing_busy(const CArray &data)
{
  // structure length, device state, wait time (ms), control field
  if (data.size() < 6 || data[0] < 6)
    {
      TRACEPRINTF (t, 2, "Short ROUTING_BUSY (%d)", data.size());
      return;
    }
  unsigned wait = (data[2] << 8) | data[3];
  unsigned control = (data[4] << 8) | data[5];
  if (control != 0)
    return; // only a control field of 0 applies to every device

  // Several routers can be busy: each one received during the pause adds
  // up to 50 ms at random, so the routers don't all resume at once.
  ev::tstamp now = ev::now(EV_DEFAULT);
  if (now >= busy_until)
    busy_count = 0;
  busy_count++;
  ev::tstamp until = now + wait / 1000.0
                     + (double) random() / RAND_MAX * busy_count * 0.05;
  if (until > busy_until)
    busy_until = until;
  TRACEPRINTF (t, 2, "ROUTING_BUSY: pausing %.3f s", busy_until - now);
  if (held)
    {
      busy_timer.stop();
      busy_timer.start(busy_until - now, 0);
    }
}

void
EIBNetIPRouter::read_cb(EIBNetIPPacket *p)
{
  if (p->service == ROUTING_BUSY)
    {
      routing_busy (p->data);
      delete p;
      return;
    }
  if (p->service != ROUTING_INDICATION)
    {
      delete p;
      return;
    }
  if (p->data.size() < 2 || p->data[0] != 0x29)
    {
      if (p->data.size() < 2)
        {
          TRACEPRINTF (t, 2, "No payload (%d)", p->data.size());
        }
      else
        {
          TRACEPRINTF (t, 2, "Payload not L_Data.ind (%02x)", p->data[0]);
        }
      delete p;
      return;
    }

  LDataPtr c = CEMI_to_L_Data (p->data, t);
  delete p;
  if (c)
    {
      if (!monitor)
        recv_L_Data (std::move(c));
      else
        {
          LBusmonPtr p1 = LBusmonPtr(new L_Busmon_PDU ());
          p1->lpdu = L_Data_to_CM_TP1 (c);
          recv_L_Busmonitor (std::move(p1));
        }
    }
}
