#include <Arduino_LED_Matrix.h>
#include <Arduino_RouterBridge.h>
#include <stdio.h>
#include <stm32u5xx_ll_bus.h>
#include <stm32u5xx_ll_dma.h>
#include <stm32u5xx_ll_gpio.h>
#include <stm32u5xx_ll_rcc.h>
#include <stm32u5xx_ll_spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "FrameDisplay.h"

Arduino_LED_Matrix matrix;
MatrixText matrixText;
FrameReceiver receiver;
struct k_mutex statisticsLock;
uint8_t pixels[kMatrixRows * kMatrixColumns] = {};
uint32_t matrixUpdates = 0;
uint32_t displayClears = 0;

// Both SPI peripherals sample the same clock in mode 1. Separate DMA
// rings preserve byte order even when one DMA channel is serviced first.
constexpr uint32_t kRingSize = 32768;
constexpr uint32_t kRingMask = kRingSize - 1;
constexpr uint32_t kDmaLinkUpdates = DMA_CLLR_UT1 | DMA_CLLR_UT2 |
    DMA_CLLR_UB1 | DMA_CLLR_USA | DMA_CLLR_UDA | DMA_CLLR_ULL;
constexpr uint32_t kDmaErrors = DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF | DMA_CSR_TOF;

struct CaptureLane {
  alignas(32) volatile uint8_t ring[kRingSize] = {};
  alignas(32) uint32_t node[8] = {};
  DMA_Channel_TypeDef *channel = nullptr;
  uint32_t produced = 0;
  uint8_t channelId = 0;

  bool arm(SPI_TypeDef *spi, uint32_t request) {
    for (int index = 15; !channel && index >= 0; --index) {
      auto *candidate = reinterpret_cast<DMA_Channel_TypeDef *>(
          GPDMA1_BASE + 0x50 + static_cast<uint32_t>(index) * 0x80);
      if (!(candidate->CCR & DMA_CCR_EN) && (candidate->CSR & DMA_CSR_IDLEF)) {
        channel = candidate;
        channelId = index;
        break;
      }
    }
    if (!channel || (channel->CCR & DMA_CCR_EN)) return false;
    produced = 0;

    const uint32_t address = reinterpret_cast<uint32_t>(node);
    node[0] = DMA_CTR1_DINC | DMA_CTR1_DAP;
    node[1] = request;
    node[2] = kRingSize;
    node[3] = reinterpret_cast<uint32_t>(&spi->RXDR);
    node[4] = reinterpret_cast<uint32_t>(ring);
    node[5] = (address & DMA_CLLR_LA) | kDmaLinkUpdates;

    channel->CCR = 0;
    channel->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF | kDmaErrors | DMA_CFCR_SUSPF;
    channel->CTR1 = 0;
    channel->CTR2 = 0;
    channel->CBR1 = 0;
    channel->CSAR = 0;
    channel->CDAR = 0;
    channel->CLBAR = address & DMA_CLBAR_LBA;
    channel->CLLR = node[5];
    __DMB();
    channel->CCR = DMA_CCR_PRIO | DMA_CCR_EN;
    spi->CFG1 |= SPI_CFG1_RXDMAEN;
    return true;
  }

  bool poll(uint32_t &dmaErrors) {
    const uint32_t flags = channel->CSR;
    if (const uint32_t errors = flags & kDmaErrors) {
      channel->CFCR = errors;
      ++dmaErrors;
      return false;
    }

    // Poll well within one DMA ring lap. The destination pointer is
    // the source of truth; the completion flag can arrive before reload.
    const uint32_t offset = channel->CDAR - reinterpret_cast<uint32_t>(ring);
    if (offset < kRingSize) {
      produced += (offset - (produced & kRingMask)) & kRingMask;
    }
    if (flags & DMA_CSR_TCF) channel->CFCR = DMA_CFCR_TCF;
    return true;
  }
};

CaptureLane dataLane;
CaptureLane frameLane;
bool captureReady = false;
enum class CaptureFault : unsigned { None, Dma, Spi, ClockMismatch, Rearm };
CaptureFault captureFault = CaptureFault::None;
CaptureFault lastCaptureFault = CaptureFault::None;
uint32_t captureRestarts = 0;
atomic_t rearmRequested = ATOMIC_INIT(0);
uint32_t capturedData = 0;
uint32_t capturedFrame = 0;
uint32_t skippedGroups = 0;
uint32_t faultSpi1 = 0;
uint32_t faultSpi2 = 0;
K_THREAD_STACK_DEFINE(spiReceiverStack, 4096);
struct k_thread spiReceiverThread;

void configureSpi(SPI_TypeDef *spi) {
  LL_SPI_SetMode(spi, LL_SPI_MODE_SLAVE);
  LL_SPI_SetTransferDirection(spi, LL_SPI_SIMPLEX_RX);
  LL_SPI_SetClockPolarity(spi, LL_SPI_POLARITY_LOW);
  LL_SPI_SetClockPhase(spi, LL_SPI_PHASE_2EDGE);
  LL_SPI_SetTransferBitOrder(spi, LL_SPI_MSB_FIRST);
  LL_SPI_SetDataWidth(spi, LL_SPI_DATAWIDTH_8BIT);
  LL_SPI_SetFIFOThreshold(spi, LL_SPI_FIFO_TH_01DATA);
  LL_SPI_SetTransferSize(spi, 0);
  LL_SPI_SetNSSMode(spi, LL_SPI_NSS_SOFT);
  LL_SPI_SetInternalSSLevel(spi, LL_SPI_SS_LEVEL_LOW);
}

void startSpiReceiver() {
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_GPIOA | LL_AHB2_GRP1_PERIPH_GPIOB);
  LL_GPIO_SetAFPin_0_7(GPIOA, LL_GPIO_PIN_5, LL_GPIO_AF_5);    // A1: SPI1 clock
  LL_GPIO_SetAFPin_0_7(GPIOA, LL_GPIO_PIN_7, LL_GPIO_AF_5);    // A3: FRAME
  LL_GPIO_SetAFPin_8_15(GPIOB, LL_GPIO_PIN_13, LL_GPIO_AF_5);  // D13: SPI2 clock
  LL_GPIO_SetAFPin_8_15(GPIOB, LL_GPIO_PIN_15, LL_GPIO_AF_5);  // D11: SDO
  for (uint32_t pin : {LL_GPIO_PIN_5, LL_GPIO_PIN_7}) {
    LL_GPIO_SetPinPull(GPIOA, pin, LL_GPIO_PULL_DOWN);
    LL_GPIO_SetPinMode(GPIOA, pin, LL_GPIO_MODE_ALTERNATE);
  }
  for (uint32_t pin : {LL_GPIO_PIN_13, LL_GPIO_PIN_15}) {
    LL_GPIO_SetPinPull(GPIOB, pin, LL_GPIO_PULL_DOWN);
    LL_GPIO_SetPinMode(GPIOB, pin, LL_GPIO_MODE_ALTERNATE);
  }

  LL_RCC_SetSPIClockSource(LL_RCC_SPI1_CLKSOURCE_SYSCLK);
  LL_RCC_SetSPIClockSource(LL_RCC_SPI2_CLKSOURCE_SYSCLK);
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_SPI1);
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_SPI2);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPDMA1);
}

bool armSpiReceiver() {
  LL_APB2_GRP1_ForceReset(LL_APB2_GRP1_PERIPH_SPI1);
  LL_APB1_GRP1_ForceReset(LL_APB1_GRP1_PERIPH_SPI2);
  LL_APB2_GRP1_ReleaseReset(LL_APB2_GRP1_PERIPH_SPI1);
  LL_APB1_GRP1_ReleaseReset(LL_APB1_GRP1_PERIPH_SPI2);
  configureSpi(SPI1);
  configureSpi(SPI2);

  if (!dataLane.arm(SPI2, LL_GPDMA1_REQUEST_SPI2_RX)) return false;
  if (!frameLane.arm(SPI1, LL_GPDMA1_REQUEST_SPI1_RX)) {
    LL_DMA_DisableChannel(GPDMA1, dataLane.channelId);
    return false;
  }
  LL_SPI_Enable(SPI2);
  LL_SPI_Enable(SPI1);
  return true;
}

void spiReceiver(void *, void *, void *) {
  uint32_t consumed = 0;
  uint32_t dataBase = 0;
  uint32_t frameBase = 0;
  unsigned batches = 0;

  for (;;) {
    if (!captureReady) {
      const bool armed = armSpiReceiver();
      k_mutex_lock(&statisticsLock, K_FOREVER);
      if (armed) {
        if (captureFault != CaptureFault::None) ++captureRestarts;
        captureFault = CaptureFault::None;
      }
      captureReady = armed;
      k_mutex_unlock(&statisticsLock);
      if (!armed) {
        k_sleep(K_MSEC(20));
        continue;
      }
    }

    uint32_t dmaErrors = 0;
    const bool dataOk = dataLane.poll(dmaErrors);
    const bool frameOk = frameLane.poll(dmaErrors);
    const uint32_t dataAvailable = dataLane.produced - consumed;
    const uint32_t frameAvailable = frameLane.produced - consumed;
    const uint32_t spi1Status = SPI1->SR;
    const uint32_t spi2Status = SPI2->SR;
    const bool spiOverrun = (spi1Status | spi2Status) & SPI_SR_OVR;
    const uint32_t available = dataAvailable < frameAvailable ? dataAvailable : frameAvailable;
    const uint32_t largest = dataAvailable < frameAvailable ? frameAvailable : dataAvailable;
    const bool clockMismatch = largest - available >= kRingSize / 2;
    const bool requested = atomic_cas(&rearmRequested, 1, 0);
    if (!dataOk || !frameOk || spiOverrun || clockMismatch || requested) {
      LL_SPI_Disable(SPI1);
      LL_SPI_Disable(SPI2);
      LL_DMA_DisableChannel(GPDMA1, dataLane.channelId);
      LL_DMA_DisableChannel(GPDMA1, frameLane.channelId);
      k_mutex_lock(&statisticsLock, K_FOREVER);
      captureFault = !dataOk || !frameOk ? CaptureFault::Dma :
                     spiOverrun ? CaptureFault::Spi :
                     clockMismatch ? CaptureFault::ClockMismatch : CaptureFault::Rearm;
      lastCaptureFault = captureFault;
      captureReady = false;
      faultSpi1 = spi1Status;
      faultSpi2 = spi2Status;
      dataBase += dataLane.produced;
      frameBase += frameLane.produced;
      capturedData = dataBase;
      capturedFrame = frameBase;
      receiver.restartAlignment();
      receiver.statistics.dmaErrors += dmaErrors;
      if (captureFault != CaptureFault::Rearm) ++receiver.statistics.overruns;
      k_mutex_unlock(&statisticsLock);
      consumed = 0;
      batches = 0;
      k_sleep(K_MSEC(2));
      continue;
    }
    if (largest >= kRingSize - 256 && available > 256) {
      // CPU fell behind, but the DMA lanes still have matching byte
      // positions. Drop the stale backlog together and find the next frame.
      const uint32_t skip = available - 256;
      consumed += skip;
      k_mutex_lock(&statisticsLock, K_FOREVER);
      skippedGroups += skip;
      receiver.skipToFrameBoundary();
      k_mutex_unlock(&statisticsLock);
      continue;
    }
    if (!available) {
      k_mutex_lock(&statisticsLock, K_FOREVER);
      capturedData = dataBase + dataLane.produced;
      capturedFrame = frameBase + frameLane.produced;
      k_mutex_unlock(&statisticsLock);
      k_sleep(K_USEC(100));
      continue;
    }
    const uint32_t count = available < 128 ? available : 128;
    __DMB();
    k_mutex_lock(&statisticsLock, K_FOREVER);
    capturedData = dataBase + dataLane.produced;
    capturedFrame = frameBase + frameLane.produced;
    for (uint32_t i = 0; i < count;) {
      const uint32_t index = (consumed + i) & kRingMask;
      const uint8_t frame = frameLane.ring[index];
      if (!frame && receiver.betweenFrames()) {
        // Only the last inactive byte can supply bits for the next
        // frame's alignment window.
        if (!(index & 3) && count - i >= 4 &&
            !(frameLane.ring[index + 1] | frameLane.ring[index + 2] |
              frameLane.ring[index + 3])) {
          receiver.idleData(dataLane.ring[index + 3]);
          i += 4;
        } else {
          receiver.idleData(dataLane.ring[index]);
          ++i;
        }
      } else {
        receiver.add(dataLane.ring[index], frame);
        ++i;
      }
    }
    const uint32_t tailStart = count > kRawTailSize ? count - kRawTailSize : 0;
    receiver.statistics.receivedBytes += tailStart;
    for (uint32_t i = tailStart; i < count; ++i) {
      receiver.statistics.recordReceived(dataLane.ring[(consumed + i) & kRingMask]);
    }
    consumed += count;
    k_mutex_unlock(&statisticsLock);
    if (++batches == 32) {
      batches = 0;
      k_sleep(K_USEC(100));
    }
  }
}

bool clearSpiMatrixQueue() {
  k_mutex_lock(&statisticsLock, K_FOREVER);
  receiver.displayQueue.clear();
  ++displayClears;
  k_mutex_unlock(&statisticsLock);
  return true;
}

bool rearmSpiMatrixCapture() {
  atomic_set(&rearmRequested, 1);
  return true;
}

String spiMatrixStats() {
  k_mutex_lock(&statisticsLock, K_FOREVER);
  const FrameStatistics stats = receiver.statistics;
  const bool synchronized = receiver.synchronized;
  const uint32_t dataCapture = capturedData;
  const uint32_t frameCapture = capturedFrame;
  const uint64_t highGroups = receiver.frameHighGroups;
  const uint32_t skipped = skippedGroups;
  const uint32_t spi1Status = faultSpi1;
  const uint32_t spi2Status = faultSpi2;
  const uint64_t badGap = receiver.badGap;
  const uint64_t alignmentWaits = receiver.alignmentWaits;
  const unsigned candidates = receiver.candidates;
  const unsigned frameMask = receiver.lastFrameMask;
  const unsigned fault = static_cast<unsigned>(captureFault);
  const unsigned lastFault = static_cast<unsigned>(lastCaptureFault);
  const bool ready = captureReady;
  const uint32_t restarts = captureRestarts;
  const uint32_t updates = matrixUpdates;
  const uint32_t clears = displayClears;
  const unsigned queued = receiver.displayQueue.size();
  const uint64_t dropped = receiver.displayQueue.dropped();
  const uint32_t scrollInterval = matrixText.lastInterval();
  k_mutex_unlock(&statisticsLock);

  constexpr char digits[] = "0123456789abcdef";
  char lastHex[kMaxPayload * 2 + 1] = {};
  for (size_t index = 0; index < stats.latestLength; ++index) {
    lastHex[index * 2] = digits[stats.latest[index] >> 4];
    lastHex[index * 2 + 1] = digits[stats.latest[index] & 0x0f];
  }
  char rawTailHex[kRawTailSize * 2 + 1] = {};
  const size_t tailStart =
      (stats.rawTailHead + kRawTailSize - stats.rawTailLength) % kRawTailSize;
  for (size_t index = 0; index < stats.rawTailLength; ++index) {
    const uint8_t value = stats.rawTail[(tailStart + index) % kRawTailSize];
    rawTailHex[index * 2] = digits[value >> 4];
    rawTailHex[index * 2 + 1] = digits[value & 0x0f];
  }

  char report[768];
  snprintf(report, sizeof(report),
           "{\"uptime_ms\":%lu,\"frames\":%llu,\"bytes\":%llu,\"rx_bytes\":%llu,"
           "\"bad_length\":%llu,\"bad_done\":%llu,\"overruns\":%llu,"
           "\"protocol\":\"frame-falling\",\"dma_errors\":%llu,\"dma_ready\":%u,\"capture_fault\":%u,"
           "\"capture_restarts\":%lu,\"last_capture_fault\":%u,"
           "\"data_lane_bytes\":%lu,\"frame_lane_bytes\":%lu,\"frame_high_groups\":%llu,"
           "\"skipped_groups\":%lu,\"fault_spi1\":%lu,\"fault_spi2\":%lu,"
           "\"bad_gap\":%llu,\"frame_mask\":%u,\"alignment_waits\":%llu,\"alignment_candidates\":%u,"
           "\"synchronized\":%u,\"matrix_updates\":%lu,"
           "\"display_queued\":%u,\"display_dropped\":%llu,\"scroll_ms\":%lu,"
           "\"display_clears\":%lu,\"last_hex\":\"%s\",\"raw_tail_hex\":\"%s\"}",
           static_cast<unsigned long>(millis()),
           static_cast<unsigned long long>(stats.frames),
           static_cast<unsigned long long>(stats.bytes),
           static_cast<unsigned long long>(stats.receivedBytes),
           static_cast<unsigned long long>(stats.badLength),
           static_cast<unsigned long long>(stats.badDone),
           static_cast<unsigned long long>(stats.overruns),
           static_cast<unsigned long long>(stats.dmaErrors),
           ready ? 1U : 0U, fault, static_cast<unsigned long>(restarts), lastFault,
           static_cast<unsigned long>(dataCapture), static_cast<unsigned long>(frameCapture),
           static_cast<unsigned long long>(highGroups), static_cast<unsigned long>(skipped),
           static_cast<unsigned long>(spi1Status), static_cast<unsigned long>(spi2Status),
           static_cast<unsigned long long>(badGap), frameMask,
           static_cast<unsigned long long>(alignmentWaits), candidates,
           synchronized ? 1U : 0U,
           static_cast<unsigned long>(updates), queued,
           static_cast<unsigned long long>(dropped),
           static_cast<unsigned long>(scrollInterval),
           static_cast<unsigned long>(clears), lastHex, rawTailHex);
  return String(report);
}

void setup() {
  k_mutex_init(&statisticsLock);
  matrix.begin();
  matrix.setGrayscaleBits(1);
  matrix.draw(pixels);
  startSpiReceiver();
  k_thread_create(&spiReceiverThread, spiReceiverStack,
                  K_THREAD_STACK_SIZEOF(spiReceiverStack), spiReceiver,
                  nullptr, nullptr, nullptr, 6, 0, K_NO_WAIT);
  k_thread_name_set(&spiReceiverThread, "spi-rx");
  if (Bridge.begin()) {
    Bridge.provide("spi_matrix_stats", spiMatrixStats);
    Bridge.provide("spi_matrix_clear", clearSpiMatrixQueue);
    Bridge.provide("spi_matrix_rearm", rearmSpiMatrixCapture);
  }
}

void loop() {
  k_mutex_lock(&statisticsLock, K_FOREVER);
  const bool redraw = matrixText.advance(receiver.displayQueue, millis(), pixels);
  k_mutex_unlock(&statisticsLock);

  if (redraw) {
    matrix.draw(pixels);
    k_mutex_lock(&statisticsLock, K_FOREVER);
    ++matrixUpdates;
    k_mutex_unlock(&statisticsLock);
  }
  // The matrix advances at most once per 15 ms. Yield the idle loop
  // so it does not continuously contend with the DMA reader for the lock.
  k_sleep(K_MSEC(1));
}
