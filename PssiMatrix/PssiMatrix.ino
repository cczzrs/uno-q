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
uint32_t displayClears = 0;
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
uint64_t activeGroups = 0;
uint32_t captureRestarts = 0;
bool ready = false;
bool captureClearRequested = false;

K_THREAD_STACK_DEFINE(captureStack, 4096);
k_thread captureThread;

void configurePins() {
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_GPIOC | LL_AHB2_GRP1_PERIPH_GPIOD |
                           LL_AHB2_GRP1_PERIPH_DCMI_PSSI);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPDMA1);
  LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_6, LL_GPIO_AF_10);  // PSSI_D0 = sdo
  LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_7, LL_GPIO_AF_10);  // PSSI_D1 = frame
  LL_GPIO_SetAFPin_8_15(GPIOD, LL_GPIO_PIN_9, LL_GPIO_AF_10); // PSSI_PDCK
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
  // CKPOL=0 is receive on falling edges. EDM=0 packs 8-bit samples
  // into each 32-bit word. DE and RDY are disabled.
  PSSI->CR = PSSI_CR_ENABLE | PSSI_CR_DMAEN;
  return true;
}

// Read the mask once for 32 consecutive sampling edges during idle.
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
      ++receiver.statistics.overruns;
      if (dmaError) ++receiver.statistics.dmaErrors;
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
        receiver.idleGroup();
        i += idle;
        continue;
      }
      const uint32_t index = ((consumed + i) & kRingMask) / 4;
      const uint32_t word = ring[index];
      if (word & kFrameMask) {
        ++activeGroups;
        receiver.group(word);
        i += 4;
      } else {
        receiver.idleGroup();
        i += 4;

      }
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
  activeGroups = 0;
  captureRestarts = 0;
  matrixUpdates = 0;
  displayClears = 0;
  clearRequested = true;
  captureClearRequested = true;
  k_mutex_unlock(&stateLock);
  return true;
}

String matrixStats() {
  k_mutex_lock(&stateLock, K_FOREVER);
  const FrameStatistics stats = receiver.statistics;
  const bool isReady = ready;
  const bool sync = receiver.synchronized;
  const uint64_t lost = skipped;
  const uint64_t groups = activeGroups;
  const unsigned queued = receiver.displayQueue.size();
  const uint64_t dropped = receiver.displayQueue.dropped();
  const uint32_t updates = matrixUpdates;
  const uint32_t clears = displayClears;
  const uint32_t restarts = captureRestarts;
  const uint32_t scroll = matrixText.lastInterval();
  const uint64_t badGap = receiver.badGap;
  const uint64_t shortFrames = receiver.shortFrames;
  const uint64_t longFrames = receiver.longFrames;
  const uint64_t unalignedFrames = receiver.unalignedFrames;
  const uint64_t badAscii = receiver.badAscii;
  const uint64_t asciiMsbRecovered = stats.asciiMsbRecovered;
  const unsigned rejectedBits = receiver.lastRejectedBits;
  const unsigned rejectReason = receiver.lastRejectReason;
  const uint64_t rejectedData = receiver.lastRejectedData;
  const uint64_t samples = captured;
  k_mutex_unlock(&stateLock);

  char last[2 * kMaxPayload + 1] = {};
  char lastRaw[2 * kMaxPayload + 1] = {};
  const char digits[] = "0123456789abcdef";
  for (unsigned i = 0; i < stats.latestLength; ++i) {
    last[2*i] = digits[stats.latest[i] >> 4];
    last[2*i + 1] = digits[stats.latest[i] & 15];
  }
  for (unsigned i = 0; i < stats.latestRawLength; ++i) {
    lastRaw[2*i] = digits[stats.latestRaw[i] >> 4];
    lastRaw[2*i + 1] = digits[stats.latestRaw[i] & 15];
  }
  char report[896];
  snprintf(report, sizeof(report),
    "{\"protocol\":\"pssi-falling\",\"uptime_ms\":%lu,\"frames\":%llu,\"bytes\":%llu,"
    "\"samples\":%llu,\"active_groups\":%llu,\"skipped_samples\":%llu,"
    "\"bad_length\":%llu,\"bad_done\":%llu,\"bad_gap\":%llu,\"ascii_msb_recovered\":%llu,"
    "\"short_frames\":%llu,\"long_frames\":%llu,\"unaligned_frames\":%llu,\"bad_ascii\":%llu,"
    "\"last_rejected_bits\":%u,\"last_reject_reason\":%u,\"last_rejected_data\":\"%llx\","
    "\"overruns\":%llu,\"dma_errors\":%llu,\"capture_restarts\":%lu,"
    "\"dma_ready\":%u,\"synchronized\":%u,\"matrix_updates\":%lu,"
    "\"display_queued\":%u,\"display_dropped\":%llu,\"display_clears\":%lu,"
    "\"scroll_ms\":%lu,\"last_hex\":\"%s\",\"last_raw_hex\":\"%s\"}",
    (unsigned long)millis(), (unsigned long long)stats.frames, (unsigned long long)stats.bytes,
    (unsigned long long)samples, (unsigned long long)groups, (unsigned long long)lost,
    (unsigned long long)stats.badLength, (unsigned long long)stats.badDone, (unsigned long long)badGap,
    (unsigned long long)asciiMsbRecovered,
    (unsigned long long)shortFrames, (unsigned long long)longFrames, (unsigned long long)unalignedFrames,
    (unsigned long long)badAscii, rejectedBits, rejectReason, (unsigned long long)rejectedData,
    (unsigned long long)stats.overruns, (unsigned long long)stats.dmaErrors, (unsigned long)restarts,
    isReady ? 1U : 0U, sync ? 1U : 0U, (unsigned long)updates, queued, (unsigned long long)dropped,
    (unsigned long)clears, (unsigned long)scroll, last, lastRaw);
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
