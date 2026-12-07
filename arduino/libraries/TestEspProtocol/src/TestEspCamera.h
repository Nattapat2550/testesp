#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace testesp {

#ifndef TESTESP_CAMERA_BAUD
#define TESTESP_CAMERA_BAUD 921600
#endif
constexpr uint32_t CameraBaud = TESTESP_CAMERA_BAUD;
constexpr uint32_t CameraTimeoutMs = 12000;
constexpr size_t MaxJpeg = 48 * 1024;
constexpr size_t MaxBase64 = ((MaxJpeg + 2) / 3) * 4;
constexpr size_t TagSize = 16;

inline void formatTag(uint64_t tag, char (&out)[TagSize + 1]) {
  static const char hex[] = "0123456789ABCDEF";
  for (size_t i = TagSize; i > 0; --i) { out[i - 1] = hex[tag & 15]; tag >>= 4; }
  out[TagSize] = 0;
}

inline bool parseTag(const char* text, uint64_t& result) {
  result = 0;
  for (size_t i = 0; i < TagSize; ++i) {
    const char c = text[i];
    if (c >= '0' && c <= '9') result = (result << 4) | (c - '0');
    else if (c >= 'A' && c <= 'F') result = (result << 4) | (c - 'A' + 10);
    else return false;
  }
  return result != 0;
}

// Validate the JPEG container without allocating a second buffer on the gateway.
class JpegFrame {
 public:
  bool byte(uint8_t value) {
    if (++size_ > MaxJpeg) return false;
    switch (phase_) {
      case Start:
        if (value != 0xff) return false;
        phase_ = StartCode;
        return true;
      case StartCode:
        if (value != 0xd8) return false;
        phase_ = Marker;
        return true;
      case Marker:
        if (value != 0xff) return false;
        phase_ = Code;
        return true;
      case Code:
        return marker(value);
      case LengthHigh:
        remain_ = static_cast<uint16_t>(value) << 8;
        phase_ = LengthLow;
        return true;
      case LengthLow:
        remain_ |= value;
        if (remain_ < 2) return false;
        remain_ -= 2;
        offset_ = 0;
        if ((type_ == 0xc0 || type_ == 0xc2) && remain_ < 9) return false;
        if (type_ == 0xda && (!frame_ || remain_ < 6)) return false;
        phase_ = remain_ ? Segment : Marker;
        return true;
      case Segment:
        if (type_ == 0xc0 || type_ == 0xc2) {
          // Precision, height, and width must match the QVGA capture configuration.
          static const uint8_t expected[] = {8, 0, 240, 1, 64};
          if (offset_ < sizeof(expected) && value != expected[offset_]) return false;
        }
        ++offset_;
        if (--remain_ == 0) {
          if (type_ == 0xc0 || type_ == 0xc2) frame_ = true;
          if (type_ == 0xda) scan_ = true;
          phase_ = type_ == 0xda ? Scan : Marker;
        }
        return true;
      case Scan:
        if (value == 0xff) phase_ = ScanCode;
        return true;
      case ScanCode:
        if (value == 0 || (value >= 0xd0 && value <= 0xd7)) { phase_ = Scan; return true; }
        return marker(value);
      case Done:
        return false;
    }
    return false;
  }
  bool done() const { return phase_ == Done; }

 private:
  bool marker(uint8_t value) {
    if (value == 0xff) return true;  // Fill bytes.
    if (value == 0xd9 && frame_ && scan_) { phase_ = Done; return true; }
    if (value < 0xc0 || (value >= 0xd0 && value <= 0xd9)) return false;
    type_ = value;
    phase_ = LengthHigh;
    return true;
  }
  enum Phase { Start, StartCode, Marker, Code, LengthHigh, LengthLow, Segment, Scan, ScanCode, Done };
  Phase phase_ = Start;
  size_t size_ = 0;
  uint16_t remain_ = 0, offset_ = 0;
  uint8_t type_ = 0;
  bool frame_ = false, scan_ = false;
};

inline bool validJpeg(const uint8_t* data, size_t count) {
  JpegFrame jpeg;
  if (!count || count > MaxJpeg) return false;
  for (size_t i = 0; i < count; ++i) if (!jpeg.byte(data[i])) return false;
  return jpeg.done();
}

class CameraImage {
 public:
  bool character(char c) {
    if (++size_ > MaxBase64 || padded_) return false;
    const int next = sextet(c);
    if (next < 0 && (c != '=' || part_ < 2)) return false;
    group_[part_++] = next < 0 ? 64 : next;
    if (part_ != 4) return true;
    part_ = 0;
    const uint8_t a = group_[0], b = group_[1], x = group_[2], y = group_[3];
    if (!jpeg_.byte((a << 2) | (b >> 4))) return false;
    if (x == 64) {
      padded_ = true;
      return y == 64 && !(b & 15);
    }
    if (!jpeg_.byte((b << 4) | (x >> 2))) return false;
    if (y == 64) {
      padded_ = true;
      return !(x & 3);
    }
    return jpeg_.byte((x << 6) | y);
  }
  bool done() const { return part_ == 0 && jpeg_.done(); }

 private:
  static int sextet(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  }
  JpegFrame jpeg_;
  size_t size_ = 0;
  uint8_t group_[4] = {}, part_ = 0;
  bool padded_ = false;
};

enum ReplyStep { Skip, Payload, Complete, InvalidImage };

class CameraReply {
 public:
  explicit CameraReply(uint64_t expected) : expected_(expected) {}

  ReplyStep input(char c) {
    if (c == '\n') {
      if (image_) return jpeg_.done() ? Complete : InvalidImage;
      if (error_) return InvalidImage;
      count_ = 0;
      ignored_ = false;
      return Skip;
    }
    if (image_) return jpeg_.character(c) ? Payload : InvalidImage;
    if (ignored_) return Skip;
    header_[count_++] = c;
    if (count_ == sizeof(header_)) {
      uint64_t id;
      const bool matched = header_[sizeof(header_) - 1] == ':' && parseTag(header_ + 4, id) && id == expected_;
      image_ = matched && std::memcmp(header_, "IMG:", 4) == 0;
      error_ = matched && std::memcmp(header_, "ERR:", 4) == 0;
      ignored_ = !image_;
    }
    return Skip;
  }

 private:
  const uint64_t expected_;
  char header_[4 + TagSize + 1];
  size_t count_ = 0;
  bool image_ = false, error_ = false, ignored_ = false;
  CameraImage jpeg_;
};

template <typename Send>
bool uploadValidatedImage(bool valid, Send send) {
  return valid && (send() || send());
}

}  // namespace testesp
