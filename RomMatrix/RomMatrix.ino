#include <Arduino_LED_Matrix.h>
#include <Arduino_RouterBridge.h>
#include <stdio.h>
#include <stm32u5xx_ll_bus.h>
#include <stm32u5xx_ll_dma.h>
#include <stm32u5xx_ll_gpio.h>
#include <zephyr/kernel.h>

#include "FrameDisplay.h"

Arduino_LED_Matrix matrix;
MatrixText matrixText;
FrameReceiver receiver;
k_mutex stateLock;
uint8_t pixels[kMatrixRows * kMatrixColumns] = {};
uint32_t matrixUpdates = 0;
bool clearRequested = false;

constexpr uint32_t kBlockBytes = 32768;
constexpr uint32_t kBlockCount = 2;
constexpr uint32_t kRingBytes = kBlockCount * kBlockBytes;
constexpr uint32_t kRingMask = kRingBytes - 1;
constexpr uint32_t kFrameMask = 0x02020202;
constexpr uint32_t kLinkUpdates = DMA_CLLR_UT1 | DMA_CLLR_UT2 |
    DMA_CLLR_UB1 | DMA_CLLR_USA | DMA_CLLR_UDA | DMA_CLLR_ULL;
constexpr uint32_t kDmaErrorMask = DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF | DMA_CSR_TOF;

alignas(32) volatile uint32_t ring[kRingBytes / 4] = {};
// Align the whole descriptor array so it cannot cross a 64 KiB DMA link page.
alignas(64) uint32_t nodes[kBlockCount][8] = {};
DMA_Channel_TypeDef *channel = nullptr;
uint8_t channelId = 0;
uint64_t captured = 0;
uint64_t skipped = 0;
uint32_t overruns = 0;
uint32_t dmaErrors = 0;
uint32_t captureRestarts = 0;
bool ready = false;
bool captureClearRequested = false;

K_THREAD_STACK_DEFINE(captureStack, 4096);
k_thread captureThread;

// Sender pins (JK FPGA.md 3.8): clk_out J1, sdo L1, frame L2.
void configurePins() {
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_GPIOC | LL_AHB2_GRP1_PERIPH_GPIOD |
                           LL_AHB2_GRP1_PERIPH_DCMI_PSSI);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPDMA1);
  LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_6, LL_GPIO_AF_10);  // PSSI_D0 = sdo
  LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_7, LL_GPIO_AF_10);  // PSSI_D1 = frame
  LL_GPIO_SetAFPin_8_15(GPIOD, LL_GPIO_PIN_9, LL_GPIO_AF_10); // PSSI_PDCK = clk_out
  LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_6, LL_GPIO_PULL_DOWN);
  LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_7, LL_GPIO_PULL_DOWN);
  LL_GPIO_SetPinPull(GPIOD, LL_GPIO_PIN_9, LL_GPIO_PULL_DOWN);
  LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_6, LL_GPIO_MODE_ALTERNATE);
  LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_7, LL_GPIO_MODE_ALTERNATE);
  LL_GPIO_SetPinMode(GPIOD, LL_GPIO_PIN_9, LL_GPIO_MODE_ALTERNATE);
}

bool startCapture() {
  for (int i = 15; !channel && i >= 0; --i) {
    auto *candidate = reinterpret_cast<DMA_Channel_TypeDef *>(GPDMA1_BASE + 0x50 + i * 0x80);
    if (!(candidate->CCR & DMA_CCR_EN) && (candidate->CSR & DMA_CSR_IDLEF)) {
      channel = candidate;
      channelId = i;
    }
  }
  if (!channel || (channel->CCR & DMA_CCR_EN)) return false;

  LL_AHB2_GRP1_ForceReset(LL_AHB2_GRP1_PERIPH_DCMI_PSSI);
  LL_AHB2_GRP1_ReleaseReset(LL_AHB2_GRP1_PERIPH_DCMI_PSSI);
  const uint32_t base = reinterpret_cast<uint32_t>(ring);
  for (uint32_t i = 0; i < kBlockCount; ++i) {
    auto &node = nodes[i];
    node[0] = DMA_CTR1_DINC | DMA_CTR1_DAP | DMA_CTR1_SDW_LOG2_1 | DMA_CTR1_DDW_LOG2_1;
    node[1] = LL_GPDMA1_REQUEST_DCMI_PSSI;
    node[2] = kBlockBytes;
    node[3] = reinterpret_cast<uint32_t>(&PSSI->DR);
    node[4] = base + i * kBlockBytes;
    const uint32_t next = reinterpret_cast<uint32_t>(nodes[(i + 1) % kBlockCount]);
    node[5] = (next & DMA_CLLR_LA) | kLinkUpdates;
  }

  const uint32_t first = reinterpret_cast<uint32_t>(nodes[0]);
  channel->CCR = 0;
  channel->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF | kDmaErrorMask | DMA_CFCR_SUSPF;
  channel->CTR1 = 0;
  channel->CTR2 = 0;
  channel->CBR1 = 0;
  channel->CLBAR = first & DMA_CLBAR_LBA;
  channel->CLLR = (first & DMA_CLLR_LA) | kLinkUpdates;
  __DMB();
  channel->CCR = DMA_CCR_PRIO | DMA_CCR_EN;
  // CKPOL=0 samples on the falling edge of clk_out. EDM=0 packs 8-bit
  // samples into each 32-bit word. DE and RDY are disabled.
  PSSI->CR = PSSI_CR_ENABLE | PSSI_CR_DMAEN;
  return true;
}

// Skip whole 32-sample blocks in which frame is never high.
__attribute__((optimize("O3"))) uint32_t skipIdleBlocks(uint32_t position, uint32_t count) {
  uint32_t skippedBytes = 0;
  while (count - skippedBytes >= 32) {
    const uint32_t index = ((position + skippedBytes) & kRingMask) / 4;
    if ((index & 7) != 0) break;
    const auto *words = ring + index;
    const uint32_t activity = words[0] | words[1] | words[2] | words[3] |
                              words[4] | words[5] | words[6] | words[7];
    if (activity & kFrameMask) break;
    skippedBytes += 32;
  }
  return skippedBytes;
}

void consumeSamples(void *, void *, void *) {
  uint32_t produced = 0;
  uint32_t consumed = 0;
  unsigned batches = 0;

  for (;;) {
    if (!ready) {
      const bool armed = startCapture();
      k_mutex_lock(&stateLock, K_FOREVER);
      ready = armed;
      k_mutex_unlock(&stateLock);
      if (!armed) {
        k_sleep(K_MSEC(2));
        continue;
      }
    }

    const bool dmaError = channel->CSR & kDmaErrorMask;
    const bool overrun = PSSI->RIS & PSSI_RIS_OVR_RIS;
    if (dmaError || overrun) {
      PSSI->CR = 0;
      LL_DMA_DisableChannel(GPDMA1, channelId);
      k_mutex_lock(&stateLock, K_FOREVER);
      if (overrun) ++overruns;
      if (dmaError) ++dmaErrors;
      ++captureRestarts;
      ready = false;
      receiver.reset();
      k_mutex_unlock(&stateLock);
      produced = consumed = 0;
      k_sleep(K_MSEC(2));
      continue;
    }

    uint32_t delta = 0;
    const uint32_t offset = channel->CDAR - reinterpret_cast<uint32_t>(ring);
    if (offset < kRingBytes) {
      delta = (offset - (produced & kRingMask)) & kRingMask;
      produced += delta;
    }
    const uint32_t available = produced - consumed;
    if (available < 4) {
      k_sleep(K_USEC(100));
      continue;
    }
    const uint32_t count = available < 2048 ? available : 2048;
    __DMB();
    k_mutex_lock(&stateLock, K_FOREVER);
    if (captureClearRequested) {
      consumed = produced;
      receiver.reset();
      captureClearRequested = false;
      k_mutex_unlock(&stateLock);
      continue;
    }
    captured += delta;
    // Too far behind: DMA is about to overwrite unread samples.
    if (available >= kRingBytes - 8192) {
      const uint32_t drop = available - 4096;
      consumed += drop;
      skipped += drop;
      receiver.reset();
      k_mutex_unlock(&stateLock);
      continue;
    }
    for (uint32_t i = 0; i < count;) {
      if (const uint32_t idle = skipIdleBlocks(consumed + i, count - i)) {
        receiver.idleRun(ring[((consumed + i + idle - 4) & kRingMask) / 4]);
        i += idle;
        continue;
      }
      receiver.group(ring[((consumed + i) & kRingMask) / 4]);
      i += 4;
    }
    consumed += count;
    k_mutex_unlock(&stateLock);
    if (++batches == 64) {
      batches = 0;
      k_sleep(K_USEC(100));
    }
  }
}

bool clearMatrixQueue() {
  k_mutex_lock(&stateLock, K_FOREVER);
  receiver.clearRecords();
  captured = 0;
  skipped = 0;
  overruns = 0;
  dmaErrors = 0;
  captureRestarts = 0;
  matrixUpdates = 0;
  clearRequested = true;
  captureClearRequested = true;
  k_mutex_unlock(&stateLock);
  return true;
}

String matrixStats() {
  k_mutex_lock(&stateLock, K_FOREVER);
  const ReceiveStatistics s = receiver.statistics;
  const bool isReady = ready;
  const bool sync = receiver.synchronized;
  const uint64_t samples = captured;
  const uint64_t lost = skipped;
  const uint32_t overrunCount = overruns;
  const uint32_t dmaErrorCount = dmaErrors;
  const uint32_t restarts = captureRestarts;
  const unsigned queued = receiver.displayQueue.size();
  const uint64_t dropped = receiver.displayQueue.dropped();
  const uint32_t updates = matrixUpdates;
  const uint32_t scroll = matrixText.lastInterval();
  k_mutex_unlock(&stateLock);

  char last[2 * kMaxPayload + 1] = {};
  const char digits[] = "0123456789abcdef";
  for (unsigned i = 0; i < s.latestLength; ++i) {
    last[2*i] = digits[s.latest[i] >> 4];
    last[2*i + 1] = digits[s.latest[i] & 15];
  }
  // Bit 0 of each sample is sdo, bit 1 is frame.
  char rawSdo[4 * kRawWords + 1] = {};
  char rawFrame[4 * kRawWords + 1] = {};
  for (unsigned i = 0; i < 4 * kRawWords; ++i) {
    const uint8_t sample = s.raw[i / 4] >> (8 * (i % 4));
    rawSdo[i] = '0' + (sample & 1);
    rawFrame[i] = '0' + ((sample >> 1) & 1);
  }
  char report[1280];
  snprintf(report, sizeof(report),
    "{\"protocol\":\"rom-pssi\",\"uptime_ms\":%lu,\"frames\":%llu,\"bytes\":%llu,"
    "\"nul_frames\":%llu,\"samples\":%llu,\"skipped_samples\":%llu,"
    "\"rejected\":%llu,\"unaligned\":%llu,\"too_long\":%llu,\"no_done\":%llu,"
    "\"zero_byte\":%llu,\"not_ascii\":%llu,\"bad_gap\":%llu,"
    "\"reject_bits\":%u,\"reject_reason\":%u,\"reject_data\":\"%llx\","
    "\"sender_errors\":%llu,\"sender_cause\":%u,"
    "\"overruns\":%lu,\"dma_errors\":%lu,\"capture_restarts\":%lu,"
    "\"dma_ready\":%u,\"synchronized\":%u,\"matrix_updates\":%lu,"
    "\"display_queued\":%u,\"display_dropped\":%llu,"
    "\"scroll_ms\":%lu,\"last_hex\":\"%s\",\"raw_sdo\":\"%s\",\"raw_frame\":\"%s\"}",
    (unsigned long)millis(), (unsigned long long)s.frames, (unsigned long long)s.bytes,
    (unsigned long long)s.nulFrames, (unsigned long long)samples, (unsigned long long)lost,
    (unsigned long long)s.rejected(), (unsigned long long)s.unaligned,
    (unsigned long long)s.tooLong, (unsigned long long)s.noDone,
    (unsigned long long)s.zeroByte, (unsigned long long)s.notAscii,
    (unsigned long long)s.badGap,
    s.rejectBits, s.rejectReason, (unsigned long long)s.rejectData,
    (unsigned long long)s.senderErrors, s.senderCause,
    (unsigned long)overrunCount, (unsigned long)dmaErrorCount, (unsigned long)restarts,
    isReady ? 1U : 0U, sync ? 1U : 0U, (unsigned long)updates, queued,
    (unsigned long long)dropped, (unsigned long)scroll, last, rawSdo, rawFrame);
  return String(report);
}

void setup() {
  k_mutex_init(&stateLock);
  matrix.begin();
  matrix.setGrayscaleBits(1);
  matrix.draw(pixels);
  configurePins();
  k_thread_create(&captureThread, captureStack, K_THREAD_STACK_SIZEOF(captureStack),
                  consumeSamples, nullptr, nullptr, nullptr, 6, 0, K_NO_WAIT);
  // Same RPC names as the earlier examples, so the deployed POWER key
  // service and ADB monitor keep working.
  if (Bridge.begin()) {
    Bridge.provide("spi_matrix_stats", matrixStats);
    Bridge.provide("spi_matrix_clear", clearMatrixQueue);
  }
}

void loop() {
  k_mutex_lock(&stateLock, K_FOREVER);
  const bool cleared = clearRequested;
  if (cleared) {
    memset(pixels, 0, sizeof(pixels));
    matrixText.clear();
    clearRequested = false;
  }
  const bool redraw = cleared || matrixText.advance(receiver.displayQueue, millis(), pixels);
  k_mutex_unlock(&stateLock);
  if (redraw) {
    matrix.draw(pixels);
    if (!cleared) {
      k_mutex_lock(&stateLock, K_FOREVER);
      ++matrixUpdates;
      k_mutex_unlock(&stateLock);
    }
  }
  k_sleep(K_MSEC(1));
}
