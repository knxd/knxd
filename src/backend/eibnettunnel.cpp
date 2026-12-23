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

#include "eibnettunnel.h"
#include "emi.h"
#include "cm_tp1.h"

#define NO_MAP
#include "nat.h"

EIBNetIPTunnel::EIBNetIPTunnel (const LinkConnectPtr_& c, IniSectionPtr& s)
  : HWBusDriver(c,s)
{
  t->setAuxName("ipt");
}

EIBNetIPTunnel::~EIBNetIPTunnel ()
{
  TRACEPRINTF (t, 2, "Close A");
  // restart();
  is_stopped();
}

void EIBNetIPTunnel::is_stopped()
{
  acktimeout.stop();
  conntimeout.stop();
  stoptimeout.stop();
  sendtrigger.stop();
  stoptrigger.stop();
  stopping = false;
  delete sock;
  sock = nullptr;
}

void EIBNetIPTunnel::stop(bool err)
{
  if (stopping)
    {
      stop_error = stop_error || err;
      return;
    }

  if (sock && mod != 0 && channel != -1)
    {
      stopping = true;
      stop_error = err;
      acktimeout.stop();
      conntimeout.stop();
      sendtrigger.stop();
      restart(true);
      return;
    }

  is_stopped();
  HWBusDriver::stop(err);
}

void EIBNetIPTunnel::stoptimeout_cb(ev::timer &, int)
{
  if (stopping)
    stoptrigger.send();
}

void EIBNetIPTunnel::stoptrigger_cb(ev::async &, int)
{
  if (!stopping)
    return;

  bool err = stop_error;
  is_stopped();
  HWBusDriver::stop(err);
}

bool
EIBNetIPTunnel::setup()
{
  // Force queuing so that a broken or unreachable server can't disable the whole system
  if (!assureFilter("queue", true))
    return false;

  if (!HWBusDriver::setup())
    return false;
  dest = cfg->value("ip-address","");
  if (!dest.size())
    {
      ERRORPRINTF (t, E_ERROR | 23, "The 'ipt' driver, section %s, requires an 'ip-address=' option", cfg->name);
      return false;
    }
  port = cfg->value("dest-port",3671);
  sport = cfg->value("src-port",0);
  NAT = cfg->value("nat",false);
  monitor = cfg->value("monitor",false);
  if(NAT)
    {
      srcip = cfg->value("nat-ip","0.0.0.0");
      dataport = cfg->value("data-port",0);
    }
  heartbeat_time = cfg->value("heartbeat-timer",30);
  heartbeat_limit = cfg->value("heartbeat-retries",3);
  return true;
}

void
EIBNetIPTunnel::start()
{
  TRACEPRINTF (t, 2, "Open");

  acktimeout.set <EIBNetIPTunnel,&EIBNetIPTunnel::acktimeout_cb> (this);
  conntimeout.set <EIBNetIPTunnel,&EIBNetIPTunnel::conntimeout_cb> (this);
  stoptimeout.set <EIBNetIPTunnel,&EIBNetIPTunnel::stoptimeout_cb> (this);
  sendtrigger.set <EIBNetIPTunnel,&EIBNetIPTunnel::sendtrigger_cb> (this);
  stoptrigger.set <EIBNetIPTunnel,&EIBNetIPTunnel::stoptrigger_cb> (this);

  sendtrigger.start();
  stoptrigger.start();

  sock = nullptr;
  stopping = false;
  stop_error = false;
  if (!GetHostIP (t, &caddr, dest))
    goto ex;
  caddr.sin_port = htons (port);
  if (!GetSourceAddress (t, &caddr, &raddr))
    goto ex;
  raddr.sin_port = htons (sport);
  NAT = false;
  sock = new EIBNetIPSocket (raddr, t);
  if (!sock->init ())
    goto ex;
  raddr.sin_port = sock->port();
  sock->on_recv.set<EIBNetIPTunnel,&EIBNetIPTunnel::read_cb>(this);
  sock->on_error.set<EIBNetIPTunnel,&EIBNetIPTunnel::error_cb>(this);

  if (srcip.size())
    {
      if (!GetHostIP (t, &saddr, srcip))
        goto ex;
      saddr.sin_port = htons (sport);
      NAT = true;
    }
  else
    saddr = raddr;
  sock->sendaddr = caddr;
  sock->recvaddr = caddr;
  sock->recvall = 0;
  support_busmonitor = true;
  connect_busmonitor = false;

  {
    EIBnet_ConnectRequest creq = get_creq();
    EIBNetIPPacket p = creq.ToPacket (IPV4_UDP);
    sock->sendaddr = caddr;
    sock->Send (p);
  }
  conntimeout.start(CONNECT_REQUEST_TIMEOUT,0);

  TRACEPRINTF (t, 2, "Opened");
  out.clear();
  return;
ex:
  if (sock)
    {
      delete sock;
      sock = nullptr;
    }
  is_stopped();
  stopped(true);
}

void
EIBNetIPTunnel::error_cb ()
{
  ERRORPRINTF (t, E_ERROR | 20, "Communication error: %s", strerror(errno));
  stop(true);
}

void
EIBNetIPTunnel::read_cb (EIBNetIPPacket *p1)
{
  LDataPtr c;

  switch (p1->service)
    {
    case CONNECTION_RESPONSE:
    {
      EIBnet_ConnectResponse cresp;
      if (mod)
        goto err;
      if (parseEIBnet_ConnectResponse (*p1, cresp))
        {
          TRACEPRINTF (t, 1, "Recv wrong connection response");
          break;
        }
      if (cresp.status != 0)
        {
          TRACEPRINTF (t, 1, "Connect failed with error %02X", cresp.status);
          if (cresp.status == 0x23 && support_busmonitor && monitor)
            {
              TRACEPRINTF (t, 1, "Disable busmonitor support");
              restart();
              return;
              // support_busmonitor = false;
              // connect_busmonitor = false;

              // EIBnet_ConnectRequest creq = get_creq();
              // creq.CRI[1] = 0x02;

              // EIBNetIPPacket p = creq.ToPacket (IPV4_UDP);
              // TRACEPRINTF (t, 1, "Connectretry");
              // sock->Send (p, caddr);
              // conntimeout.start(10,0);
            }
          break;
        }
      if (cresp.CRD.size() != 3)
        {
          TRACEPRINTF (t, 1, "Recv wrong connection response");
          break;
        }

      auto cn = std::dynamic_pointer_cast<LinkConnect>(conn.lock());
      if (cn != nullptr)
        cn->setAddress((cresp.CRD[1] << 8) | cresp.CRD[2]);
      auto f = findFilter("single");
      if (f != nullptr)
        std::dynamic_pointer_cast<NatL2Filter>(f)->setAddress((cresp.CRD[1] << 8) | cresp.CRD[2]);

      // TODO else reject
      daddr = cresp.daddr;
      if (!cresp.nat)
        {
          if (NAT)
            {
              daddr.sin_addr = caddr.sin_addr;
              if (dataport != 0)
                daddr.sin_port = htons (dataport);
            }
        }
      channel = cresp.channel;
      mod = 1;
      sendtrigger.send();
      sno = 0;
      rno = 0;
      sock->recvaddr2 = daddr;
      sock->recvall = 3;
      if (heartbeat_time)
        conntimeout.start(heartbeat_time,0);
      heartbeat = 0;
      HWBusDriver::start();
      break;
    }
    case TUNNEL_REQUEST:
    {
      EIBnet_TunnelRequest treq;
      if (mod == 0)
        {
          TRACEPRINTF (t, 1, "Not connected");
          goto err;
        }
      if (parseEIBnet_TunnelRequest (*p1, treq))
        {
          TRACEPRINTF (t, 1, "Invalid request");
          break;
        }
      if (treq.channel != channel)
        {
          TRACEPRINTF (t, 1, "Not for us (treq.chan %d != %d)", treq.channel,channel);
          break;
        }
      if (((treq.seqno + 1) & 0xff) == rno)
        {
          EIBnet_TunnelACK tresp;
          tresp.status = 0;
          tresp.channel = channel;
          tresp.seqno = treq.seqno;

          EIBNetIPPacket p = tresp.ToPacket (IPV4_UDP);
          sock->Send (p, daddr);
          sock->recvall = 0;
          break;
        }
      if (treq.seqno != rno)
        {
          TRACEPRINTF (t, 1, "Wrong sequence %d<->%d",
                       treq.seqno, rno);
          if (treq.seqno < rno)
            treq.seqno += 0x100;
          if (treq.seqno >= rno + 5)
            restart();
          break;
        }
      rno++;
      if (rno > 0xff)
        rno = 0;
      EIBnet_TunnelACK tresp;
      tresp.status = 0;
      tresp.channel = channel;
      tresp.seqno = treq.seqno;

      EIBNetIPPacket p = tresp.ToPacket (IPV4_UDP);
      sock->Send (p, daddr);

      //Confirmation
      if (treq.CEMI[0] == 0x2E)
        {
          break;
        }
      if (treq.CEMI[0] == 0x2B)
        {
          LBusmonPtr l2 = CEMI_to_Busmonitor (treq.CEMI, std::dynamic_pointer_cast<Driver>(shared_from_this()));
          if (l2)
            recv_L_Busmonitor (std::move(l2));
          else
            t->TracePacket (2, "unparseable busmonitor frame", treq.CEMI);
          break;
        }
      if (treq.CEMI[0] != 0x29)
        {
          TRACEPRINTF (t, 1, "Unexpected CEMI Type %02X",
                       treq.CEMI[0]);
          break;
        }
      c = CEMI_to_L_Data (treq.CEMI, t);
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
          break;
        }
      TRACEPRINTF (t, 1, "Unknown CEMI");
      break;
    }
    case TUNNEL_RESPONSE:
    {
      EIBnet_TunnelACK tresp;
      if (mod == 0)
        {
          TRACEPRINTF (t, 1, "Not connected");
          goto err;
        }
      if (parseEIBnet_TunnelACK (*p1, tresp))
        {
          TRACEPRINTF (t, 1, "Invalid response");
          break;
        }
      if (tresp.channel != channel)
        {
          TRACEPRINTF (t, 1, "Not for us (tresp.chan %d != %d)", tresp.channel,channel);
          break;
        }
      if (tresp.seqno != sno)
        {
          TRACEPRINTF (t, 1, "Wrong sequence %d<->%d",
                       tresp.seqno, sno);
          break;
        }
      if (tresp.status)
        {
          TRACEPRINTF (t, 1, "Error in ACK %d", tresp.status);
          break;
        }
      if (mod == 2)
        {
          sno++;
          if (sno > 0xff)
            sno = 0;
          out.clear();
          send_Next();
          mod = 1;
          sendtrigger.send();
          retry = 0;
        }
      else
        TRACEPRINTF (t, 1, "Unexpected ACK mod=%d",mod);
      break;
    }
    case CONNECTIONSTATE_RESPONSE:
    {
      EIBnet_ConnectionStateResponse csresp;
      if (parseEIBnet_ConnectionStateResponse (*p1, csresp))
        {
          TRACEPRINTF (t, 1, "Invalid response");
          break;
        }
      if (csresp.channel != channel)
        {
          TRACEPRINTF (t, 1, "Not for us (csresp.chan %d != %d)", csresp.channel,channel);
          break;
        }
      if (csresp.status == 0)
        {
          if (heartbeat > 0)
            {
              heartbeat = 0;
              TRACEPRINTF (t, 1, "got Connection State Response");
            }
          else
            TRACEPRINTF (t, 1, "Duplicate Connection State Response");
        }
      else if (csresp.status == 0x21)
        {
          TRACEPRINTF (t, 1, "Connection State Response: not connected");
          restart();
        }
      else
        {
          TRACEPRINTF (t, 1, "Connection State Response Error %02x", csresp.status);
          stop(true);
        }
      break;
    }
    case DISCONNECT_REQUEST:
    {
      EIBnet_DisconnectRequest dreq;
      if (mod == 0)
        {
          TRACEPRINTF (t, 1, "Not connected");
          goto err;
        }
      if (parseEIBnet_DisconnectRequest (*p1, dreq))
        {
          TRACEPRINTF (t, 1, "Invalid request");
          break;
        }
      if (dreq.channel != channel)
        {
          TRACEPRINTF (t, 1, "Not for us (dreq.chan %d != %d)", dreq.channel,channel);
          break;
        }

      EIBnet_DisconnectResponse dresp;
      dresp.channel = channel;
      dresp.status = 0;

      EIBNetIPPacket p = dresp.ToPacket (IPV4_UDP);
      t->TracePacket (1, "SendDis", p.data);
      sock->Send (p, caddr);
      sock->recvall = 0;
      mod = 0;
      conntimeout.start(0.1,0);
      break;
    }
    case DISCONNECT_RESPONSE:
    {
      EIBnet_DisconnectResponse dresp;
      if (mod == 0 && !stopping)
        {
          TRACEPRINTF (t, 1, "Not connected");
          break;
        }
      if (parseEIBnet_DisconnectResponse (*p1, dresp))
        {
          TRACEPRINTF (t, 1, "Invalid request");
          break;
        }
      if (dresp.channel != channel)
        {
          TRACEPRINTF (t, 1, "Not for us (dresp.chan %d != %d)", dresp.channel,channel);
          break;
        }
      if (stopping)
        {
          stoptimeout.stop();
          stoptrigger.send();
        }
      else
        conntimeout.start(0.1,0);

      mod = 0;
      sock->recvall = 0;
      TRACEPRINTF (t, 1, "Disconnected");
      break;
    }
    default:
err:
      TRACEPRINTF (t, 1, "Recv unexpected service %04X", p1->service);
    }
  delete p1;
}

void
EIBNetIPTunnel::send_L_Data (LDataPtr l)
{
  assert(out.size() == 0);
  out = L_Data_ToCEMI (0x11, l);
  sendtrigger.send();
}

void EIBNetIPTunnel::sendtrigger_cb(ev::async &, int)
{
  if (mod != 1 || out.size() == 0)
    return;

  EIBnet_TunnelRequest treq;
  treq.channel = channel;
  treq.seqno = sno;
  treq.CEMI = out;

  EIBNetIPPacket p = treq.ToPacket (IPV4_UDP);
  t->TracePacket (1, "SendTunnel", p.data);
  sock->Send (p, daddr);
  mod = 2;
  acktimeout.start(1,0);
}

void EIBNetIPTunnel::conntimeout_cb(ev::timer &, int)
{
  if (mod)
    {
      if (heartbeat < heartbeat_limit)
        {
          EIBnet_ConnectionStateRequest csreq;
          csreq.nat = saddr.sin_addr.s_addr == 0;
          csreq.caddr = saddr;
          csreq.channel = channel;

          EIBNetIPPacket p = csreq.ToPacket (IPV4_UDP);
          TRACEPRINTF (t, 1, "Heartbeat");
          sock->Send (p, caddr);
          heartbeat++;
          if (heartbeat_time)
            conntimeout.start(heartbeat_time,0);
        }
      else
        {
          ERRORPRINTF (t, E_ERROR | 10, "Heartbeat messages unanswered");
          restart();
        }
    }
  else
    {
      TRACEPRINTF (t, 1, "Connect timed out");
      is_stopped();
      stop(true);
      // EIBnet_ConnectRequest creq = get_creq();
      // creq.CRI[1] =
      // ((connect_busmonitor && support_busmonitor) ? 0x80 : 0x02);

      // TRACEPRINTF (t, 1, "Connectretry");
      // EIBNetIPPacket p = creq.ToPacket (IPV4_UDP);
      // sock->Send (p, caddr);
      // conntimeout.start(10,0);
    }
}

void
EIBNetIPTunnel::restart(bool graceful_stop)
{
  if (mod == 0)
    return;
  TRACEPRINTF (t, 1, "Disconnecting");
  EIBnet_DisconnectRequest dreq;
  dreq.caddr = saddr;
  dreq.channel = channel;

  if (channel != -1)
    {
      EIBNetIPPacket p = dreq.ToPacket (IPV4_UDP);
      sock->Send (p, caddr);
    }
  sock->recvall = 0;
  mod = 0;
  if (graceful_stop)
    stoptimeout.start(1, 0);
  else
    conntimeout.start(0.1, 0);
}

void
EIBNetIPTunnel::acktimeout_cb(ev::timer &, int)
{
  if (mod != 2)
    return;
  if (retry++ > 3)
    {
      out.clear();
      TRACEPRINTF (t, 1, "Too many retransmits, disconnecting");
      restart();
    }
  else
    TRACEPRINTF (t, 1, "Retry");
  mod = 1;
  sendtrigger.send();
}

