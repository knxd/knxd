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

#include "tcptunserver.h"
#include "config.h"

#include <unistd.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>

TcpTunConn::TcpTunConn(TcpTunServerBase *parent, uint32_t connectionID, int fd)
  : t(TracePtr(new Trace(*parent->t)))
  , sendbuf(fd)
  , recvbuf(fd)
  , connectionID(connectionID)
  , fd(fd)
{
  this->parent = parent;

  recvbuf.on_read.set<TcpTunConn, &TcpTunConn::read_cb>(this);
  recvbuf.on_error.set<TcpTunConn, &TcpTunConn::error_cb>(this);
  sendbuf.on_error.set<TcpTunConn, &TcpTunConn::error_cb>(this);

  timeout.set<TcpTunConn,&TcpTunConn::timeout_cb>(this);
  timeout.start(parent->keepalive, 0);

  // Get address of local host
  sockaddr_in localSocketAddress;
  socklen_t len = sizeof(localSocketAddress);
  if (getsockname(fd, (struct sockaddr *)&localSocketAddress, &len) != 0 ||
      len != sizeof(localSocketAddress) ||
      localSocketAddress.sin_family != AF_INET)
    {
      char str[64];
      snprintf(str, sizeof(str), "stream-%u", connectionID);
      t->setAuxName(str);
    }
  else
    {
      char addrStr[INET_ADDRSTRLEN];
      if (inet_ntop(localSocketAddress.sin_family, &localSocketAddress.sin_addr, addrStr, sizeof(addrStr)))
        {
          char addrPortStr[INET_ADDRSTRLEN + 6];
          snprintf(addrPortStr, sizeof(addrPortStr), "%s:%hu", addrStr, ntohs(localSocketAddress.sin_port));
          t->setAuxName(addrPortStr);
        }
      else
        {
          t->setAuxName("addr-error");
        }
    }
}

TcpTunConn::~TcpTunConn()
{
  TRACEPRINTF (t, 8, "Closing TcpTunConn");
}

void TcpTunConn::reset_timer()
{
  timeout.set(parent->keepalive, 0);
}

void
TcpTunConn::error_cb()
{
  TRACEPRINTF (t, 8, "TcpTunConn communication error");
  peer_gone = true;
  stop(true);
}

size_t
TcpTunConn::read_cb(uint8_t *buf, size_t len)
{
  size_t done = 0;
  for (;;) {
    if (len < HEADER_SIZE_10)
      return done;
    if (buf[0] != HEADER_SIZE_10 || buf[1] != KNXNETIP_VERSION_10)
      {
        stop(true);
        return done;
      }
    int tlen = (buf[4] << 8) | buf[5];
    if (tlen > len)
      return done;
  
    t->TracePacket(0, "TCP recv", tlen, buf);

    CArray data(buf, tlen);
    std::unique_ptr<EIBNetIPPacket> packet(EIBNetIPPacket::fromPacket(data, routeBackAddr(), IPV4_TCP));
    if (!packet)
      {
        stop(true);
        return done;
      }

    handlePacket(*packet);
    done += tlen;
    buf += tlen;
    len -= tlen;
  }
}

void TcpTunConn::timeout_cb(ev::timer &, int)
{
  TRACEPRINTF (t, 8, "Timeout for TCP connection");

  stop(true);
}

int TcpTunConn::getFreeChannelID()
{
  uint8_t res = this->lastChannelID;

  while (true)
    {
      res = (res + 1) & 0xff;

      // Channel res is free
      if (this->channels.find(res) == this->channels.end())
        {
          this->lastChannelID = res;
          return res;
        }

      // No channel is free
      if (res == this->lastChannelID)
        {
          return -1;
        }
    }
}

void TcpTunConn::closeChannel(const TunChannelPtr& channel, bool announce)
{
  TRACEPRINTF (t, 8, "Closing channel %d", channel->channelID);

  if (announce)
    {
      EIBnet_DisconnectRequest r;
      r.channel = channel->channelID;
      r.caddr = routeBackAddr();
      send(r.ToPacket(IPV4_TCP));
    }
  channel->stop(false);

  this->channels.erase(channel->channelID);
}

TcpTunChannelPtr TcpTunConn::findChannel(uint8_t channelID)
{
  auto it = this->channels.find(channelID);
  if (it == this->channels.end())
    return TcpTunChannelPtr();
  return it->second;
}

void TcpTunConn::stop(bool err)
{
  TRACEPRINTF (t, 8, "Stop Conn");

  // Close all channels
  while (true)
    {
      auto it = this->channels.begin();
      if (it == this->channels.end())
        break;
      closeChannel(it->second, !peer_gone);
    }

  sendbuf.stop();
  recvbuf.stop();

  close(fd);
  fd = -1;

  timeout.stop();

  parent->deregister(shared_from_this());
}

void
TcpTunConn::start()
{
  if (running)
    return;
  if (fd == -1)
    return;

  sendbuf.start();
  recvbuf.start();

  running = true;
}

bool TcpTunConn::setup()
{
  return true;
}

void
TcpTunConn::send(const EIBNetIPPacket& p)
{
  CArray data = p.ToPacket();

  t->TracePacket(0, "TCP send", data.size(), data.data());

  if (fd >= 0)
    sendbuf.write(data.data(), data.size());
}

void
TcpTunConn::handlePacket(const EIBNetIPPacket &p1)
{
  if (p1.service == CONNECTIONSTATE_REQUEST)
    {
      EIBnet_ConnectionStateRequest r1;
      EIBnet_ConnectionStateResponse r2;

      if (parseEIBnet_ConnectionStateRequest(p1, r1))
        {
          t->TracePacket(2, "unparseable CONNECTIONSTATE_REQUEST", p1.data);
          return;
        }

      reset_timer();

      r2.channel = r1.channel;
      auto channel = findChannel(r1.channel);
      if (!channel)
        {
          r2.status = E_CONNECTION_ID;
          send(r2.ToPacket(IPV4_TCP));
          return;
        }

      TRACEPRINTF (t, 8, "CONNECTIONSTATE_REQUEST");

      send(r2.ToPacket(IPV4_TCP));
      return;
    }

  if (p1.service == DISCONNECT_REQUEST)
    {
      EIBnet_DisconnectRequest r1;
      EIBnet_DisconnectResponse r2;
      if (parseEIBnet_DisconnectRequest(p1, r1))
        {
          t->TracePacket (2, "unparseable DISCONNECT_REQUEST", p1.data);
          return;
        }

      reset_timer();

      r2.channel = r1.channel;
      auto channel = findChannel(r1.channel);
      if (!channel)
        {
          r2.status = E_CONNECTION_ID;
          send(r2.ToPacket(IPV4_TCP));
          return;
        }

      TRACEPRINTF (t, 8, "DISCONNECT_REQUEST");

      closeChannel(channel);

      r2.status = 0;
      send(r2.ToPacket(IPV4_TCP));
      return;
    }

  if (p1.service == CONNECTION_REQUEST)
    {
      EIBnet_ConnectRequest r1;
      EIBnet_ConnectResponse r2;
      // For TCP, the "Route Back" HPAI must be used.
      // See ISO 22510:2019 section 5.2.8.6.2
      r2.daddr = routeBackAddr();
      if (parseEIBnet_ConnectRequest(p1, r1))
        {
          t->TracePacket(2, "unparseable CONNECTION_REQUEST", p1.data);
          return;
        }

      reset_timer();

      handleConnectRequest(r1, r2,
                           [this]() -> TunChannelPtr
                           {
                             int id = getFreeChannelID();
                             if (id < 0)
                               return nullptr;
                             return std::make_shared<TcpTunChannel>(shared_from_this(), id);
                           },
                           [this](const TunChannelPtr& c)
                           {
                             channels[c->channelID] = std::static_pointer_cast<TcpTunChannel>(c);
                           },
                           std::dynamic_pointer_cast<Server>(parent->shared_from_this()), parent->tunnel_cfg, t);

      send(r2.ToPacket(IPV4_TCP));
      return;
    }

  if (p1.service == TUNNEL_REQUEST)
    {
      EIBnet_TunnelRequest r1;
      if (parseEIBnet_TunnelRequest(p1, r1))
        {
          t->TracePacket(2, "unparseable TUNNEL_REQUEST", p1.data);
          return;
        }

      reset_timer();

      auto channel = findChannel(r1.channel);
      if (!channel)
        {
          TRACEPRINTF (t, 8, "TUNNEL_REQUEST on unknown channel %d", r1.channel);
          return;
        }

      channel->receiveTunnelRequest(r1);

      return;
    }

  if (p1.service == DEVICE_CONFIGURATION_REQUEST)
    {
      EIBnet_ConfigRequest r1;
      if (parseEIBnet_ConfigRequest(p1, r1))
        {
          t->TracePacket(2, "unparseable DEVICE_CONFIGURATION_REQUEST", p1.data);
          return;
        }

      reset_timer();

      auto channel = findChannel(r1.channel);
      if (!channel)
        {
          TRACEPRINTF (t, 8, "DEVICE_CONFIGURATION_REQUEST on unknown channel %d", r1.channel);
          return;
        }

      TRACEPRINTF (t, 8, "CONFIG_REQ on channel %d",r1.channel);

      channel->receiveConfigRequest(r1);

      return;
    }

  TRACEPRINTF (t, 8, "Unexpected service type: %04x", p1.service);
}

TcpTunChannel::TcpTunChannel(const TcpTunConnPtr& connection, uint8_t channelID)
  : TunChannel(connection->t, channelID)
  , connection(connection)
{
}

void TcpTunChannel::send(const EIBNetIPPacket& p)
{
  auto connection = this->connection.lock();
  if (!connection)
    {
      TRACEPRINTF (t, 8, "Attempt to send a request without a connection");
      return;
    }
  connection->send(p);
  sno = (sno + 1) & 0xff;
}

void TcpTunChannel::sendTunnelRequest(const CArray& cemi, bool notify)
{
  EIBnet_TunnelRequest r;
  r.channel = channelID;
  r.seqno = sno;
  r.CEMI = cemi;
  send(r.ToPacket(IPV4_TCP));
  // Written to the stream buffer: as delivered as it gets on TCP.
  if (notify && service)
    service->sent();
}

void TcpTunChannel::sendConfigRequest(const CArray& cemi)
{
  EIBnet_ConfigRequest r;
  r.channel = channelID;
  r.seqno = sno;
  r.CEMI = cemi;
  send(r.ToPacket(IPV4_TCP));
}

void TcpTunChannel::linkStopped(bool)
{
  auto connection = this->connection.lock();
  if (connection)
    connection->closeChannel(shared_from_this(), true);
}

void TcpTunChannel::receiveTunnelRequest(EIBnet_TunnelRequest &r1)
{
  // The sequence number is not checked on TCP. See ISO 22510:2019 section 5.2.5.3.4
  rno++;

  if (!service)
    {
      TRACEPRINTF (t, 8, "No tunnel service set");
      return;
    }

  uint8_t status = service->handleTunnelRequest(r1);

  // Note: There are no TUNNELLING_ACKs with TCP, so no way to return the status
  if (status)
    TRACEPRINTF (t, 8, "TCP TUNNELLING_REQUEST failed (%d)", status);
}

void TcpTunChannel::receiveConfigRequest(EIBnet_ConfigRequest &r1)
{
  // The sequence number is not checked on TCP. See ISO 22510:2019 section 5.2.5.3.4
  rno++;

  if (!service)
    {
      TRACEPRINTF (t, 8, "No tunnel service set");
      return;
    }

  uint8_t status = service->handleConfigRequest(r1);

  // Note: There are no DEVICE_CONFIGURATION_ACKs with TCP, so no way to return
  // the status
  if (status)
    TRACEPRINTF (t, 8, "TCP DEVICE_CONFIGURATION_REQUEST failed (%d)", status);
}

TcpTunServerBase::TcpTunServerBase(BaseRouter& r, IniSectionPtr& s)
  : NetServerBase(r,s)
  , tunnel_cfg(s->sub("tunnel",false))
{
  t->setAuxName("tcptunsrv");
}

TcpTunServerBase::~TcpTunServerBase()
{
  if (fd >= 0)
    close(fd);
}

void
TcpTunServerBase::setupConnection(int cfd)
{
  int val = 1;
  setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof (val));
}

ClientConnBasePtr
TcpTunServerBase::createConnection(int cfd)
{
  auto connection = std::shared_ptr<TcpTunConn>(new TcpTunConn(this, ++lastConnectionID, cfd));

  return connection;
}

void
TcpTunServerBase::stop(bool err)
{
  if (fd >= 0)
    {
      close(fd);
      fd = -1;
    }
  NetServerBase::stop(err);
}

TcpTunServer::TcpTunServer(BaseRouter& r, IniSectionPtr& s)
  : TcpTunServerBase(r,s)
{
  t->setAuxName("tcptunsrv");
}

bool
TcpTunServer::setup()
{
  if (!Server::setup())
    return false;
  port = cfg->value("port", 3671);
  keepalive = cfg->value("heartbeat-timeout", CONNECTION_ALIVE_TIME);
  ignore_when_systemd = cfg->value("systemd-ignore", port == 3671);

  /* Check that we have client addresses. */
  if (!static_cast<Router&>(router).hasClientAddrs())
    return false;
  /* set up a temporary fake tunnel stack to test the arguments early. */
  if (!static_cast<Router &>(router).checkStack(tunnel_cfg))
    return false;

  return true;
}

void
TcpTunServer::start()
{
  int reuse = port != 0;

  if (ignore_when_systemd && static_cast<Router &>(router).using_systemd)
    {
      ignore = true;
      stopped(true);
      return;
    }

  struct sockaddr_in addr;
  socklen_t len = sizeof (addr);

  TRACEPRINTF (t, 8, "OpenInetSocket %d", port);
  memset(&addr, 0, len);
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == -1)
    {
      ERRORPRINTF (t, E_ERROR | 149, "OpenInetSocket %d: socket: %s", port, strerror(errno));
      goto ex1;
    }

  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof (reuse));

  if (bind(fd, (struct sockaddr *) &addr, len) == -1)
    {
      ERRORPRINTF (t, E_ERROR | 150, "OpenInetSocket %d: bind: %s", port, strerror(errno));
      goto ex2;
    }

  if (listen(fd, 10) == -1)
    {
      ERRORPRINTF (t, E_ERROR | 154, "OpenSocket: listen: %s", strerror(errno));
      goto ex2;
    }

  if (getsockname (fd, (struct sockaddr *) &addr, &len) == -1)
    {
      ERRORPRINTF (t, E_ERROR | 157, "OpenInetSocket %d: getsockname: %s", port, strerror(errno));
      goto ex2;
    }
  ERRORPRINTF (t, E_INFO | 158, "Server '%s' is listening for KNXnet/IP on TCP port %d", cfg->name, ntohs (addr.sin_port));

  TRACEPRINTF (t, 8, "Socket opened");
  NetServerBase::start();
  return;

ex2:
  close(fd);
  fd = -1;
ex1:
  stop(true);
  return;
}

UnixTunServer::UnixTunServer(BaseRouter& r, IniSectionPtr& s)
  : TcpTunServerBase(r,s)
{
  t->setAuxName("unixtunsrv");
}

bool
UnixTunServer::setup()
{
  if (!Server::setup())
    return false;
  path = cfg->value("path", "");
  keepalive = cfg->value("heartbeat-timeout", CONNECTION_ALIVE_TIME);
  ignore_when_systemd = cfg->value("systemd-ignore", false);

  /* Check that we have client addresses. */
  if (!static_cast<Router&>(router).hasClientAddrs())
    return false;
  /* set up a temporary fake tunnel stack to test the arguments early. */
  if (!static_cast<Router &>(router).checkStack(tunnel_cfg))
    return false;

  return true;
}

void
UnixTunServer::start()
{
  int reuse = 1;

  if (ignore_when_systemd && static_cast<Router &>(router).using_systemd)
    {
      ignore = true;
      stopped(true);
      return;
    }

  struct sockaddr_un addr;

  TRACEPRINTF (t, 8, "OpenUnixSocket '%s'", path);
  memset(&addr, 0, sizeof (addr));
  addr.sun_family = AF_LOCAL;
  strncpy(addr.sun_path, path.c_str(), sizeof (addr.sun_path) - 1);

  fd = socket(AF_LOCAL, SOCK_STREAM, 0);
  if (fd == -1)
    {
      ERRORPRINTF (t, E_ERROR | 151, "OpenUnixSocket %s: socket: %s", path, strerror(errno));
      goto ex1;
    }

  if (bind(fd, (struct sockaddr *) &addr, sizeof (addr)) == -1)
    {
      /*
       * dead file?
       */
      if (errno == EADDRINUSE)
        {
          if (connect(fd, (struct sockaddr *) &addr, sizeof (addr)) == 0)
            {
ex:
              ERRORPRINTF (t, E_ERROR | 152, "OpenLocalSocket %s: bind: %s", path, strerror(errno));
              goto ex2;
            }
          else if (errno == ECONNREFUSED)
            {
              if (::unlink(path.c_str()) == -1 && errno != ENOENT)
                {
                  ERRORPRINTF (t, E_ERROR | 155, "Existing socket %s: unlink: %s", path, strerror(errno));
                  goto ex2;
                }
              if (bind(fd, (struct sockaddr *) &addr, sizeof (addr)) == -1)
                {
                  ERRORPRINTF (t, E_ERROR | 153, "Existing socket %s: bind: %s", path, strerror(errno));
                  goto ex2;
                }
            }
          else
            {
              ERRORPRINTF (t, E_ERROR | 153, "Existing socket %s: bind: %s", path, strerror(errno));
              goto ex2;
            }
        }
    }

  if (listen(fd, 10) == -1)
    {
      ERRORPRINTF (t, E_ERROR | 154, "OpenSocket: listen: %s", strerror(errno));
      goto ex2;
    }

  TRACEPRINTF (t, 8, "Socket opened");
  NetServerBase::start();
  return;

ex2:
  close(fd);
  fd = -1;
ex1:
  stop(true);
  return;
}

TcpTunSystemdServer::TcpTunSystemdServer(BaseRouter& r, IniSectionPtr& s, int systemd_fd)
  : TcpTunServerBase(r,s)
{
  t->setAuxName("systemd_tcptunsrv");
  fd = systemd_fd;
}

void
TcpTunSystemdServer::start()
{
  TRACEPRINTF (t, 8, "OpenSystemdSocket %d", fd);
  if (fd < 0)
    {
      stopped(true);
      return;
    }

  if (listen(fd, 10) == -1)
    {
      ERRORPRINTF (t, E_ERROR | 148, "OpenSystemdSocket: listen: %s", strerror(errno));
      TcpTunServerBase::stop(true);
      return;
    }

  TRACEPRINTF (t, 8, "SystemdSocket %d opened", fd);
  NetServerBase::start();
}

bool
TcpTunSystemdServer::setup()
{
  if (!Server::setup())
    return false;
  keepalive = cfg->value("heartbeat-timeout", CONNECTION_ALIVE_TIME);

  /* Check that we have client addresses. */
  if (!static_cast<Router&>(router).hasClientAddrs())
    return false;
  /* set up a temporary fake tunnel stack to test the arguments early. */
  if (!static_cast<Router &>(router).checkStack(tunnel_cfg))
    return false;

  return true;
}

void
TcpTunSystemdServer::stop(bool err)
{
  TcpTunServerBase::stop(err);
}

TcpTunSystemdServer::~TcpTunSystemdServer()
{
  if (fd >= 0)
    {
      close(fd);
      fd = -1;
    }
}
