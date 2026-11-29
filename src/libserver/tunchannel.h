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

#ifndef TUNCHANNEL_H
#define TUNCHANNEL_H

#include <functional>

#include "eibnetip.h"
#include "link.h"
#include "router.h"

enum ConnType
{
  CT_NONE = 0,
  CT_STANDARD,
  CT_BUSMONITOR,
  CT_CONFIG,
};

/* add formatter for fmt >= 10.0.0 */
inline int format_as(ConnType t) { return t; }

class TunChannel;
using TunChannelPtr = std::shared_ptr<TunChannel>;

class TunService;
using TunServicePtr = std::shared_ptr<TunService>;

/** One tunnelling channel. Subclasses implement the transport (UDP or TCP). */
class TunChannel : public std::enable_shared_from_this<TunChannel>
{
public:
  TunChannel(const TracePtr& parent, uint8_t channelID);
  virtual ~TunChannel();

  void setService(const TunServicePtr& service);

  bool setupChannel();
  void start();
  virtual void stop(bool err);

  /** With notify, call service->sent() once the request is delivered. */
  virtual void sendTunnelRequest(const CArray& cemi, bool notify = false) = 0;
  virtual void sendConfigRequest(const CArray& cemi) = 0;
  /** The router stopped the service's link. */
  virtual void linkStopped(bool err) = 0;
  /** Delivery is only confirmed by the client's ACK, so the link needs a queue. */
  virtual bool confirmsLate() const
  {
    return false;
  }
  /** The owner unregisters the service's link later, not the service itself. */
  virtual bool unregistersLinkLater() const
  {
    return false;
  }

  TracePtr t;
  TunServicePtr service;
  uint8_t channelID;

  // Sending sequence counter
  uint8_t sno = 0;
  // Receiving sequence counter
  uint8_t rno = 0;

  bool closing = false;
};

class TunService
{
public:
  TunService(const std::shared_ptr<TunChannel>& channel, ConnType type);
  virtual ~TunService();

  virtual bool setupService() = 0;
  virtual void start() = 0;
  virtual void stop(bool err) = 0;

  virtual ErrorCode handleTunnelRequest(EIBnet_TunnelRequest& r1);
  virtual ErrorCode handleConfigRequest(EIBnet_ConfigRequest &r1);

  /** A request sent with notify was delivered. */
  virtual void sent() {}

  TracePtr t;
  std::weak_ptr<TunChannel> channel;
  const ConnType type;
};

class TunServiceLinkLayer : public SubDriver, public TunService
{
public:
  using TunService::t;

  TunServiceLinkLayer(const std::shared_ptr<TunChannel>& channel, Router& router, LinkConnectClientPtr c);
  virtual ~TunServiceLinkLayer();

  ErrorCode handleTunnelRequest(EIBnet_TunnelRequest& r1) override;

  bool setupService() override;
  void start() override;
  void stop(bool err) override;

  bool setup() override;

  void send_L_Data(LDataPtr l) override;
  void sent() override;

  bool allocAddress();
  void freeAddress();

  Router& router;
  eibaddr_t knxaddr = 0;
  bool is_stopped = false;
};

class TunServiceBusMonitor : public TunService, public L_Busmonitor_CallBack
{
public:
  TunServiceBusMonitor(const std::shared_ptr<TunChannel>& channel, Router& router);
  virtual ~TunServiceBusMonitor();

  bool setupService() override;
  void start() override;
  void stop(bool err) override;

  void send_L_Busmonitor(LBusmonPtr l) override;

  Router& router;
  int no = 1;
};

class TunServiceConfig : public TunService
{
public:
  TunServiceConfig(const std::shared_ptr<TunChannel>& channel);
  virtual ~TunServiceConfig();

  bool setupService() override;
  void start() override;
  void stop(bool err) override;

  ErrorCode handleConfigRequest(EIBnet_ConfigRequest &r1) override;
};

/**
 * Evaluate the CRI of a CONNECTION_REQUEST and open the channel; fills in
 * status, channel and CRD of r2. newChannel returns nullptr if no ID is free.
 */
void handleConnectRequest(const EIBnet_ConnectRequest& r1, EIBnet_ConnectResponse& r2,
                          const std::function<TunChannelPtr()>& newChannel,
                          const std::function<void(const TunChannelPtr&)>& addChannel,
                          const ServerPtr& server, IniSectionPtr& cfg, const TracePtr& t);

#endif

/** @} */
