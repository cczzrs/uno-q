#include <Arduino_LED_Matrix.h>
#include <Arduino_RouterBridge.h>
#include <stdio.h>
#include <stm32u5xx_ll_bus.h>
#include <stm32u5xx_ll_dma.h>
#include <stm32u5xx_ll_gpio.h>
#include <stm32u5xx_ll_rcc.h>
#include <stm32u5xx_ll_spi.h>
#include <zephyr/kernel.h>

#pragma GCC optimize("O2")

#include "TextDisplay.h"

// Gated clk_out (50 MHz, idle low) on D13/PB13, sdo on D11/PB15. The sender
// (JK fpga/rom-2wire) changes sdo after the rising edge, so SPI2 samples on the
// falling edge (CPOL=0, CPHA=1). Bytes are MSB first with no boundaries.
// Byte alignment comes only from counting clock pulses: SPI2 must be running
// before the FPGA sends its first pulse, and it is never realigned on its own.
constexpr uint32_t kRingSize = 32768;          // 5.2 ms at 50 Mbit/s
constexpr uint32_t kRingMask = kRingSize - 1;
constexpr uint32_t kSpi2RxDmaRequest = 8;      // GPDMA1_REQUEST_SPI2_RX on STM32U585
constexpr uint32_t kDmaLinkUpdates = DMA_CLLR_UT1 | DMA_CLLR_UT2 |
                                     DMA_CLLR_UB1 | DMA_CLLR_USA |
                                     DMA_CLLR_UDA | DMA_CLLR_ULL;
constexpr size_t kTailSize = 32;
constexpr size_t kRecentSize = 256;           // last bytes kept for spi_text_recent
constexpr uint32_t kPollGapCycles = 4 * 160000;  // 4 ms at 160 MHz; one ring lap takes 5.2 ms
// Above the Bridge update thread and loop() (both priority 5, RouterBridge
// bridge.h and the board's CONFIG_MAIN_THREAD_PRIORITY), so an RPC reply
// cannot hold the receiver off for a whole ring lap.
constexpr int kReceiverPriority = 4;
constexpr uint32_t kQuietCycles = 160000;  // 1 ms at 160 MHz: the FPGA has stopped on a byte boundary
constexpr uint64_t kPeriod = 1618;             // bytes in one forward pass of the 595 entries

alignas(32) volatile uint8_t receiveRing[kRingSize] = {};
alignas(32) uint32_t spiRxNode[8] = {};
DMA_Channel_TypeDef *spiDmaChannel = nullptr;
uint8_t spiDmaChannelId = 0xff;
bool spiDmaReady = false;

struct Statistics {
  uint64_t rxBytes = 0;      // ASCII bytes accepted
  uint64_t skipped = 0;      // bytes discarded after a misalignment was seen
  uint64_t overruns = 0;     // SPI2 FIFO overruns: whole bytes lost, alignment kept
  uint64_t dmaErrors = 0;
  uint32_t misalignments = 0;
  uint16_t badBytes = 0;     // byte(s) that revealed the misalignment, 0xFFxx if after 0xFF
  uint32_t senderErrors = 0;
  uint8_t senderCause = 0;   // 0x80 overflow, 0x81 several lines
  // Diagnostics: the sender never sends 0x00, so a 0x00 hints at extra pulses.
  uint64_t nulBytes = 0;
  uint64_t firstNulAt = 0;   // rxBytes when the first 0x00 arrived
  uint64_t misalignAt = 0;   // rxBytes when the misalignment was seen
  uint8_t after[kTailSize] = {};   // first bytes after the one that revealed it
  uint8_t afterLength = 0;
  uint8_t raw[kTailSize] = {};     // last bytes of the stream, accepted or not
  uint8_t first[kTailSize] = {};   // first bytes accepted after start or clear
  uint8_t rawHead = 0;
  uint8_t rawLength = 0;           // bytes held in raw, up to kTailSize
  // Ring and content checks. Alignment is not affected by a ring overflow,
  // only the overwritten text is lost.
  uint64_t dmaBytes = 0;       // bytes written by DMA since start or clear
  uint64_t ringLost = 0;       // bytes overwritten before the thread read them
  uint32_t ringOverflows = 0;
  uint64_t periodChecked = 0;  // bytes compared with the byte kPeriod earlier
  uint64_t periodMismatch = 0;
  // CPU time (DWT cycles): inside consume(), and wall time seen by the thread.
  uint64_t consumeCycles = 0;
  uint64_t wallCycles = 0;
  uint32_t partialLost = 0;   // bytes lost when SPI2 was re-aligned at a clock pause
  uint32_t pollGaps = 0;      // polls more than 4 ms apart: a whole ring lap could be missed unseen
  uint64_t quietCycles = 0;   // consume() with interrupts locked, on sampled chunks
  uint64_t quietBytes = 0;
};

Arduino_LED_Matrix matrix;
MatrixText matrixText;
DisplayQueue displayQueue;
Statistics statistics;
bool misaligned = false;
uint64_t periodStart = 0;   // rxBytes where the current unbroken stretch began
bool pendingFF = false;       // 0xFF seen, the next byte must be 0x80 or 0x81
// Auto-align: the true byte boundary is bitShift bits into each received
// byte; bytes are re-packed in software, SPI2 itself is left alone.
uint8_t bitShift = 0;
uint8_t shiftCarry = 0;         // last raw byte, supplies the high bits of the next one
bool alignRequested = false;    // set by RPC, handled by the receiver thread
uint32_t autoAligns = 0;
uint8_t alignResult = 0;        // 0 none in effect, 1 aligned by software shift, 2 no candidate
uint8_t alignCandidates = 0;    // bit j set: shift j kept bit 7 at 0 in every sampled byte
uint8_t alignedBuf[4096];
// Last bytes of the stream (after the bit shift), for the screen's text box.
uint8_t recent[kRecentSize];
size_t recentHead = 0, recentLength = 0;
bool clearRequested = false;  // set by RPC, handled by the receiver thread
bool clearPixels = false;     // set by the receiver thread, handled by loop()
uint32_t matrixUpdates = 0;
struct k_mutex stateLock;
uint8_t pixels[kMatrixRows * kMatrixColumns] = {};

K_THREAD_STACK_DEFINE(spiReceiverStack, 2048);
struct k_thread spiReceiverThread;

DMA_Channel_TypeDef *dmaChannel(uint8_t index) {
  return reinterpret_cast<DMA_Channel_TypeDef *>(
      GPDMA1_BASE + 0x50 + static_cast<uint32_t>(index) * 0x80);
}

// One linked-list node pointing to itself: the ring refills forever. Also
// used to restart the channel after a DMA error; SPI2 keeps counting bits.
void armDma() {
  const uint32_t nodeAddress = reinterpret_cast<uint32_t>(spiRxNode);
  spiRxNode[0] = DMA_CTR1_DINC;
  spiRxNode[1] = kSpi2RxDmaRequest;
  spiRxNode[2] = kRingSize;
  spiRxNode[3] = reinterpret_cast<uint32_t>(&SPI2->RXDR);
  spiRxNode[4] = reinterpret_cast<uint32_t>(receiveRing);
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
  LL_DMA_SetLinkAllocatedPort(GPDMA1, spiDmaChannelId, LL_DMA_LINK_ALLOCATED_PORT0);
  LL_DMA_SetLinkedListBaseAddr(GPDMA1, spiDmaChannelId, nodeAddress & DMA_CLBAR_LBA);
  LL_DMA_ConfigLinkUpdate(GPDMA1, spiDmaChannelId, kDmaLinkUpdates,
                          nodeAddress & DMA_CLLR_LA);
  spiDmaChannel->CCR |= DMA_CCR_EN;
}

bool startSpiDma() {
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPDMA1);
  for (int index = 15; index >= 0; --index) {
    DMA_Channel_TypeDef *candidate = dmaChannel(index);
    if ((candidate->CCR & DMA_CCR_EN) == 0 &&
        (candidate->CSR & DMA_CSR_IDLEF) != 0) {
      spiDmaChannel = candidate;
      spiDmaChannelId = static_cast<uint8_t>(index);
      break;
    }
  }
  if (spiDmaChannel == nullptr) return false;
  armDma();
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

  LL_RCC_SetSPIClockSource(LL_RCC_SPI2_CLKSOURCE_SYSCLK);
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_SPI2);
  LL_APB1_GRP1_ForceReset(LL_APB1_GRP1_PERIPH_SPI2);
  LL_APB1_GRP1_ReleaseReset(LL_APB1_GRP1_PERIPH_SPI2);
  LL_SPI_SetMode(SPI2, LL_SPI_MODE_SLAVE);
  LL_SPI_SetTransferDirection(SPI2, LL_SPI_SIMPLEX_RX);
  LL_SPI_SetClockPolarity(SPI2, LL_SPI_POLARITY_LOW);
  LL_SPI_SetClockPhase(SPI2, LL_SPI_PHASE_2EDGE);
  LL_SPI_SetTransferBitOrder(SPI2, LL_SPI_MSB_FIRST);
  LL_SPI_SetDataWidth(SPI2, LL_SPI_DATAWIDTH_8BIT);
  LL_SPI_SetFIFOThreshold(SPI2, LL_SPI_FIFO_TH_01DATA);
  LL_SPI_SetTransferSize(SPI2, 0);
  LL_SPI_SetNSSMode(SPI2, LL_SPI_NSS_SOFT);
  LL_SPI_SetInternalSSLevel(SPI2, LL_SPI_SS_LEVEL_LOW);
  spiDmaReady = startSpiDma();
  if (spiDmaReady) LL_SPI_Enable(SPI2);
}

// Restart SPI2 so it counts pulses from zero, in the order RM0456 68.4.14
// requires: stop DMA, disable SPI, clear RXDMAEN; then RXDMAEN, DMA, SPE.
// GPDMA ignores EN=0: suspend the channel, then reset it (RM0456 17.8).
void restartSpi() {
  spiDmaChannel->CCR |= DMA_CCR_SUSP;
  for (int i = 0; i < 10000 && !(spiDmaChannel->CSR & DMA_CSR_SUSPF); ++i) {}
  spiDmaChannel->CCR = DMA_CCR_RESET;
  LL_SPI_Disable(SPI2);
  SPI2->CFG1 &= ~SPI_CFG1_RXDMAEN;
  SPI2->CFG1 |= SPI_CFG1_RXDMAEN;
  armDma();
  LL_SPI_Enable(SPI2);
}

uint32_t writeIndex() {
  return (kRingSize - (spiDmaChannel->CBR1 & DMA_CBR1_BNDT)) & kRingMask;
}

void noteMisaligned(uint16_t bytes) {
  misaligned = true;
  ++statistics.misalignments;
  statistics.misalignAt = statistics.rxBytes;
  statistics.badBytes = bytes;
}

// Called with stateLock held. data points into the DMA ring and is read
// only after the DMA write index was sampled.
void consume(uint32_t pos, size_t count) {
  const uint8_t *ring = const_cast<const uint8_t *>(receiveRing);
  const uint8_t *rawData = ring + pos;
  const uint8_t *data = rawData;
  if (bitShift) {
    // Four bytes per step: prev and the next four raw bytes form a 40-bit
    // big-endian value; shifting it right by 8 - j gives four aligned bytes.
    const unsigned j = bitShift;
    uint32_t prev = shiftCarry;
    size_t k = 0;
    for (; k + 4 <= count; k += 4) {
      uint32_t x;
      memcpy(&x, rawData + k, 4);
      x = __REV(x);
      const uint32_t out = __REV(static_cast<uint32_t>((static_cast<uint64_t>(prev) << 32 | x) >> (8 - j)));
      memcpy(alignedBuf + k, &out, 4);
      prev = x & 0xff;
    }
    for (; k < count; ++k) {
      const uint8_t b = rawData[k];
      alignedBuf[k] = static_cast<uint8_t>(prev << j | b >> (8 - j));
      prev = b;
    }
    shiftCarry = static_cast<uint8_t>(prev);
    data = alignedBuf;
  }
  Statistics &s = statistics;
  size_t i = 0;
  while (i < count) {
    if (misaligned) {
      s.skipped += count - i;
      while (s.afterLength < kTailSize && i < count) s.after[s.afterLength++] = data[i++];
      break;
    }
    if (pendingFF) {
      const uint8_t b = data[i++];
      pendingFF = false;
      if (b == 0x80 || b == 0x81) {
        ++s.senderErrors;
        s.senderCause = b;
      } else {
        noteMisaligned(0xFF00 | b);
      }
      continue;
    }
    // Run of ASCII bytes: the hot loop keeps its counters in registers.
    const size_t start = i;
    const uint64_t first = s.rxBytes;
    const uint64_t checkFrom = periodStart + kPeriod;
    uint64_t rx = first;
    uint32_t checked = 0, mismatch = 0, nul = 0;
    // The byte kPeriod earlier in the stream is still in the ring, which is
    // far larger than kPeriod. Four bytes per step while no top bit is set.
    for (;;) {
      if (i + 4 <= count) {
        uint32_t w;
        memcpy(&w, data + i, 4);
        const bool check = rx >= checkFrom;
        if (!(w & 0x80808080u) && (check || rx + 4 <= checkFrom)) {
          if (check) {
            const uint32_t q = (pos + i - kPeriod) & kRingMask;
            uint32_t h;
            if (q <= kRingSize - 4) {
              memcpy(&h, ring + q, 4);
            } else {
              h = ring[q] | ring[(q + 1) & kRingMask] << 8 |
                  ring[(q + 2) & kRingMask] << 16 | ring[(q + 3) & kRingMask] << 24;
            }
            uint32_t r = w;
            if (data != rawData) memcpy(&r, rawData + i, 4);
            checked += 4;
            if (h != r) for (int k = 0; k < 32; k += 8) mismatch += ((h ^ r) >> k) & 0xff ? 1 : 0;
          }
          if ((w - 0x01010101u) & ~w & 0x80808080u) {
            for (int k = 0; k < 32; k += 8) nul += !((w >> k) & 0xff);
          }
          i += 4;
          rx += 4;
          continue;
        }
      }
      if (i >= count) break;
      const uint8_t b = data[i];
      if (b & 0x80) break;
      if (rx >= checkFrom) {
        ++checked;
        mismatch += ring[(pos + i - kPeriod) & kRingMask] != rawData[i];
      }
      nul += !b;
      ++i;
      ++rx;
    }
    const size_t n = i - start;
    if (nul && !s.nulBytes) {
      for (size_t k = start; k < i; ++k) if (!data[k]) { s.firstNulAt = first + (k - start); break; }
    }
    for (uint64_t k = first; k < kTailSize && k < rx; ++k) s.first[k] = data[start + (k - first)];
    s.nulBytes += nul;
    s.periodChecked += checked;
    s.periodMismatch += mismatch;
    s.rxBytes = rx;
    displayQueue.append(data + start, n);
    if (i < count) {  // a byte with the top bit set
      const uint8_t b = data[i++];
      if (b == 0xFF) pendingFF = true;
      else noteMisaligned(b);
    }
  }
  // Last bytes of the stream, accepted or not.
  for (size_t k = count > kRecentSize ? count - kRecentSize : 0; k < count; ++k) {
    recent[recentHead] = data[k];
    recentHead = (recentHead + 1) % kRecentSize;
  }
  recentLength = recentLength + count < kRecentSize ? recentLength + count : kRecentSize;
  const size_t from = count > kTailSize ? count - kTailSize : 0;
  for (size_t k = from; k < count; ++k) {
    s.raw[s.rawHead] = data[k];   // after the bit shift, as the text is read
    s.rawHead = (s.rawHead + 1) % kTailSize;
    if (s.rawLength < kTailSize) ++s.rawLength;
  }
}

// Finds the bit offset of the byte boundary from the last raw bytes before
// `write`: every ASCII byte has bit 7 = 0, so the right offset j leaves bit
// (7 - j) of every received byte at 0. A candidate that would yield a 0x00
// byte is dropped, since the sender never sends 0x00 (rom-2wire README 2).
// Of the rest, the one with the most printable bytes (0x20-0x7e) wins.
// Returns false while fewer than 1024 bytes are available.
bool autoAlign(uint32_t write) {
  constexpr uint32_t kSample = 8192;
  const uint8_t *ring = const_cast<const uint8_t *>(receiveRing);
  const uint32_t n = statistics.dmaBytes < kSample ? statistics.dmaBytes : kSample;
  if (n < 1024) return false;
  const uint32_t start = (write - n) & kRingMask;
  uint8_t ones = 0;
  for (uint32_t k = 0; k < n; ++k) ones |= ring[(start + k) & kRingMask];
  alignCandidates = 0;
  int best = -1;
  uint32_t bestPrintable = 0;
  for (unsigned j = 0; j < 8; ++j) {
    if (ones & (0x80 >> j)) continue;
    alignCandidates |= 1u << j;
    uint32_t printable = 0;
    bool zero = false;
    for (uint32_t k = 0; k + 1 < n && !zero; ++k) {
      const uint8_t a = static_cast<uint8_t>(
          ring[(start + k) & kRingMask] << j | ring[(start + k + 1) & kRingMask] >> (8 - j));
      zero = a == 0;
      printable += a >= 0x20 && a <= 0x7e;
    }
    if (!zero && (best < 0 || printable > bestPrintable)) {
      best = j;
      bestPrintable = printable;
    }
  }
  ++autoAligns;
  if (best < 0) {
    alignResult = 2;
    return true;
  }
  alignResult = 1;
  bitShift = best;
  shiftCarry = ring[(write - 1) & kRingMask];
  misaligned = false;
  pendingFF = false;
  periodStart = statistics.rxBytes;
  statistics.afterLength = 0;
  return true;
}

void spiReceiver(void *, void *, void *) {
  uint32_t readIndex = 0;
  uint32_t lastWrite = 0;
  uint32_t lastProgress = DWT->CYCCNT;  // DWT cycle count at the last DMA progress
  uint32_t lastCycles = DWT->CYCCNT;
  uint32_t chunks = 0;
  uint64_t readTotal = 0;   // ring bytes consumed, same origin as dmaBytes
  constexpr uint32_t kChunk = 4096;   // bytes handled per lock

  for (;;) {
    if (!spiDmaReady) {
      k_sleep(K_MSEC(10));
      continue;
    }
    k_mutex_lock(&stateLock, K_FOREVER);
    const uint32_t nowCycles = DWT->CYCCNT;
    statistics.wallCycles += nowCycles - lastCycles;
    if (nowCycles - lastCycles > kPollGapCycles) ++statistics.pollGaps;
    lastCycles = nowCycles;
    // A clear drops everything received so far and all counters, at once.
    // SPI2 keeps counting and the bit shift is kept: the FPGA always stops
    // on a byte boundary, so alignment survives a reload; if not, auto-align.
    if (clearRequested) {
      const uint32_t write = writeIndex();
      lastWrite = write;
      readIndex = write;
      readTotal = 0;
      periodStart = 0;
      shiftCarry = receiveRing[(write - 1) & kRingMask];
      statistics = Statistics{};
      displayQueue.clear();
      displayQueue.resetDropped();
      misaligned = false;
      pendingFF = false;
      autoAligns = 0;
      recentLength = 0;
      clearRequested = false;
      clearPixels = true;
    }
    // Polled far more often than once per ring lap (5.2 ms), so one backward
    // step of the write index is exactly one lap.
    uint32_t write = writeIndex();
    if (write != lastWrite) lastProgress = DWT->CYCCNT;
    statistics.dmaBytes += (write - lastWrite) & kRingMask;
    lastWrite = write;
    // With a software bit shift, the last bitShift bits of every burst stay
    // in the SPI2 shift register until the next burst. The FPGA only stops on
    // a byte boundary, so once the clock has been quiet for 1 ms and all
    // bytes are read, restarting SPI2 aligns it in hardware. The byte whose
    // tail was in the shift register is lost once and counted.
    if (bitShift && write == readIndex && DWT->CYCCNT - lastProgress >= kQuietCycles) {
      restartSpi();
      write = readIndex = lastWrite = 0;
      bitShift = 0;
      alignResult = 0;   // now aligned in hardware, no longer by the software shift
      alignCandidates = 0;
      ++statistics.partialLost;
      periodStart = statistics.rxBytes;
    }
    if (statistics.dmaBytes - readTotal > kRingSize - kChunk) {
      const uint64_t lost = statistics.dmaBytes - readTotal;
      ++statistics.ringOverflows;
      statistics.ringLost += lost;
      readTotal = statistics.dmaBytes;
      readIndex = write;
      periodStart = statistics.rxBytes;
    }
    if (SPI2->SR & SPI_SR_OVR) {
      LL_SPI_ClearFlag_OVR(SPI2);
      ++statistics.overruns;
    }
    if (alignRequested && autoAlign(write)) {
      alignRequested = false;
      readIndex = write;
      readTotal = statistics.dmaBytes;
    }
    const uint32_t available = (write - readIndex) & kRingMask;
    if (available) {
      // Contiguous piece of the ring, up to the wrap point.
      uint32_t count = available < kChunk ? available : kChunk;
      if (count > kRingSize - readIndex) count = kRingSize - readIndex;
      // Every 32nd chunk: at most 512 bytes with interrupts locked, to tell
      // interrupt load apart from the loop's own cost.
      const bool sample = (++chunks & 31) == 0;
      if (sample && count > 512) count = 512;
      const unsigned key = sample ? irq_lock() : 0;
      const uint32_t c0 = DWT->CYCCNT;
      consume(readIndex, count);
      const uint32_t spent = DWT->CYCCNT - c0;
      if (sample) {
        irq_unlock(key);
        statistics.quietCycles += spent;
        statistics.quietBytes += count;
      }
      statistics.consumeCycles += spent;
      readIndex = (readIndex + count) & kRingMask;
      readTotal += count;
      k_mutex_unlock(&stateLock);
      // Keep going only while a backlog remains; once caught up, sleep so
      // the Bridge thread and loop() get the CPU.
      if (available > kChunk) continue;
      k_usleep(100);
      continue;
    }

    const uint32_t dmaErrors = spiDmaChannel->CSR &
        (DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF | DMA_CSR_TOF);
    if (dmaErrors) {
      ++statistics.dmaErrors;
      armDma();
      readIndex = 0;
      lastWrite = 0;
      readTotal = statistics.dmaBytes;
      periodStart = statistics.rxBytes;
    }
    k_mutex_unlock(&stateLock);
    k_usleep(100);  // let lower-priority threads run; 100 us is about 625 bytes
  }
}

bool clearMatrixQueue() {
  k_mutex_lock(&stateLock, K_FOREVER);
  clearRequested = true;
  k_mutex_unlock(&stateLock);
  return true;
}

bool requestAlign() {
  k_mutex_lock(&stateLock, K_FOREVER);
  alignRequested = true;
  k_mutex_unlock(&stateLock);
  return true;
}

// Hex of the last n bytes received (after the bit shift), oldest first, at
// most kRecentSize. Fewer while less has arrived since start or clear.
String recentText(int n) {
  static char hex[kRecentSize * 2 + 1];
  constexpr char digits[] = "0123456789abcdef";
  k_mutex_lock(&stateLock, K_FOREVER);
  size_t count = n < 0 ? 0 : static_cast<size_t>(n);
  if (count > recentLength) count = recentLength;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t v = recent[(recentHead + kRecentSize - count + i) % kRecentSize];
    hex[2 * i] = digits[v >> 4];
    hex[2 * i + 1] = digits[v & 15];
  }
  k_mutex_unlock(&stateLock);
  hex[2 * count] = 0;
  return String(hex);
}

String matrixStats() {
  k_mutex_lock(&stateLock, K_FOREVER);
  const Statistics s = statistics;
  const uint32_t uptime = millis();  // taken with the counters, so rates are exact
  const bool isMisaligned = misaligned;
  const bool waiting = clearRequested;
  const uint8_t shift = bitShift, result = alignResult, candidates = alignCandidates;
  const bool alignWaiting = alignRequested;
  const uint32_t aligns = autoAligns;
  const uint32_t updates = matrixUpdates;
  const unsigned queued = displayQueue.size();
  const uint64_t dropped = displayQueue.dropped();
  const uint32_t scroll = matrixText.lastInterval();
  k_mutex_unlock(&stateLock);

  constexpr char digits[] = "0123456789abcdef";
  char after[kTailSize * 2 + 1] = {};
  for (size_t i = 0; i < s.afterLength; ++i) {
    after[2 * i] = digits[s.after[i] >> 4];
    after[2 * i + 1] = digits[s.after[i] & 15];
  }
  char raw[kTailSize * 2 + 1] = {};
  for (size_t i = 0; i < s.rawLength; ++i) {
    const uint8_t v = s.raw[(s.rawHead + kTailSize - s.rawLength + i) % kTailSize];
    raw[2 * i] = digits[v >> 4];
    raw[2 * i + 1] = digits[v & 15];
  }
  char first[kTailSize * 2 + 1] = {};
  for (size_t i = 0; i < kTailSize && i < s.rxBytes; ++i) {
    first[2 * i] = digits[s.first[i] >> 4];
    first[2 * i + 1] = digits[s.first[i] & 15];
  }
  char report[1400];
  snprintf(report, sizeof(report),
    "{\"protocol\":\"spi-text\",\"uptime_ms\":%lu,\"rx_bytes\":%llu,\"skipped\":%llu,"
    "\"misaligned\":%u,\"clear_waiting\":%u,\"bit_shift\":%u,\"align_waiting\":%u,"
    "\"align_result\":%u,\"align_candidates\":%u,\"auto_aligns\":%lu,\"misalignments\":%lu,\"bad_bytes\":%u,"
    "\"sender_errors\":%lu,\"sender_cause\":%u,\"overruns\":%llu,\"dma_errors\":%llu,"
    "\"dma_ready\":%u,\"spi_sr\":%lu,\"matrix_updates\":%lu,\"display_queued\":%u,"
    "\"display_dropped\":%llu,\"scroll_ms\":%lu,\"dma_bytes\":%llu,\"ring_overflows\":%lu,\"ring_lost\":%llu,"
    "\"quiet_cycles\":%llu,\"quiet_bytes\":%llu,\"consume_cycles\":%llu,\"poll_gaps\":%lu,\"partial_lost\":%lu,\"wall_cycles\":%llu,\"period_checked\":%llu,\"period_mismatch\":%llu,\"tail_hex\":\"%s\","
    "\"nul_bytes\":%llu,\"first_nul_at\":%llu,\"misalign_at\":%llu,"
    "\"after_hex\":\"%s\",\"raw_hex\":\"%s\",\"first_hex\":\"%s\","
    "\"spi_cr1\":%lu,\"spi_cfg1\":%lu,\"dma_csr\":%lu,\"dma_ccr\":%lu,\"dma_left\":%lu}",
    (unsigned long)uptime, (unsigned long long)s.rxBytes, (unsigned long long)s.skipped,
    isMisaligned ? 1U : 0U, waiting ? 1U : 0U, shift, alignWaiting ? 1U : 0U,
    result, candidates, (unsigned long)aligns, (unsigned long)s.misalignments, s.badBytes,
    (unsigned long)s.senderErrors, s.senderCause, (unsigned long long)s.overruns,
    (unsigned long long)s.dmaErrors, spiDmaReady ? 1U : 0U, (unsigned long)SPI2->SR,
    (unsigned long)updates, queued, (unsigned long long)dropped, (unsigned long)scroll,
    (unsigned long long)s.dmaBytes, (unsigned long)s.ringOverflows, (unsigned long long)s.ringLost,
    (unsigned long long)s.quietCycles, (unsigned long long)s.quietBytes, (unsigned long long)s.consumeCycles, (unsigned long)s.pollGaps, (unsigned long)s.partialLost, (unsigned long long)s.wallCycles, (unsigned long long)s.periodChecked, (unsigned long long)s.periodMismatch, raw,
    (unsigned long long)s.nulBytes, (unsigned long long)s.firstNulAt,
    (unsigned long long)s.misalignAt, after, raw, first,
    (unsigned long)SPI2->CR1, (unsigned long)SPI2->CFG1, (unsigned long)spiDmaChannel->CSR,
    (unsigned long)spiDmaChannel->CCR, (unsigned long)(spiDmaChannel->CBR1 & DMA_CBR1_BNDT));
  return String(report);
}

void setup() {
  k_mutex_init(&stateLock);
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
  // Start counting clock pulses first, before anything slow.
  startSpiReceiver();
  k_thread_create(&spiReceiverThread, spiReceiverStack,
                  K_THREAD_STACK_SIZEOF(spiReceiverStack), spiReceiver,
                  nullptr, nullptr, nullptr, kReceiverPriority, 0, K_NO_WAIT);
  k_thread_name_set(&spiReceiverThread, "spi-text");
  matrix.begin();
  matrix.setGrayscaleBits(1);
  matrix.draw(pixels);
  // Same RPC names as the earlier examples, so the POWER key service and
  // ADB monitor setup keep working.
  if (Bridge.begin()) {
    Bridge.provide("spi_matrix_stats", matrixStats);
    Bridge.provide("spi_matrix_clear", clearMatrixQueue);
    Bridge.provide("spi_text_align", requestAlign);
    Bridge.provide("spi_text_recent", recentText);
  }
}

void loop() {
  k_mutex_lock(&stateLock, K_FOREVER);
  const bool cleared = clearPixels;
  if (cleared) {
    clearPixels = false;
    memset(pixels, 0, sizeof(pixels));
    matrixText.clear();
  }
  const bool redraw = cleared || matrixText.advance(displayQueue, millis(), pixels);
  if (redraw && !cleared) ++matrixUpdates;
  k_mutex_unlock(&stateLock);
  if (redraw) matrix.draw(pixels);
  else k_msleep(1);  // scrolling steps are at least 15 ms apart
}
