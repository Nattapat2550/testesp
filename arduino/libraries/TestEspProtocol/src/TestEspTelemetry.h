#pragma once

#include "TestEspProtocol.h"

namespace testesp {

inline bool telemetryRetryEligible(const Packet& packet) {
  return packet.target && !(packet.flags & (WantFrame | AutoActive));
}

// New samples replace an outstanding one at the normal 200 ms transmit cadence.
// During Auto Pick, fresh state and frame requests get the radio slot.
class TelemetryRetry {
 public:
  static constexpr uint32_t RetryMs = 80;

  void sent(const Packet& packet, uint32_t now) {
    packet_ = packet;
    sentAt_ = now;
    waiting_ = telemetryRetryEligible(packet);
  }

  void acknowledge(const Packet& ack) {
    if (ack.kind == TelemetryAck && ack.boot == packet_.target && ack.target == packet_.boot &&
        ack.seq == packet_.seq) waiting_ = false;
  }

  bool retry(uint32_t now, Packet& packet) {
    const uint32_t age = now - sentAt_;
    if (!waiting_ || age < RetryMs) return false;
    waiting_ = false;
    if (age >= SendPeriodMs) return false;
    packet = packet_;
    return true;
  }

 private:
  Packet packet_;
  uint32_t sentAt_ = 0;
  bool waiting_ = false;
};

class TelemetryReceiver {
 public:
  // Exact duplicates earn another ACK but leave the reading and its freshness unchanged.
  bool receive(const Packet& packet, uint32_t now, Packet& latest, uint32_t& receivedAt) {
    if (packet.boot == latest.boot) {
      if (packet.seq == latest.seq) return fresh(now, receivedAt);
      if (!newer(packet.seq, latest.seq)) return false;
    } else {
      if (packet.boot == previousBoot_ || (latest.boot && fresh(now, receivedAt))) return false;
      previousBoot_ = latest.boot;
    }
    latest = packet;
    receivedAt = now;
    return true;
  }

 private:
  uint32_t previousBoot_ = 0;
};

inline Packet telemetryAck(const Packet& packet, uint32_t gatewayBoot) {
  Packet ack;
  ack.kind = TelemetryAck;
  ack.node = Gateway;
  ack.boot = gatewayBoot;
  ack.target = packet.boot;
  ack.seq = packet.seq;
  return ack;
}

}  // namespace testesp
