#include <cassert>
#include <cstdio>
#include <limits>
#include <map>
#include <string>

#include <TestEspTelemetry.h>
#include "gateway_history.h"

using namespace testesp;
using namespace gatewayHistory;

static Packet robotSample(uint32_t sequence, uint32_t boot = 7) {
  Packet packet;
  packet.kind = RobotData;
  packet.node = Robot;
  packet.boot = boot;
  packet.target = 9;
  packet.seq = sequence;
  packet.stamp = 100;
  packet.flags = First;
  packet.a = 42;
  return packet;
}

static void acknowledgementAndRetry() {
  TelemetryRetry sender;
  TelemetryReceiver receiver;
  Packet latest, retransmitted;
  uint32_t receivedAt = 0;
  const auto first = robotSample(1);
  sender.sent(first, 100);
  // Lose the first transmission, then lose the ACK for the retransmission.
  assert(!sender.retry(179, retransmitted));
  assert(sender.retry(180, retransmitted));
  assert(retransmitted.seq == first.seq && retransmitted.stamp == first.stamp);
  assert(receiver.receive(retransmitted, 182, latest, receivedAt));
  assert(!sender.retry(260, retransmitted));

  const auto second = robotSample(2);
  sender.sent(second, 300);
  assert(receiver.receive(second, 302, latest, receivedAt));
  sender.acknowledge(telemetryAck(first, 9));  // Delayed ACK for the previous sample.
  sender.acknowledge(telemetryAck(second, 10));  // Gateway session mismatch.
  sender.acknowledge(telemetryAck(robotSample(second.seq, 8), 9));  // Robot session mismatch.
  assert(sender.retry(380, retransmitted));
  assert(receiver.receive(retransmitted, 382, latest, receivedAt));
  assert(receivedAt == 302);  // A dropped ACK cannot make a duplicate fresh.
  assert(!receiver.receive(first, 385, latest, receivedAt));
  assert(!receiver.receive(second, 1802, latest, receivedAt));
  assert(latest.seq == second.seq);

  auto third = robotSample(3);
  sender.sent(third, 400);
  uint8_t wire[WireSize];
  encode(telemetryAck(third, 9), wire);
  Packet ack;
  assert(decode(wire, sizeof(wire), Gateway, ack));
  assert(!decode(wire, sizeof(wire), Robot, ack));
  sender.acknowledge(ack);
  assert(!sender.retry(480, retransmitted));

  third.flags |= AutoActive | WantFrame;
  third.code = 4;
  sender.sent(third, 500);
  assert(!sender.retry(580, retransmitted));  // No replay of transient frame requests.
  auto unpaired = robotSample(4);
  unpaired.target = 0;
  sender.sent(unpaired, 700);
  assert(!sender.retry(780, retransmitted));
  sender.sent(robotSample(5), 900);
  assert(!sender.retry(1100, retransmitted));  // A late radio task must let the next sample win.
}

static void freshnessAndRollover() {
  TelemetryReceiver receiver;
  Packet latest;
  uint32_t receivedAt = 0;
  constexpr uint32_t end = std::numeric_limits<uint32_t>::max();
  assert(receiver.receive(robotSample(end), end - 40, latest, receivedAt));
  assert(receiver.receive(robotSample(1), 20, latest, receivedAt));
  assert(!receiver.receive(robotSample(end), 80, latest, receivedAt));
  assert(!receiver.receive(robotSample(1, 8), 100, latest, receivedAt));
  assert(receiver.receive(robotSample(1, 8), 1520, latest, receivedAt));
  assert(!receiver.receive(robotSample(1), 3020, latest, receivedAt));

  TelemetryRetry sender;
  Packet retry;
  sender.sent(robotSample(1), end - 40);
  assert(sender.retry(40, retry));

  auto valid = robotSample(3);
  Packet env;
  env.boot = 9;
  env.seq = 15;
  env.flags = Second | Third;  // Temperature unavailable.
  const auto sample = capture(valid, end - 20, env, 10, uint64_t(end) + 21, MinUnixMs);
  assert(sample.robot.seq == valid.seq && sample.environment.seq == env.seq);
  assert(!(sample.environment.flags & First));
  const auto stale = capture(valid, 100, env, 130, 1650, MinUnixMs);
  assert(!stale.robot.boot && !stale.environment.boot);
  env.seq = 0;
  assert(!capture(valid, 100, env, 100, 100, MinUnixMs).environment.boot);
  valid.a = std::numeric_limits<float>::quiet_NaN();
  uint8_t wire[WireSize];
  encode(valid, wire);
  assert(!decode(wire, sizeof(wire), Robot, latest));
}

static void captureAndReplay() {
  History history;
  Cadence cadence;
  Clock clock;
  constexpr int64_t epoch = MinUnixMs + 1000000;
  for (uint64_t now = 0; now <= 100000; now += 100) {
    if (!cadence.historyDue(now)) continue;
    const auto robot = robotSample(static_cast<uint32_t>(now));
    const auto sample = capture(robot, static_cast<uint32_t>(now), {}, 0, now, 0);
    assert(history.push(sample, true));
  }
  assert(history.counts().buffered == 3);  // The WAN can be down for every sampling tick.
  Sample front;
  assert(history.peek(front) && front.capturedMs == 36000 && !clock.timestamp(front));
  clock.observe(110000, epoch + 110000);
  clock.observe(120000, epoch + 300000);  // Later clock corrections cannot rename an old sample.
  assert(clock.timestamp(front) == epoch + 36000);

  std::map<std::string, Sample> remote;
  char previous[KeySize] = {};
  for (uint64_t expected : {36000, 68000, 100000}) {
    assert(history.peek(front) && front.robot.seq == expected && front.capturedMs == expected);
    char key[KeySize], identical[KeySize], rebooted[KeySize];
    keyFor(key, clock.timestamp(front), 1, 2, front.capturedMs);
    assert(std::string(previous) < key);
    std::strcpy(previous, key);
    remote[key] = front;
    assert(!history.finish(false));  // Write lands, but the response is lost.
    assert(history.peek(front) && front.capturedMs == expected);
    keyFor(identical, clock.timestamp(front), 1, 2, front.capturedMs);
    assert(std::string(key) == identical);
    keyFor(rebooted, clock.timestamp(front), 1, 3, front.capturedMs);
    assert(std::string(key) != rebooted);
    remote[identical] = front;
    assert(history.finish(true));
  }
  assert(remote.size() == 3);
  assert(history.counts().replayed == 3 && history.counts().buffered == 0);

  const auto synced = capture(robotSample(4), 400, {}, 0, 400, epoch);
  assert(clock.timestamp(synced) == epoch);
  assert(history.push(synced, false));
  assert(!history.finish(false));  // Firebase failed while Wi-Fi and clock were good.
  assert(history.counts().buffered == 1);
  assert(history.finish(true));
  assert(history.counts().replayed == 4);
  assert(history.push(synced, false));
  assert(!history.finish(true));  // Ordinary first-attempt delivery is not counted as replay.

  for (size_t i = 0; i <= Capacity; ++i) {
    const auto sample = capture(robotSample(i + 1), i, {}, 0, i, epoch + i);
    assert(history.push(sample, true) == (i < Capacity));
  }
  assert(history.counts().dropped == 1 && history.counts().buffered == Capacity);
  assert(history.peek(front) && front.capturedMs == 0);
  assert(history.finish(true));
  assert(history.push(synced, true));  // Ring wraps without disturbing the existing head.
  assert(history.peek(front) && front.capturedMs == 1);
  History restarted;
  Clock restartedClock;
  assert(!restarted.peek(front) && !restartedClock.timestamp(Sample{}));
  assert(restarted.counts().buffered == 0 && restarted.counts().dropped == 0);
}

int main() {
  acknowledgementAndRetry();
  freshnessAndRollover();
  captureAndReplay();
  std::puts("Passed telemetry ACK/retry, freshness, cadence, outage replay, overflow, and restart tests.");
}
