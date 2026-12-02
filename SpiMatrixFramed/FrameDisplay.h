#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Font8x8.h"

constexpr size_t kMaxPayload = 6;
constexpr size_t kRawTailSize = 32;
constexpr int kMatrixRows = 8;
constexpr int kMatrixColumns = 13;

struct FrameStatistics {
  uint64_t frames = 0;
  uint64_t bytes = 0;
  uint64_t receivedBytes = 0;
  uint64_t badLength = 0;
  uint64_t badDone = 0;
  uint64_t overruns = 0;
  uint64_t dmaErrors = 0;
  uint8_t latest[kMaxPayload] = {};
  uint8_t latestLength = 0;
  uint8_t rawTail[kRawTailSize] = {};
  uint8_t rawTailHead = 0;
  uint8_t rawTailLength = 0;

  void recordReceived(uint8_t value) {
    rawTail[rawTailHead] = value;
    rawTailHead = (rawTailHead + 1) % kRawTailSize;
    if (rawTailLength < kRawTailSize) {
      ++rawTailLength;
    }
    ++receivedBytes;
  }

  bool record(const uint8_t *payload, size_t length, bool doneIsValid) {
    if (length == 0 || length > kMaxPayload) {
      ++badLength;
      return false;
    }
    if (!doneIsValid) {
      ++badDone;
      return false;
    }
    memcpy(latest, payload, length);
    latestLength = length;
    ++frames;
    bytes += length;
    return true;
  }
};

// Frames enter as a unit so an overloaded display never shows a partial frame.
class DisplayQueue {
 public:
  void append(const uint8_t *payload, size_t length) {
    if (length > kCapacity - size_) {
      dropped_ += length;
      return;
    }
    for (size_t i = 0; i < length; ++i) {
      data_[(head_ + size_) % kCapacity] = payload[i];
      ++size_;
    }
  }

  bool take(uint8_t &character) {
    if (!size_) return false;
    character = data_[head_];
    head_ = (head_ + 1) % kCapacity;
    --size_;
    return true;
  }

  void clear() {
    head_ = 0;
    size_ = 0;
  }

  size_t size() const { return size_; }
  uint64_t dropped() const { return dropped_; }

 private:
  static constexpr size_t kCapacity = 10240;
  uint8_t data_[kCapacity] = {};
  size_t head_ = 0;
  size_t size_ = 0;
  uint64_t dropped_ = 0;
};

// Both SPI lanes use the same falling edges and put the earliest bit
// in bit 7. Process runs of FRAME=1 or FRAME=0, including transitions
// that land inside a captured byte.
class FrameReceiver {
 public:
  bool betweenFrames() const { return !bits_ && !pendingBits_ && idleBits_ == 2; }

  void idleData(uint8_t data) {
    older_ = history_ >> 56;
    history_ = (history_ << 8) | data;
    lastFrameMask = 0;
  }

  __attribute__((optimize("O3"))) void add(uint8_t data, uint8_t frame) {
    idleData(data);
    if (pendingBits_) {
      finishFrame();
      pendingBits_ = 0;
    }
    if (frame) ++frameHighGroups;
    lastFrameMask = frame;
    for (unsigned remaining = 8; remaining;) {
      const bool valid = frame & 0x80;
      const uint32_t transitions = static_cast<uint32_t>(valid ? frame ^ 0xff : frame) << 24;
      const unsigned leading = __builtin_clz(transitions | 1u);
      const unsigned run = leading < remaining ? leading : remaining;

      if (valid) {
        if (synchronized) {
          if (!bits_ && previousFrame_ && idleBits_ < 2) ++badGap;
          if (bits_ <= kMaxFrameBits) bits_ += run;
        }
        idleBits_ = 0;
      } else {
        if (bits_) {
          if (bits_ < 9 || bits_ > kMaxFrameBits || (bits_ & 7) != 1) {
            ++statistics.badLength;
          } else {
            pendingBits_ = bits_;
            pendingShift_ = remaining + 8;
          }
          bits_ = 0;
          previousFrame_ = true;
        }
        idleBits_ += run;
        if (idleBits_ >= 2) {
          idleBits_ = 2;
          synchronized = true;
        }
      }

      frame <<= run;
      remaining -= run;
    }
  }

  FrameStatistics statistics;
  DisplayQueue displayQueue;
  void skipToFrameBoundary() {
    synchronized = false;
    history_ = 0;
    older_ = 0;
    bits_ = 0;
    pendingBits_ = 0;
    idleBits_ = 0;
    previousFrame_ = false;
  }

  void restartAlignment() {
    skipToFrameBoundary();
    candidates = kAllCandidates;
    failures_ = 0;
  }

  uint64_t frameHighGroups = 0;
  uint64_t badGap = 0;
  uint64_t alignmentWaits = 0;
  uint32_t candidates = kAllCandidates;
  uint8_t lastFrameMask = 0;
  bool synchronized = true;

 private:
  static constexpr unsigned kMaxFrameBits = 8 * kMaxPayload + 1;
  static constexpr int kMaxSkew = 6;
  static constexpr uint32_t kAllCandidates = (1u << (2 * kMaxSkew + 1)) - 1;
  uint64_t history_ = 0;
  uint32_t older_ = 0;
  unsigned bits_ = 0;
  unsigned pendingBits_ = 0;
  unsigned pendingShift_ = 0;
  unsigned idleBits_ = 2;
  unsigned failures_ = 0;
  bool previousFrame_ = false;

  uint64_t candidateFrame(unsigned index) const {
    const unsigned shift = pendingShift_ + kMaxSkew - index;
    const uint64_t mask = (uint64_t{1} << pendingBits_) - 1;
    return ((history_ >> shift) | (uint64_t{older_} << (64 - shift))) & mask;
  }

  static bool unpack(uint64_t packed, unsigned length, uint8_t *bytes) {
    if (!(packed & 1)) return false;
    packed >>= 1;
    for (unsigned i = length; i != 0; --i, packed >>= 8) {
      bytes[i - 1] = packed;
      if (!bytes[i - 1]) return false;
    }
    return true;
  }

  void finishFrame() {
    const unsigned length = pendingBits_ / 8;
    uint8_t bytes[kMaxPayload];
    uint32_t matched = 0;
    // Across successive frames, keep only offsets that consistently put a
    // 1 on the last valid sample and produce nonzero payload bytes.
    for (uint32_t options = candidates; options; options &= options - 1) {
      const unsigned index = __builtin_ctz(options);
      if (unpack(candidateFrame(index), length, bytes)) matched |= 1u << index;
    }
    if (!matched) {
      ++statistics.badDone;
      // A corrupt sample should not discard an established alignment.
      if (++failures_ >= 3) {
        failures_ = 0;
        candidates = kAllCandidates;
      }
      return;
    }

    failures_ = 0;
    candidates = matched;
    if (matched & (matched - 1)) {
      ++alignmentWaits;
      return;
    }
    unpack(candidateFrame(__builtin_ctz(matched)), length, bytes);
    statistics.record(bytes, length, true);
    displayQueue.append(bytes, length);
  }
};

class MatrixText {
 public:
  bool advance(DisplayQueue &queue, uint32_t now,
               uint8_t (&pixels)[kMatrixRows * kMatrixColumns]) {
    if (column_ == kCharacterPitch && !queue.size()) {
      hasStep_ = false;
      return false;
    }

    // Shorten the interval immediately when more characters arrive. Stretch
    // it again as the queue drains, keeping each glyph in FIFO order.
    const uint32_t interval = intervalFor(queue.size());
    if (hasStep_ && now - lastStep_ < interval) return false;
    if (column_ == kCharacterPitch) {
      if (!queue.take(character_)) return false;
      column_ = 0;
    }

    for (int row = 0; row < kMatrixRows; ++row) {
      uint8_t *line = pixels + row * kMatrixColumns;
      memmove(line, line + 1, kMatrixColumns - 1);
      line[kMatrixColumns - 1] = column_ < kGlyphWidth
          ? (font8x8_basic[character_][row] >> column_) & 1 : 0;
    }

    ++column_;
    lastStep_ = now;
    hasStep_ = true;
    lastInterval_ = interval;
    return true;
  }

  uint32_t lastInterval() const { return lastInterval_; }

 private:
  static constexpr unsigned kGlyphWidth = 8;
  static constexpr unsigned kCharacterPitch = kGlyphWidth + 1;

  static uint32_t intervalFor(size_t waiting) {
    constexpr uint32_t kSlowMs = 100;
    constexpr uint32_t kFastMs = 15;
    const uint32_t interval = kSlowMs * 4 / (4 + waiting);
    return interval < kFastMs ? kFastMs : interval;
  }

  uint32_t lastStep_ = 0;
  uint32_t lastInterval_ = 0;
  unsigned column_ = kCharacterPitch;
  uint8_t character_ = ' ';
  bool hasStep_ = false;
};
