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

// The first SCK edge after an idle start is the first payload bit. At
// each character boundary a 0 starts another ASCII byte and a 1 ends
// the frame. SPI's 8-bit words may straddle those boundaries.
class FrameReceiver {
 public:
  void add(uint8_t value) {
    statistics.recordReceived(value);
    if (!synchronized) {
      acquire(value);
      return;
    }
    consume(value, 8);
  }

  void overrun() {
    ++statistics.overruns;
    loseSync();
  }

  FrameStatistics statistics;
  DisplayQueue displayQueue;
  bool synchronized = true;
  uint64_t resyncs = 0;

 private:
  static constexpr size_t kSyncBytes = 32;
  static constexpr size_t kSyncFrames = 4;
  uint8_t syncData_[kSyncBytes] = {};
  size_t syncLength_ = 0;
  uint16_t pending_ = 0;
  unsigned pendingBits_ = 0;
  uint8_t payload_[kMaxPayload] = {};
  size_t length_ = 0;

  static bool printable(uint8_t value) {
    return value >= 0x20 && value <= 0x7e;
  }

  void loseSync() {
    synchronized = false;
    syncLength_ = 0;
    pending_ = 0;
    pendingBits_ = 0;
    length_ = 0;
  }

  void consume(uint8_t value, unsigned bits) {
    pending_ = (pending_ << bits) | value;
    pendingBits_ += bits;
    while (pendingBits_) {
      const bool leadingOne = (pending_ >> (pendingBits_ - 1)) & 1;
      if (leadingOne) {
        if (!length_) {
          ++statistics.badDone;
          loseSync();
          return;
        }
        --pendingBits_;
        if (statistics.record(payload_, length_, true)) {
          displayQueue.append(payload_, length_);
        }
        length_ = 0;
      } else {
        if (pendingBits_ < 8) {
          return;
        }
        const uint8_t character = static_cast<uint8_t>(pending_ >> (pendingBits_ - 8));
        if (length_ == kMaxPayload || !printable(character)) {
          ++statistics.badLength;
          loseSync();
          return;
        }
        pendingBits_ -= 8;
        payload_[length_++] = character;
      }
    }
  }

  uint8_t window(size_t bit) const {
    const size_t byte = bit / 8;
    const unsigned shift = bit % 8;
    const uint8_t high = syncData_[byte] << shift;
    return shift && byte + 1 < syncLength_
        ? high | (syncData_[byte + 1] >> (8 - shift)) : high;
  }

  void acquire(uint8_t value) {
    if (syncLength_ == kSyncBytes) {
      memmove(syncData_, syncData_ + 1, --syncLength_);
    }
    syncData_[syncLength_++] = value;
    const size_t total = syncLength_ * 8;
    for (size_t start = 0; start < 8 && start + 9 * kSyncFrames <= total; ++start) {
      size_t pos = start;
      size_t chars = 0;
      size_t frames = 0;
      while (pos < total) {
        const uint8_t next = window(pos);
        if (next & 0x80) {
          if (!chars) break;
          ++pos;
          chars = 0;
          if (++frames == kSyncFrames) {
            // Discard the trial frames. The starting bit may have been
            // inside an earlier frame even when the following ones agree.
            synchronized = true;
            ++resyncs;
            for (; pos < total && synchronized;) {
              const size_t left = total - pos;
              const unsigned count = left < 8 ? left : 8;
              consume(window(pos) >> (8 - count), count);
              pos += count;
            }
            syncLength_ = 0;
            return;
          }
        } else {
          if (pos + 8 > total || chars == kMaxPayload || !printable(next)) break;
          ++chars;
          pos += 8;
        }
      }
    }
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
