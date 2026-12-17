// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef SERVICES_NETWORK_P2P_ALLOY_UDP_POLICY_H_
#define SERVICES_NETWORK_P2P_ALLOY_UDP_POLICY_H_

#include "base/containers/span.h"
#include "net/base/ip_endpoint.h"
#include "services/network/alloy_capability.h"
#include "services/network/public/mojom/p2p.mojom.h"

namespace network {

inline bool AlloyAllowsP2PUdpSend(const AlloyCapability& capability,
                                 const net::IPEndPoint& destination) {
  return capability.Check(destination.ToString(), "P2PSocketUdp.Send");
}

inline bool AlloyAllowsP2PUdpSendBatch(
    const AlloyCapability& capability,
    base::span<const mojom::P2PSendPacketPtr> packets) {
  for (const auto& packet : packets) {
    if (!capability.Check(packet->packet_info.destination.ToString(),
                          "P2PSocketUdp.SendBatch")) {
      return false;
    }
  }
  return true;
}

}  // namespace network

#endif  // SERVICES_NETWORK_P2P_ALLOY_UDP_POLICY_H_
