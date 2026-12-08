#include <cassert>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>
#include <TestEspCamera.h>
#include <TestEspProtocol.h>

using namespace testesp;

static Packet transfer(const Packet& payload, Node sender) {
  uint8_t wire[WireSize];
  encode(payload, wire);
  Packet received;
  assert(decode(wire, WireSize, sender, received));
  assert(!decode(wire, WireSize - 1, sender, received));
  assert(!decode(wire, WireSize, sender == Gateway ? Robot : Gateway, received));
  wire[2]++;
  assert(!decode(wire, WireSize, sender, received));
  return received;
}

static Packet robotTelemetry() {
  Packet robot;
  robot.kind = RobotData;
  robot.node = Robot;
  robot.boot = 17;
  robot.seq = 723;
  robot.stamp = 3000;
  robot.a = 18.4f;
  robot.flags = First | Moving;  // The MPU readings are currently unavailable.
  return robot;
}

static Packet environment(const Packet& robot) {
  Packet env;
  env.kind = Environment;
  env.node = Gateway;
  env.boot = 82;
  env.target = robot.boot;
  env.seq = 10;
  env.stamp = robot.stamp + PacketWindowMs;
  env.flags = First | Second | Third;
  env.a = 23.75f;
  env.b = 2876;
  env.c = 0;  // A valid low output is distinct from missing D0.
  return env;
}

static void autoPickPackets() {
  assert(parseAction("auto_pick") == AutoPick && parseAction("capture") == Capture && AutoPick > Capture);
  const Packet robot = robotTelemetry();
  Packet command = environment(robot), unused;
  command.kind = Command;
  command.flags = 0;
  command.a = command.b = 0;
  command.code = AutoPick;
  assert(transfer(command, Gateway).code == AutoPick);
  uint8_t bytes[WireSize];
  command.code = Capture;  // Capture stays on the gateway.
  encode(command, bytes);
  assert(!decode(bytes, sizeof(bytes), Gateway, unused));

  Packet asking = robot;
  asking.flags |= WantFrame | AutoActive;
  asking.code = 9;
  assert(transfer(asking, Robot).code == 9);
  asking.code = 0;
  encode(asking, bytes);
  assert(!decode(bytes, sizeof(bytes), Robot, unused));

  Packet target = environment(robot);
  target.kind = Target;
  target.flags = First;
  target.seq = 9;
  target.a = -0.5f;
  target.b = 0.25f;
  target.c = 0;
  assert(transfer(target, Gateway).a == -0.5f);
  target.a = 1.5f;
  encode(target, bytes);
  assert(!decode(bytes, sizeof(bytes), Gateway, unused));
}

static void packetsAndReplay() {
  const Packet sent = robotTelemetry();
  const Packet robot = transfer(sent, Robot);
  assert(robot.boot == 17 && robot.seq == 723 && robot.a == sent.a);
  assert(!(robot.flags & Second) && robot.b == 0 && robot.c == 0 && (robot.flags & Moving));
  Packet env = transfer(environment(robot), Gateway);
  assert(env.a == 23.75f && env.b == 2876 && env.c == 0 && (env.flags & Third));
  uint8_t bytes[WireSize];
  Packet invalid = env, unused;
  invalid.b = 4096;
  encode(invalid, bytes);
  assert(!decode(bytes, sizeof(bytes), Gateway, unused));
  invalid = robot;
  invalid.a = std::numeric_limits<float>::quiet_NaN();
  encode(invalid, bytes);
  assert(!decode(bytes, sizeof(bytes), Robot, unused));

  CommandWindow window;
  assert(window.heartbeat(env, robot.boot, 3100));
  assert(!window.heartbeat(env, robot.boot, 3300)); // Repeated packets cannot extend the lease.
  assert(window.online(4599) && !window.online(4600));
  assert(fresh(4000, 3000) && !fresh(4500, 3000));

  Packet command;
  command.kind = Command;
  command.node = Gateway;
  command.code = BaseLeft;
  command.boot = env.boot;
  command.target = env.target;
  command.seq = 4;
  command.stamp = env.stamp;
  command = transfer(command, Gateway);
  assert(window.check(command, robot.boot, 3200) == 0);
  window.remember(command.seq, Executed);
  // An ACK lost on the air must not execute another relative servo step.
  assert(window.check(command, robot.boot, 3900) == Executed);
  Packet ack;
  ack.kind = Ack;
  ack.node = Robot;
  ack.code = Executed;
  ack.boot = robot.boot;
  ack.target = command.boot;
  ack.seq = command.seq;
  const Packet returned = transfer(ack, Robot);
  assert(returned.seq == command.seq && returned.target == env.boot && returned.code == Executed);
  --command.seq;
  assert(window.check(command, robot.boot, 3500) == Duplicate);
  command.seq = 5;
  assert(window.check(command, robot.boot, 4000) == Expired);

  Packet newGateway = env;
  ++newGateway.boot;
  ++newGateway.seq;
  newGateway.stamp = 5100;
  assert(!window.heartbeat(newGateway, robot.boot, 4200));
  assert(window.heartbeat(newGateway, robot.boot, 4700));
  assert(!window.heartbeat(env, robot.boot, 4700));
  assert(window.check(command, robot.boot, 4700) == Unavailable);
  command.boot = newGateway.boot;
  command.seq = 1;
  command.stamp = 5100;
  assert(window.check(command, robot.boot, 4700) == 0);
  assert(window.check(command, robot.boot + 1, 4700) == Unavailable);
  assert(deadlineValid(UINT32_MAX - 20, 40) && !deadlineValid(40, 40));
  assert(newer(1, UINT32_MAX) && !newer(UINT32_MAX, 1));
  assert(driveKey(parseAction("turn_back_right")) == 'g' && parseAction("capture") == Capture);
  for (uint8_t action = Stop; action <= Capture; ++action) assert(parseAction(actionName(action)) == action);
}

static std::string base64(const std::vector<uint8_t>& bytes) {
  static const char chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const unsigned a = bytes[i];
    const unsigned b = i + 1 < bytes.size() ? bytes[i + 1] : 0;
    const unsigned c = i + 2 < bytes.size() ? bytes[i + 2] : 0;
    out += chars[a >> 2];
    out += chars[((a & 3) << 4) | (b >> 4)];
    out += i + 1 < bytes.size() ? chars[((b & 15) << 2) | (c >> 6)] : '=';
    out += i + 2 < bytes.size() ? chars[c & 63] : '=';
  }
  return out;
}

static ReplyStep consume(CameraReply& parser, const std::string& line) {
  ReplyStep result = Skip;
  for (char c : line) {
    result = parser.input(c);
    if (result == Complete || result == InvalidImage) return result;
  }
  return result;
}

static void cameraAndUpload() {
  const std::vector<uint8_t> jpeg = {
    0xff,0xd8, 0xff,0xc0,0,11,8,0,240,1,64,1,1,0x11,0,
    0xff,0xda,0,8,1,1,0,0,63,0, 0xf2,0xff,0, 0xff,0xd9
  };
  assert(validJpeg(jpeg.data(), jpeg.size()));
  assert(!validJpeg(jpeg.data(), jpeg.size() - 2));
  char tag[TagSize + 1];
  formatTag(0x09abcdeff1234567ULL, tag);
  uint64_t capture = 0;
  assert(parseTag(tag, capture) && capture == 0x09abcdeff1234567ULL);
  const std::string frame = std::string("IMG:") + tag + ":" + base64(jpeg) + "\n";
  CameraReply valid(capture);
  assert(consume(valid, "boot output\nIMG:0000000000000001:" + base64(jpeg) + "\n") == Skip);
  assert(consume(valid, frame) == Complete);
  CameraReply failure(capture);
  assert(consume(failure, std::string("ERR:") + tag + ":CAPTURE\n") == InvalidImage);
  CameraReply malformed(capture);
  assert(consume(malformed, std::string("IMG:") + tag + ":%%%%\n") == InvalidImage);
  CameraReply oversized(capture);
  auto huge = jpeg;
  huge.insert(huge.end() - 2, MaxJpeg, 37);
  assert(consume(oversized, std::string("IMG:") + tag + ":" + base64(huge) + "\n") == InvalidImage);

  int writes = 0;
  assert(!uploadValidatedImage(false, [&]() { ++writes; return true; }) && writes == 0);
  assert(!uploadValidatedImage(true, [&]() { ++writes; return false; }) && writes == 2);
  writes = 0;
  assert(uploadValidatedImage(true, [&]() { return ++writes == 2; }) && writes == 2);
}

int main() {
  autoPickPackets();
  packetsAndReplay();
  cameraAndUpload();
  std::puts("Passed three-board protocol, lease, command ACK, UART framing, and upload failure tests.");
}
