#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Font8x8.h"

// Sender: JK FPGA.md 3.8 (rom.jkm.json). One frame is the non-0x00 bytes of
// the result (MSB first) plus done=1, 9-49 bits; a lone 0x00 is the done bit
// alone. frame=1 covers the whole frame, frame=0 for at least two samples
// between frames. The error frame is 49 ones plus a cause bit (0 overflow,
// 1 multiple lines); the sender stops after it.
constexpr size_t kMaxPayload = 6;
constexpr unsigned kMaxFrameBits = 8 * kMaxPayload + 1;
constexpr unsigned kErrorFrameBits = kMaxFrameBits + 1;
constexpr unsigned kNoSenderError = 255;
constexpr unsigned kRawWords = 16;  // 64 samples around the latest frame
constexpr int kMatrixRows = 8;
constexpr int kMatrixColumns = 13;

enum RejectReason : unsigned {
  kRejectNone = 0,
  kRejectUnaligned = 1,  // length is not 8n+1
  kRejectTooLong = 2,    // longer than 49 bits and not the error frame
  kRejectNoDone = 3,     // last bit is 0
  kRejectZeroByte = 4,   // 0x00 inside a frame
  kRejectNotAscii = 5,   // byte above 0x7f
};

struct ReceiveStatistics {
  uint64_t frames = 0;
  uint64_t bytes = 0;
  uint64_t nulFrames = 0;
  uint64_t badGap = 0;
  uint64_t unaligned = 0;
  uint64_t tooLong = 0;
  uint64_t noDone = 0;
  uint64_t zeroByte = 0;
  uint64_t notAscii = 0;
  uint64_t senderErrors = 0;
  unsigned senderCause = kNoSenderError;
  uint8_t latest[kMaxPayload] = {};
  uint8_t latestLength = 0;
  unsigned rejectBits = 0;
  unsigned rejectReason = kRejectNone;
  uint64_t rejectData = 0;
  // Raw PSSI words (4 samples each, earliest first) ending one word after
  // the word in which the latest frame finished, idle samples included.
  uint32_t raw[kRawWords] = {};

  uint64_t rejected() const {
    return unaligned + tooLong + noDone + zeroByte + notAscii;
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

// Each PSSI sample is one byte: bit 0 = sdo, bit 1 = frame.
class FrameReceiver {
 public:
  ReceiveStatistics statistics;
  DisplayQueue displayQueue;
  bool synchronized = false;

  // Start over after a capture restart or skipped samples: wait for two
  // idle samples so the first frame is never a partial one.
  void reset() {
    synchronized = false;
    length_ = 0;
    packed_ = 0;
    gap_ = 0;
    seenFrame_ = false;
  }

  void clearRecords() {
    statistics = ReceiveStatistics{};
    displayQueue.clear();
    reset();
  }

  // Four samples packed in one 32-bit DMA word, earliest in the low byte.
  void group(uint32_t word) {
    if ((word & 0x02020202u) == 0x02020202u) {
      const unsigned nibble = ((word & 1u) << 3) | ((word >> 6) & 4u) |
                              ((word >> 15) & 2u) | ((word >> 24) & 1u);
      active(nibble, 4);
    } else {
      for (unsigned i = 0, w = word; i < 4; ++i, w >>= 8) {
        if (w & 2u) active(w & 1u, 1);
        else idle();
      }
    }
    remember(word);
  }

  // A run of skipped idle words; lastWord is the final one, kept as the
  // samples just before the next frame.
  void idleRun(uint32_t lastWord) {
    if (length_) finish();
    if (postWords_) freeze();
    remember(lastWord);
    gap_ = 2;
    synchronized = true;
  }

 private:
  uint64_t packed_ = 0;
  unsigned length_ = 0;
  unsigned gap_ = 0;
  bool seenFrame_ = false;
  uint32_t history_[kRawWords] = {};
  unsigned historyHead_ = 0;
  unsigned postWords_ = 0;

  void remember(uint32_t word) {
    history_[historyHead_] = word;
    historyHead_ = (historyHead_ + 1) % kRawWords;
    if (postWords_ && --postWords_ == 0) freeze();
  }

  void freeze() {
    postWords_ = 0;
    for (unsigned i = 0; i < kRawWords; ++i) {
      statistics.raw[i] = history_[(historyHead_ + i) % kRawWords];
    }
  }

  void idle() {
    if (length_) finish();
    if (gap_ < 2) ++gap_;
    if (gap_ >= 2) synchronized = true;
  }

  void active(unsigned data, unsigned bits) {
    if (synchronized) {
      if (!length_ && seenFrame_ && gap_ < 2) ++statistics.badGap;
      // Keep the first 60 bits; the length keeps counting past that.
      if (length_ + bits <= 60) packed_ = (packed_ << bits) | data;
      length_ += bits;
    }
    gap_ = 0;
  }

  void reject(unsigned bits, uint64_t data, unsigned reason, uint64_t &counter) {
    ++counter;
    statistics.rejectBits = bits;
    statistics.rejectData = data;
    statistics.rejectReason = reason;
  }

  void finish() {
    const unsigned bits = length_;
    const uint64_t packed = packed_;
    length_ = 0;
    packed_ = 0;
    seenFrame_ = true;
    postWords_ = 2;  // this word and the next one

    constexpr uint64_t kOnes49 = (uint64_t(1) << (kErrorFrameBits - 1)) - 1;
    if (bits == kErrorFrameBits && (packed >> 1) == kOnes49) {
      ++statistics.senderErrors;
      statistics.senderCause = packed & 1;
      return;
    }
    if (bits > kMaxFrameBits) {
      reject(bits, packed, kRejectTooLong, statistics.tooLong);
      return;
    }
    if ((bits & 7) != 1) {
      reject(bits, packed, kRejectUnaligned, statistics.unaligned);
      return;
    }
    if (!(packed & 1)) {
      reject(bits, packed, kRejectNoDone, statistics.noDone);
      return;
    }

    // The sender drops the trailing 0x00 bytes; a done-only frame is 0x00.
    uint8_t bytes[kMaxPayload] = {};
    const unsigned count = bits / 8;
    const unsigned length = count ? count : 1;
    for (unsigned i = 0; i < count; ++i) {
      bytes[i] = packed >> (1 + (count - 1 - i) * 8);
      if (bytes[i] == 0) {
        reject(bits, packed, kRejectZeroByte, statistics.zeroByte);
        return;
      }
      if (bytes[i] > 0x7f) {
        reject(bits, packed, kRejectNotAscii, statistics.notAscii);
        return;
      }
    }
    if (!count) ++statistics.nulFrames;
    memcpy(statistics.latest, bytes, length);
    statistics.latestLength = length;
    ++statistics.frames;
    statistics.bytes += length;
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
