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

#include "tunchannel.h"

TunChannel::TunChannel(const TracePtr& parent, uint8_t channelID)
  : t(TracePtr(new Trace(*parent)))
  , channelID(channelID)
{
  char buf[10];
  snprintf(buf, sizeof(buf), "-%02x", channelID);
  t->setAuxName(parent->auxname + buf);
}

TunChannel::~TunChannel()
{
  TRACEPRINTF (t, 8, "Close TunChannel");
}

void TunChannel::setService(const TunServicePtr& service)
{
  if (this->service)
    {
      TRACEPRINTF (t, 8, "Service is already set");
      return;
    }

  TRACEPRINTF (t, 8, "Setting service");

  this->service = service;
}

bool TunChannel::setupChannel()
{
  if (!this->service)
    {
      TRACEPRINTF (t, 8, "Service not set");
      return false;
    }

  return service->setupService();
}

void TunChannel::start()
{
  service->start();
}

void TunChannel::stop(bool err)
{
  closing = true;
  service->stop(err);
}

TunService::TunService(const TunChannelPtr& channel, ConnType type)
  : t(channel->t)
  , channel(channel)
  , type(type)
{
}

TunService::~TunService()
{
}

// This method is overwritten on channel classes which expect to receive
// TUNNELLING_REQUEST packets
ErrorCode TunService::handleTunnelRequest(EIBnet_TunnelRequest &r1)
{
  TRACEPRINTF (t, 8, "Got unexpected TUNNELLING_REQUEST");
  return E_DATA_CONNECTION;
}

// This method is overwritten on channel classes which expect to receive
// DEVICE_CONFIGURATION_REQUEST packets
ErrorCode TunService::handleConfigRequest(EIBnet_ConfigRequest &r1)
{
  TRACEPRINTF (t, 8, "Got unexpected DEVICE_CONFIGURATION_REQUEST");
  return E_DATA_CONNECTION;
}

TunServiceLinkLayer::TunServiceLinkLayer(const TunChannelPtr& channel, Router& router, LinkConnectClientPtr c)
  : SubDriver(c)
  , TunService(channel, CT_STANDARD)
  , router(router)
{
  SubDriver::t->setAuxName(channel->t->auxname);
}

TunServiceLinkLayer::~TunServiceLinkLayer()
{
}

bool TunServiceLinkLayer::setupService()
{
  addAddress(knxaddr);

  return true;
}

bool TunServiceLinkLayer::setup()
{
  // Force queuing so that a bad or unreachable client can't disable the whole system
  auto channel_ptr = this->channel.lock();
  if (channel_ptr && channel_ptr->confirmsLate() && !assureFilter("queue", true))
    return false;
  if (!SubDriver::setup())
    return false;

  return true;
}

void TunServiceLinkLayer::start()
{
  SubDriver::start();
}

void TunServiceLinkLayer::stop(bool err)
{
  if (is_stopped)
    return;
  is_stopped = true;

  freeAddress();

  auto channel_ptr = this->channel.lock();
  auto c = std::dynamic_pointer_cast<LinkConnect>(conn.lock());
  if (c != nullptr && !(channel_ptr && channel_ptr->unregistersLinkLater()))
    router.unregisterLink(c);

  SubDriver::stop(err);

  // The router stopped the link: the channel is useless now.
  if (channel_ptr && !channel_ptr->closing)
    channel_ptr->linkStopped(err);
}

void TunServiceLinkLayer::send_L_Data (LDataPtr l)
{
  auto channel_ptr = this->channel.lock();
  if (channel_ptr)
    channel_ptr->sendTunnelRequest(L_Data_ToCEMI(0x29, l), true);
  else
    send_Next();
}

void TunServiceLinkLayer::sent()
{
  send_Next();
}

ErrorCode TunServiceLinkLayer::handleTunnelRequest(EIBnet_TunnelRequest &r1)
{
  TRACEPRINTF (t, 8, "TUNNEL_REQ");

  LDataPtr c = CEMI_to_L_Data(r1.CEMI, t);
  if (!c)
    {
      TRACEPRINTF (t, 8, "Unparseable cEMI");
      return E_NO_ERROR; // ACKed but dropped: an error ACK would make the client repeat and disconnect
    }

  if (c->source_address == 0)
    c->source_address = knxaddr;

  if (r1.CEMI[0] == 0x11)
    {
      // Send L_Data.con message
      auto channel_ptr = this->channel.lock();
      if (channel_ptr)
        channel_ptr->sendTunnelRequest(L_Data_ToCEMI(0x2E, c));
    }

  if (r1.CEMI[0] == 0x11 || r1.CEMI[0] == 0x29)
    {
      recv_L_Data(std::move(c));
      return E_NO_ERROR;
    }
  else
    {
      TRACEPRINTF (t, 8, "Wrong leader x%02x", r1.CEMI[0]);
      return E_NO_ERROR; // ACKed but dropped: an error ACK would make the client repeat and disconnect
    }
}

bool TunServiceLinkLayer::allocAddress()
{
  // Channel can have only one address
  if (knxaddr)
    return false;

  knxaddr = router.get_client_addr(t);
  if (!knxaddr)
    // Out of addresses
    return false;

  t->setAuxName(FormatEIBAddr(knxaddr));

  return true;
}

void TunServiceLinkLayer::freeAddress()
{
  if (!knxaddr)
    return;

  router.release_client_addr(knxaddr);
  knxaddr = 0;
  t->setAuxName("no-addr");
}

TunServiceBusMonitor::TunServiceBusMonitor(const TunChannelPtr& channel, Router& router)
  : TunService(channel, CT_BUSMONITOR)
  , L_Busmonitor_CallBack(channel->t->name)
  , router(router)
{
}

TunServiceBusMonitor::~TunServiceBusMonitor()
{
}

bool TunServiceBusMonitor::setupService()
{
  if (!router.registerVBusmonitor(this))
    return false;

  return true;
}

void TunServiceBusMonitor::start()
{
}

void TunServiceBusMonitor::stop(bool err)
{
  router.deregisterVBusmonitor(this);
}

void TunServiceBusMonitor::send_L_Busmonitor(LBusmonPtr l)
{
  auto channel_ptr = this->channel.lock();
  if (channel_ptr)
    channel_ptr->sendTunnelRequest(Busmonitor_to_CEMI(0x2B, l, no));

  no++;
}

TunServiceConfig::TunServiceConfig(const TunChannelPtr& channel)
  : TunService(channel, CT_CONFIG)
{
}

TunServiceConfig::~TunServiceConfig()
{
}

bool TunServiceConfig::setupService()
{
  return true;
}

void TunServiceConfig::start()
{
}

void TunServiceConfig::stop(bool err)
{
}

ErrorCode TunServiceConfig::handleConfigRequest(EIBnet_ConfigRequest &r1)
{
  if (r1.CEMI.size() <= 1)
    {
      TRACEPRINTF (t, 8, "Unparseable cEMI");
      return E_NO_ERROR; // ACKed but dropped, as for tunnel requests
    }

  if (r1.CEMI[0] == 0xFC) // M_PropRead.req
    {
      if (r1.CEMI.size() == 7)
        {
          CArray res, CEMI;
          int obj = (r1.CEMI[1] << 8) | r1.CEMI[2];
          int objno = r1.CEMI[3];
          int prop = r1.CEMI[4];
          int count = (r1.CEMI[5] >> 4) & 0x0f;
          int start = ((r1.CEMI[5] & 0x0f) << 8) | r1.CEMI[6];
          res.resize(1);
          res[0] = 0;
          if (obj == 0 && objno == 0)
            {
              if (prop == 0)
                {
                  res.resize(2);
                  res[0] = 0;
                  res[1] = 0;
                  start = 0;
                }
              else
                count = 0;
            }
          else
            count = 0;
          CEMI.resize(6 + res.size());
          CEMI[0] = 0xFB;
          CEMI[1] = (obj >> 8) & 0xff;
          CEMI[2] = obj & 0xff;
          CEMI[3] = objno;
          CEMI[4] = prop;
          CEMI[5] = ((count & 0x0f) << 4) | (start >> 8);
          CEMI[6] = start & 0xff;
          CEMI.setpart(res, 7);

          auto channel_ptr = this->channel.lock();
          if (channel_ptr)
            channel_ptr->sendConfigRequest(CEMI);

          return E_NO_ERROR;
        }
      else
        {
          TRACEPRINTF (t, 8, "Unparseable M_PropRead.req");
          return E_NO_ERROR; // ACKed but dropped, as for tunnel requests
        }
    }
  else
    {
      TRACEPRINTF (t, 8, "Unsupported message code x%02x", r1.CEMI[0]);
      return E_NO_ERROR; // ACKed but dropped, as for tunnel requests
    }
}

void handleConnectRequest(const EIBnet_ConnectRequest& r1, EIBnet_ConnectResponse& r2,
                          const std::function<TunChannelPtr()>& newChannel,
                          const std::function<void(const TunChannelPtr&)>& addChannel,
                          const ServerPtr& server, IniSectionPtr& cfg, const TracePtr& t)
{
  Router& router = static_cast<Router &>(server->router);
  TunChannelPtr chan;
  LinkConnectClientPtr link;
  std::shared_ptr<TunServiceLinkLayer> linklayer;

  r2.status = E_CONNECTION_TYPE;
  if (r1.CRI.size() == 3 && r1.CRI[0] == TUNNEL_CONNECTION)
    {
      r2.CRD.resize(3);
      r2.CRD[0] = TUNNEL_CONNECTION;
      r2.CRD[1] = 0;
      r2.CRD[2] = 0;
      if (r1.CRI[1] != TUNNEL_LINKLAYER && r1.CRI[1] != TUNNEL_BUSMONITOR)
        {
          TRACEPRINTF (t, 8, "bad CONNECTION_REQ: [1] x%02x", r1.CRI[1]);
          r2.status = E_TUNNELING_LAYER;
          return;
        }
      chan = newChannel();
      if (!chan)
        {
          TRACEPRINTF (t, 8, "Out of channel IDs");
          r2.status = E_NO_MORE_CONNECTIONS;
          return;
        }
      if (r1.CRI[1] == TUNNEL_LINKLAYER)
        {
          link = LinkConnectClientPtr(new LinkConnectClient(server, cfg, t));
          linklayer = std::make_shared<TunServiceLinkLayer>(chan, router, link);
          chan->setService(linklayer);
          link->set_driver(linklayer);

          if (!linklayer->allocAddress())
            {
              TRACEPRINTF (t, 8, "Tunnel CONNECTION_REQ no free addresses");
              r2.status = E_NO_MORE_CONNECTIONS;
              return;
            }
          TRACEPRINTF (t, 8, "Tunnel CONNECTION_REQ with %s", FormatEIBAddr(linklayer->knxaddr));
          r2.CRD[1] = (linklayer->knxaddr >> 8) & 0xFF;
          r2.CRD[2] = (linklayer->knxaddr >> 0) & 0xFF;
        }
      else
        chan->setService(std::make_shared<TunServiceBusMonitor>(chan, router));
    }
  else if (r1.CRI.size() == 1 && r1.CRI[0] == DEVICE_MGMT_CONNECTION)
    {
      r2.CRD.resize(1);
      r2.CRD[0] = DEVICE_MGMT_CONNECTION;
      TRACEPRINTF (t, 8, "Tunnel CONNECTION_REQ, no addr (mgmt)");
      chan = newChannel();
      if (!chan)
        {
          TRACEPRINTF (t, 8, "Out of channel IDs");
          r2.status = E_NO_MORE_CONNECTIONS;
          return;
        }
      chan->setService(std::make_shared<TunServiceConfig>(chan));
    }
  else
    {
      TRACEPRINTF (t, 8, "bad CONNECTION_REQ: size %d, [0] x%02x", r1.CRI.size(), r1.CRI[0]);
      return;
    }

  if (!chan->setupChannel())
    {
      TRACEPRINTF (t, 8, "Channel setup failed");
      chan->closing = true;
      // The link is not registered yet, so only the address needs undoing.
      if (linklayer)
        linklayer->freeAddress();
      else
        chan->service->stop(true);
      r2.status = E_NO_MORE_CONNECTIONS;
      return;
    }
  if (link && (!link->setup() || !router.registerLink(link, true)))
    {
      TRACEPRINTF (t, 8, "Tunnel CONNECTION_REQ link setup failed");
      chan->closing = true;
      linklayer->freeAddress();
      r2.status = E_NO_MORE_CONNECTIONS;
      return;
    }
  addChannel(chan);
  r2.channel = chan->channelID;
  r2.status = E_NO_ERROR;
}
