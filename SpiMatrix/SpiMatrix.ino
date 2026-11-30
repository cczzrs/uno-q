#include <Arduino_LED_Matrix.h>
#include <Arduino_RouterBridge.h>
#include <stdio.h>
#include <stm32u5xx_ll_bus.h>
#include <stm32u5xx_ll_dma.h>
#include <stm32u5xx_ll_gpio.h>
#include <stm32u5xx_ll_rcc.h>
#include <stm32u5xx_ll_spi.h>
#include <zephyr/kernel.h>

#include "FrameDisplay.h"

Arduino_LED_Matrix matrix;
MatrixText matrixText;
FrameReceiver receiver;
struct k_mutex statisticsLock;
uint8_t pixels[kMatrixRows * kMatrixColumns] = {};
uint32_t matrixUpdates = 0;
uint32_t displayClears = 0;

// GPDMA transfers bytes directly from SPI2_RXDR, so the CPU never has to
// service the 25 MHz clock edge by edge. The ring holds about 5.2 ms of data
// even if the sender streams at the full 25 Mbit/s continuously.
constexpr uint16_t kReceiveRingSize = 16384;
constexpr uint32_t kSpi2RxDmaRequest = 8;  // GPDMA1_REQUEST_SPI2_RX on STM32U585
constexpr uint32_t kDmaLinkUpdates = DMA_CLLR_UT1 | DMA_CLLR_UT2 |
                                     DMA_CLLR_UB1 | DMA_CLLR_USA |
                                     DMA_CLLR_UDA | DMA_CLLR_ULL;
alignas(32) volatile uint8_t receiveRing[kReceiveRingSize] = {};
alignas(32) uint32_t spiRxNode[8] = {};
DMA_Channel_TypeDef *spiDmaChannel = nullptr;
uint8_t spiDmaChannelId = 0xff;
bool spiDmaReady = false;

K_THREAD_STACK_DEFINE(spiReceiverStack, 2048);
struct k_thread spiReceiverThread;

DMA_Channel_TypeDef *dmaChannel(uint8_t index) {
  return reinterpret_cast<DMA_Channel_TypeDef *>(
      GPDMA1_BASE + 0x50 + static_cast<uint32_t>(index) * 0x80);
}

bool startSpiDma() {
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPDMA1);

  // Pick an idle channel rather than taking a channel that another core
  // service has already enabled.
  for (int index = 15; index >= 0; --index) {
    DMA_Channel_TypeDef *candidate = dmaChannel(index);
    if ((candidate->CCR & DMA_CCR_EN) == 0 &&
        (candidate->CSR & DMA_CSR_IDLEF) != 0) {
      spiDmaChannel = candidate;
      spiDmaChannelId = static_cast<uint8_t>(index);
      break;
    }
  }
  if (spiDmaChannel == nullptr) {
    return false;
  }

  const uint32_t nodeAddress = reinterpret_cast<uint32_t>(spiRxNode);
  const uint32_t bufferAddress = reinterpret_cast<uint32_t>(receiveRing);

  // One GPDMA linear node points back to itself. Each completed block reloads
  // the same RXDR source and the next ring-buffer destination position.
  spiRxNode[0] = DMA_CTR1_DINC;  // byte source and destination, fixed RXDR source
  spiRxNode[1] = kSpi2RxDmaRequest;  // peripheral-to-memory, single-burst request
  spiRxNode[2] = kReceiveRingSize;
  spiRxNode[3] = reinterpret_cast<uint32_t>(&SPI2->RXDR);
  spiRxNode[4] = bufferAddress;
  spiRxNode[5] = (nodeAddress & DMA_CLLR_LA) | kDmaLinkUpdates;

  spiDmaChannel->CCR = 0;
  spiDmaChannel->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF | DMA_CFCR_DTEF |
                        DMA_CFCR_ULEF | DMA_CFCR_USEF | DMA_CFCR_SUSPF |
                        DMA_CFCR_TOF;
  spiDmaChannel->CTR1 = 0;
  spiDmaChannel->CTR2 = 0;
  spiDmaChannel->CBR1 = 0;
  spiDmaChannel->CSAR = 0;
  spiDmaChannel->CDAR = 0;
  spiDmaChannel->CLBAR = 0;
  spiDmaChannel->CLLR = 0;

  LL_DMA_SetChannelPriorityLevel(GPDMA1, spiDmaChannelId, LL_DMA_HIGH_PRIORITY);
  LL_DMA_SetLinkStepMode(GPDMA1, spiDmaChannelId, LL_DMA_LSM_FULL_EXECUTION);
  LL_DMA_SetLinkAllocatedPort(GPDMA1, spiDmaChannelId,
                              LL_DMA_LINK_ALLOCATED_PORT0);
  LL_DMA_SetLinkedListBaseAddr(GPDMA1, spiDmaChannelId,
                               nodeAddress & DMA_CLBAR_LBA);
  LL_DMA_ConfigLinkUpdate(GPDMA1, spiDmaChannelId, kDmaLinkUpdates,
                          nodeAddress & DMA_CLLR_LA);

  // Arm DMA before enabling SPI requests; incoming clocks then go straight
  // from the SPI FIFO to SRAM without software polling.
  spiDmaChannel->CCR |= DMA_CCR_EN;
  SPI2->CFG1 |= SPI_CFG1_RXDMAEN;
  return true;
}

void startSpiReceiver() {
  constexpr uint32_t clockPin = LL_GPIO_PIN_13;  // Arduino D13 / PB13
  constexpr uint32_t dataPin = LL_GPIO_PIN_15;   // Arduino D11 / PB15
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_GPIOB);
  LL_GPIO_SetAFPin_8_15(GPIOB, clockPin, LL_GPIO_AF_5);
  LL_GPIO_SetAFPin_8_15(GPIOB, dataPin, LL_GPIO_AF_5);
  LL_GPIO_SetPinPull(GPIOB, clockPin, LL_GPIO_PULL_DOWN);
  LL_GPIO_SetPinPull(GPIOB, dataPin, LL_GPIO_PULL_DOWN);
  LL_GPIO_SetPinMode(GPIOB, clockPin, LL_GPIO_MODE_ALTERNATE);
  LL_GPIO_SetPinMode(GPIOB, dataPin, LL_GPIO_MODE_ALTERNATE);

  // SPI2 is dedicated to this receiver. D10/NSS and D12/MISO stay unused.
  LL_RCC_SetSPIClockSource(LL_RCC_SPI2_CLKSOURCE_SYSCLK);
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_SPI2);
  LL_APB1_GRP1_ForceReset(LL_APB1_GRP1_PERIPH_SPI2);
  LL_APB1_GRP1_ReleaseReset(LL_APB1_GRP1_PERIPH_SPI2);
  LL_SPI_SetMode(SPI2, LL_SPI_MODE_SLAVE);
  LL_SPI_SetTransferDirection(SPI2, LL_SPI_SIMPLEX_RX);
  LL_SPI_SetClockPolarity(SPI2, LL_SPI_POLARITY_LOW);
  LL_SPI_SetClockPhase(SPI2, LL_SPI_PHASE_1EDGE);
  LL_SPI_SetTransferBitOrder(SPI2, LL_SPI_MSB_FIRST);
  LL_SPI_SetDataWidth(SPI2, LL_SPI_DATAWIDTH_8BIT);
  LL_SPI_SetFIFOThreshold(SPI2, LL_SPI_FIFO_TH_01DATA);
  LL_SPI_SetTransferSize(SPI2, 0);  // Continuous reception
  LL_SPI_SetNSSMode(SPI2, LL_SPI_NSS_SOFT);
  LL_SPI_SetInternalSSLevel(SPI2, LL_SPI_SS_LEVEL_LOW);

  spiDmaReady = startSpiDma();
  if (spiDmaReady) {
    LL_SPI_Enable(SPI2);
  }
}

void spiReceiver(void *, void *, void *) {
  uint16_t readIndex = 0;
  uint8_t batch[256];
  constexpr uint32_t kRingMask = kReceiveRingSize - 1;

  for (;;) {
    if (!spiDmaReady || spiDmaChannel == nullptr) {
      k_sleep(K_MSEC(10));
      continue;
    }

    const uint32_t remaining = spiDmaChannel->CBR1 & DMA_CBR1_BNDT;
    const uint16_t writeIndex =
        static_cast<uint16_t>((kReceiveRingSize - remaining) & kRingMask);
    const uint16_t available =
        static_cast<uint16_t>((writeIndex - readIndex) & kRingMask);

    if (available != 0) {
      const size_t count = available < sizeof(batch) ? available : sizeof(batch);
      for (size_t index = 0; index < count; ++index) {
        batch[index] = receiveRing[(readIndex + index) & kRingMask];
      }
      readIndex = (readIndex + count) & kRingMask;

      k_mutex_lock(&statisticsLock, K_FOREVER);
      for (size_t index = 0; index < count; ++index) {
        receiver.add(batch[index]);
      }
      k_mutex_unlock(&statisticsLock);
      continue;
    }

    const uint32_t dmaErrors = spiDmaChannel->CSR &
        (DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF | DMA_CSR_TOF);
    if (dmaErrors != 0) {
      spiDmaChannel->CFCR = dmaErrors;
      k_mutex_lock(&statisticsLock, K_FOREVER);
      ++receiver.statistics.dmaErrors;
      receiver.overrun();
      k_mutex_unlock(&statisticsLock);
    }

    if (SPI2->SR & SPI_SR_OVR) {
      LL_SPI_ClearFlag_OVR(SPI2);
      k_mutex_lock(&statisticsLock, K_FOREVER);
      receiver.overrun();
      k_mutex_unlock(&statisticsLock);
    }
    k_busy_wait(50);
  }
}

bool clearSpiMatrixQueue() {
  k_mutex_lock(&statisticsLock, K_FOREVER);
  receiver.displayQueue.clear();
  ++displayClears;
  k_mutex_unlock(&statisticsLock);
  return true;
}

String spiMatrixStats() {
  k_mutex_lock(&statisticsLock, K_FOREVER);
  const FrameStatistics stats = receiver.statistics;
  const bool synchronized = receiver.synchronized;
  const uint64_t resyncs = receiver.resyncs;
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

  const uint32_t dmaCsr = spiDmaChannel == nullptr ? 0 : spiDmaChannel->CSR;
  const uint32_t dmaRemaining =
      spiDmaChannel == nullptr ? 0 : spiDmaChannel->CBR1 & DMA_CBR1_BNDT;
  char report[640];
  snprintf(report, sizeof(report),
           "{\"uptime_ms\":%lu,\"frames\":%llu,\"bytes\":%llu,\"rx_bytes\":%llu,"
           "\"bad_length\":%llu,\"bad_done\":%llu,\"overruns\":%llu,"
           "\"dma_errors\":%llu,\"dma_ready\":%u,\"dma_channel\":%u,"
           "\"dma_csr\":%lu,\"dma_remaining\":%lu,\"spi_sr\":%lu,"
           "\"synchronized\":%u,\"resyncs\":%llu,\"matrix_updates\":%lu,"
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
           spiDmaReady ? 1U : 0U, spiDmaChannelId,
           static_cast<unsigned long>(dmaCsr),
           static_cast<unsigned long>(dmaRemaining),
           static_cast<unsigned long>(SPI2->SR), synchronized ? 1U : 0U,
           static_cast<unsigned long long>(resyncs),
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
}
