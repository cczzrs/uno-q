#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Font8x8.h"

constexpr int kMatrixRows = 8;
constexpr int kMatrixColumns = 13;

// Characters wait here for the matrix. When it is full, new characters are
// dropped and counted; the matrix scrolls far slower than the link delivers.
class DisplayQueue {
 public:
  // Appends what fits; the rest is counted as dropped.
  void append(const uint8_t *data, size_t count) {
    const size_t fit = count < kCapacity - size_ ? count : kCapacity - size_;
    for (size_t i = 0; i < fit; ++i) data_[(head_ + size_ + i) % kCapacity] = data[i];
    size_ += fit;
    dropped_ += count - fit;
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
  void resetDropped() { dropped_ = 0; }

 private:
  static constexpr size_t kCapacity = 10240;
  uint8_t data_[kCapacity] = {};
  size_t head_ = 0;
  size_t size_ = 0;
  uint64_t dropped_ = 0;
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

  void clear() {
    column_ = kCharacterPitch;
    hasStep_ = false;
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
