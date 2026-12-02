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
  uint64_t asciiMsbRecovered = 0;
  uint64_t overruns = 0;
  uint64_t dmaErrors = 0;
  uint8_t latest[kMaxPayload] = {};
  uint8_t latestLength = 0;
  uint8_t latestRaw[kMaxPayload] = {};
  uint8_t latestRawLength = 0;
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
    dropped_ = 0;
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

class FrameReceiver {
 public:
  FrameStatistics statistics;
  DisplayQueue displayQueue;
  uint64_t badGap = 0;
  uint64_t shortFrames = 0;
  uint64_t longFrames = 0;
  uint64_t unalignedFrames = 0;
  uint64_t badAscii = 0;
  unsigned lastRejectedBits = 0;
  unsigned lastRejectReason = 0;
  uint64_t lastRejectedData = 0;
  bool synchronized = false;

  void reset() {
    synchronized = false;
    length_ = 0;
    payload_ = 0;
    gap_ = 0;
    seenFrame_ = false;
  }

  void clearRecords() {
    statistics = FrameStatistics{};
    displayQueue.clear();
    badGap = 0;
    shortFrames = 0;
    longFrames = 0;
    unalignedFrames = 0;
    badAscii = 0;
    lastRejectedBits = 0;
    lastRejectReason = 0;
    lastRejectedData = 0;
    reset();
  }

  void idle() {
    if (length_) finish();
    if (gap_ < 2) ++gap_;
    if (gap_ >= 2) synchronized = true;
  }

  void group(uint32_t word) {
    // For four valid samples, gather the four D0 bits into one nibble.
    if ((word & 0x02020202u) == 0x02020202u) {
      const unsigned nibble = ((word & 1u) << 3) | ((word >> 6) & 4u) |
                              ((word >> 15) & 2u) | ((word >> 24) & 1u);
      active(nibble, 4);
      return;
    }
    for (unsigned i = 0; i < 4; ++i, word >>= 8) {
      if (word & 2u) active(word & 1u, 1);
      else idle();
    }
  }

  void idleGroup() {
    if (length_) finish();
    gap_ = 2;
    synchronized = true;
  }

 private:
  uint64_t payload_ = 0;
  unsigned length_ = 0;
  unsigned gap_ = 0;
  bool seenFrame_ = false;

  void active(unsigned data, unsigned bits) {
    if (synchronized) {
      if (!length_ && seenFrame_ && gap_ < 2) ++badGap;
      if (length_ <= 49) {
        payload_ = (payload_ << bits) | data;
        length_ += bits;
      }
    }
    gap_ = 0;
  }

  void reject(unsigned bits, uint64_t data, unsigned reason) {
    lastRejectedBits = bits;
    lastRejectedData = data;
    lastRejectReason = reason;
  }

  void finish() {
    const unsigned bits = length_;
    const uint64_t packed = payload_;
    length_ = 0;
    payload_ = 0;
    seenFrame_ = true;

    if (bits < 9 || bits > 49 || (bits & 7) != 1) {
      ++statistics.badLength;
      if (bits < 9) {
        ++shortFrames;
        reject(bits, packed, 1);
      } else if (bits > 49) {
        ++longFrames;
        reject(bits, packed, 2);
      } else {
        ++unalignedFrames;
        reject(bits, packed, 3);
      }
      return;
    }
    if (!(packed & 1)) {
      ++statistics.badDone;
      reject(bits, packed, 4);
      return;
    }

    uint8_t bytes[kMaxPayload];
    const unsigned length = bits / 8;
    for (unsigned i = 0; i < length; ++i) {
      bytes[i] = packed >> (1 + (length - 1 - i) * 8);
    }
    memcpy(statistics.latestRaw, bytes, length);
    statistics.latestRawLength = length;
    for (unsigned i = 0; i < length; ++i) {
      // ASCII payload bytes always have a zero high bit. The PSSI capture has
      // occasionally sampled that bit high; recover it for every byte while
      // retaining the unmodified bytes in latestRaw for diagnostics.
      if (bytes[i] & 0x80) {
        bytes[i] &= 0x7f;
        ++statistics.asciiMsbRecovered;
      }
      if (bytes[i] == 0 || bytes[i] > 0x7f) {
        ++badAscii;
        reject(bits, packed, 5);
        return;
      }
    }
    statistics.record(bytes, length, true);
    displayQueue.append(bytes, length);
  }
};

class MatrixText {
 public:
  void clear() {
    lastStep_ = 0;
    lastInterval_ = 0;
    column_ = kCharacterPitch;
    character_ = ' ';
    hasStep_ = false;
  }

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
