#pragma once

#include <cstdio>
#include <TestEspProtocol.h>

namespace gatewayHistory {

constexpr uint32_t LogMs = 30000;
constexpr uint32_t PublishMs = 8000;
constexpr size_t Capacity = 64;
constexpr int64_t MinUnixMs = 1700000000000LL;
constexpr size_t KeySize = 53;

struct Sample {
  testesp::Packet robot, environment;
  uint64_t capturedMs = 0;
  int64_t unixMs = 0;
  uint32_t sequence = 0;
};

inline Sample capture(const testesp::Packet& robot, uint32_t robotAt,
                      const testesp::Packet& environment, uint32_t environmentAt,
                      uint64_t capturedMs, int64_t unixMs) {
  Sample sample;
  const uint32_t now = static_cast<uint32_t>(capturedMs);
  if (robot.boot && testesp::fresh(now, robotAt)) sample.robot = robot;
  if (environment.boot && environment.seq && testesp::fresh(now, environmentAt)) sample.environment = environment;
  sample.capturedMs = capturedMs;
  sample.unixMs = unixMs >= MinUnixMs ? unixMs : 0;
  return sample;
}

class Clock {
 public:
  void observe(uint64_t capturedMs, int64_t unixMs) {
    if (!offset_ && unixMs >= MinUnixMs) offset_ = unixMs - static_cast<int64_t>(capturedMs);
  }

  int64_t timestamp(const Sample& sample) const {
    if (sample.unixMs) return sample.unixMs;
    if (!offset_) return 0;
    const int64_t resolved = offset_ + static_cast<int64_t>(sample.capturedMs);
    return resolved > 0 ? resolved : 0;
  }

 private:
  int64_t offset_ = 0;
};

class Cadence {
 public:
  bool historyDue(uint64_t now) {
    if (now < nextSample_) return false;
    nextSample_ += ((now - nextSample_) / PublishMs + 1) * PublishMs;
    if (now - lastLog_ < LogMs) return false;
    lastLog_ = now;
    return true;
  }

 private:
  uint64_t nextSample_ = PublishMs / 2, lastLog_ = 0;
};

// Match the timestamp prefix of Firebase push IDs so the existing dashboard's
// orderBy="$key" query can read both old and new history.
inline void keyFor(char (&key)[KeySize], int64_t unixMs, uint64_t chip, uint64_t session, uint64_t capturedMs) {
  static const char alphabet[] = "-0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";
  for (int i = 7; i >= 0; --i) {
    key[i] = alphabet[unixMs & 63];
    unixMs >>= 6;
  }
  std::snprintf(key + 8, sizeof(key) - 8, "%012llx%016llx%016llx",
                static_cast<unsigned long long>(chip & 0xffffffffffffULL),
                static_cast<unsigned long long>(session), static_cast<unsigned long long>(capturedMs));
}

class History {
 public:
  struct Counts { size_t buffered; uint32_t replayed, dropped; };

  bool push(const Sample& sample, bool offline) {
    if (count_ == Capacity) {
      ++dropped_;
      return false;
    }
    entries_[(head_ + count_) % Capacity] = {sample, offline || count_ != 0};
    ++count_;
    return true;
  }

  bool peek(Sample& sample) const {
    if (!count_) return false;
    sample = entries_[head_].sample;
    return true;
  }

  // A single cloud worker holds the head until a write is confirmed.
  bool finish(bool uploaded) {
    if (!count_) return false;
    auto& entry = entries_[head_];
    if (!uploaded) {
      entry.deferred = true;
      return false;
    }
    const bool replayed = entry.deferred;
    if (replayed) ++replayed_;
    head_ = (head_ + 1) % Capacity;
    --count_;
    return replayed;
  }

  Counts counts() const { return {count_, replayed_, dropped_}; }

 private:
  struct Entry { Sample sample; bool deferred; };
  Entry entries_[Capacity]{};
  size_t head_ = 0, count_ = 0;
  uint32_t replayed_ = 0, dropped_ = 0;
};

}  // namespace gatewayHistory
