#include <Arduino_LED_Matrix.h>

constexpr uint8_t kRows = 8;
constexpr uint8_t kColumns = 13;
constexpr uint8_t kPixelCount = kRows * kColumns;
constexpr unsigned long kStepMs = 90;
constexpr unsigned long kPauseMs = 400;

Arduino_LED_Matrix matrix;
uint8_t frame[kPixelCount] = {};

void setup() {
  matrix.begin();
  matrix.setGrayscaleBits(1);
}

void loop() {
  for (uint8_t pixel = 0; pixel < kPixelCount; ++pixel) {
    frame[pixel] = 1;
    matrix.draw(frame);
    delay(kStepMs);
    frame[pixel] = 0;
  }

  matrix.draw(frame);
  delay(kPauseMs);
}
