#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace testesp {

enum Kind : uint8_t { RobotData = 1, Environment = 2, Command = 3, Ack = 4, Target = 5, TelemetryAck = 6 };
enum Node : uint8_t { Robot = 1, Gateway = 2 };
enum Flag : uint8_t { First = 1, Second = 2, Third = 4, Moving = 8, WantFrame = 16, AutoActive = 32 };
enum Result : uint8_t { Executed = 1, Expired = 2, Duplicate = 3, Unavailable = 4 };
enum Action : uint8_t {
  Invalid, Stop, Forward, Backward, SlideLeft, SlideRight, FrontLeft, FrontRight, BackLeft,
  BackRight, SpinLeft, SpinRight, TurnFrontLeft, TurnFrontRight, TurnBackLeft, TurnBackRight,
  BaseLeft, BaseRight, ArmUp, ArmDown, Open, Close, Capture, AutoPick
};

inline const char* actionName(uint8_t action) {
  static const char* const names[] = {
    "", "stop", "forward", "backward", "slide_left", "slide_right", "slide_front_left",
    "slide_front_right", "slide_back_left", "slide_back_right", "spin_left", "spin_right",
    "turn_front_left", "turn_front_right", "turn_back_left", "turn_back_right", "base_left",
    "base_right", "arm_up", "arm_down", "arm_open", "arm_close", "capture", "auto_pick"
  };
  return action <= AutoPick ? names[action] : names[0];
}

inline Action parseAction(const char* name) {
  for (uint8_t action = Stop; action <= AutoPick; ++action) {
    if (std::strcmp(name, actionName(action)) == 0) return static_cast<Action>(action);
  }
  return Invalid;
}

inline char driveKey(uint8_t action) {
  static const char keys[] = "wsadqezcjlrtfg";
  return action >= Forward && action <= TurnBackRight ? keys[action - Forward] : 0;
}

constexpr size_t WireSize = 36;
constexpr uint32_t LinkTimeoutMs = 1500;
constexpr uint32_t PacketWindowMs = 1000;
constexpr uint32_t SendPeriodMs = 200;

struct Packet {
  uint8_t kind = 0, node = 0, flags = 0, code = 0;
  uint32_t boot = 0, target = 0, seq = 0, stamp = 0;
  float a = 0, b = 0, c = 0;
};

inline bool newer(uint32_t seq, uint32_t previous) {
  const uint32_t delta = seq - previous;
  return delta != 0 && delta < 0x80000000u;
}

inline bool deadlineValid(uint32_t now, uint32_t deadline) {
  const uint32_t remaining = deadline - now;
  return remaining != 0 && remaining <= PacketWindowMs;
}

inline bool fresh(uint32_t now, uint32_t received) {
  return now - received < LinkTimeoutMs;
}

inline uint32_t increment(uint32_t& seq) {
  if (++seq == 0) ++seq;
  return seq;
}

inline void write32(uint8_t* bytes, uint32_t number) {
  for (int i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(number >> (8 * i));
}

inline uint32_t read32(const uint8_t* bytes) {
  uint32_t number = 0;
  for (int i = 0; i < 4; ++i) number |= static_cast<uint32_t>(bytes[i]) << (8 * i);
  return number;
}

inline void writeFloat(uint8_t* bytes, float value) {
  static_assert(sizeof(float) == sizeof(uint32_t), "Expected 32-bit float");
  uint32_t raw;
  std::memcpy(&raw, &value, sizeof(raw));
  write32(bytes, raw);
}

inline float readFloat(const uint8_t* bytes) {
  const uint32_t raw = read32(bytes);
  float value;
  std::memcpy(&value, &raw, sizeof(value));
  return value;
}

inline void encode(const Packet& packet, uint8_t (&bytes)[WireSize]) {
  bytes[0] = 'T'; bytes[1] = 'E'; bytes[2] = 1; bytes[3] = packet.kind;
  bytes[4] = packet.node; bytes[5] = packet.flags; bytes[6] = packet.code; bytes[7] = 0;
  write32(bytes + 8, packet.boot);
  write32(bytes + 12, packet.target);
  write32(bytes + 16, packet.seq);
  write32(bytes + 20, packet.stamp);
  writeFloat(bytes + 24, packet.a);
  writeFloat(bytes + 28, packet.b);
  writeFloat(bytes + 32, packet.c);
}

inline bool decode(const uint8_t* bytes, size_t length, Node sender, Packet& packet) {
  if (length != WireSize || bytes[0] != 'T' || bytes[1] != 'E' || bytes[2] != 1 ||
      bytes[4] != sender || bytes[7] != 0) return false;
  Packet value;
  value.kind = bytes[3]; value.node = bytes[4]; value.flags = bytes[5]; value.code = bytes[6];
  value.boot = read32(bytes + 8); value.target = read32(bytes + 12);
  value.seq = read32(bytes + 16); value.stamp = read32(bytes + 20);
  value.a = readFloat(bytes + 24); value.b = readFloat(bytes + 28); value.c = readFloat(bytes + 32);
  if (!value.boot || !value.seq || !std::isfinite(value.a) || !std::isfinite(value.b) || !std::isfinite(value.c)) return false;
  bool valid = false;
  switch (value.kind) {
    case RobotData:
      // code carries the frame request number while WantFrame is set.
      valid = sender == Robot && ((value.flags & WantFrame) ? value.code != 0 : value.code == 0) &&
              !(value.flags & ~(First | Second | Moving | WantFrame | AutoActive)) &&
              ((value.flags & First) ? value.a > 0 && value.a <= 430 : value.a == 0) &&
              ((value.flags & Second) ? std::fabs(value.b) <= 90.1f && std::fabs(value.c) <= 180.1f : value.b == 0 && value.c == 0);
      break;
    case Environment:
      valid = sender == Gateway && value.target && value.code == 0 && !(value.flags & ~(First | Second | Third)) &&
              ((value.flags & First) ? value.a >= -55 && value.a <= 125 : value.a == 0) &&
              ((value.flags & Second) ? value.b >= 0 && value.b <= 4095 && std::floor(value.b) == value.b : value.b == 0) &&
              ((value.flags & Third) ? value.c == 0 || value.c == 1 : value.c == 0);
      break;
    case Target:  // Eraser position for one frame request: seq = request number, a = cx, b = cy.
      valid = sender == Gateway && value.target && value.code == 0 && value.c == 0 && !(value.flags & ~First) &&
              ((value.flags & First) ? std::fabs(value.a) <= 1.001f && std::fabs(value.b) <= 1.001f
                                     : value.a == 0 && value.b == 0);
      break;
    case TelemetryAck:
      valid = sender == Gateway && value.target && value.code == 0 && value.flags == 0 &&
              value.stamp == 0 && value.a == 0 && value.b == 0 && value.c == 0;
      break;
    case Command:
    case Ack:
      valid = value.target && value.flags == 0 && value.a == 0 && value.b == 0 && value.c == 0 &&
              (value.kind == Command ? sender == Gateway && ((value.code >= Stop && value.code < Capture) || value.code == AutoPick) :
                                       sender == Robot && value.code >= Executed && value.code <= Unavailable);
      break;
  }
  if (valid) packet = value;
  return valid;
}

// A single command may be in flight. Keep its result even after the lease lapses.
class CommandWindow {
 public:
  bool heartbeat(const Packet& packet, uint32_t robotBoot, uint32_t now) {
    if (packet.target != robotBoot || !deadlineValid(now, packet.stamp)) return false;
    if (gateway_ != packet.boot) {
      if (online(now)) return false;
      gateway_ = packet.boot;
      envSeq_ = commandSeq_ = 0;
    }
    if (envSeq_ && !newer(packet.seq, envSeq_)) return false;
    envSeq_ = packet.seq;
    seen_ = now;
    return true;
  }

  bool online(uint32_t now) const { return gateway_ && fresh(now, seen_); }
  uint32_t connectedGateway(uint32_t now) const { return online(now) ? gateway_ : 0; }

  Result check(const Packet& packet, uint32_t robotBoot, uint32_t now) const {
    if (!gateway_ || packet.target != robotBoot || packet.boot != gateway_) return Unavailable;
    if (packet.seq == commandSeq_) return result_;
    if (commandSeq_ && !newer(packet.seq, commandSeq_)) return Duplicate;
    if (!deadlineValid(now, packet.stamp)) return Expired;
    if (!online(now) && packet.code != Stop) return Unavailable;
    return static_cast<Result>(0);  // The control loop owns execution.
  }

  void remember(uint32_t seq, Result result) { commandSeq_ = seq; result_ = result; }

 private:
  uint32_t gateway_ = 0, envSeq_ = 0, commandSeq_ = 0, seen_ = 0;
  Result result_ = Unavailable;
};

}  // namespace testesp
