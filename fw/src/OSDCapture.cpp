#include "OSDCapture.hpp"
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/logging/log.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_dmamux.h>
#include <stm32_ll_gpio.h>
#include <stm32_ll_rcc.h>
#include <algorithm>
#include <cmath>
#include "AGCManager.hpp"
#include "USBManager.hpp"

LOG_MODULE_REGISTER(osd_capture, LOG_LEVEL_INF);

namespace nexrx {

namespace {

constexpr uint32_t bitsPerSlot = 32u;
constexpr uint32_t targetSaiClkHz = OSDCapture::sampleRateHz * OSDCapture::tdmSlotsPerSample * bitsPerSlot; // 12,288,000 Hz

constexpr uint32_t hseClockHz = DT_PROP(DT_NODELABEL(clk_hse), clock_frequency);
constexpr uint32_t targetPll3RefHz = 2000000u;
constexpr uint32_t pll3M = hseClockHz / targetPll3RefHz;
constexpr uint32_t pll3RefHz = hseClockHz / pll3M;
constexpr uint32_t pll3RgeBits =
  (pll3RefHz < 2000000u) ? 0u :
  (pll3RefHz < 4000000u) ? RCC_PLLCFGR_PLL3RGE_0 :
  (pll3RefHz < 8000000u) ? RCC_PLLCFGR_PLL3RGE_1 :
                           (RCC_PLLCFGR_PLL3RGE_0 | RCC_PLLCFGR_PLL3RGE_1);
constexpr uint32_t pll3P = 40u;
constexpr uint64_t targetPll3VcoHz = static_cast<uint64_t>(targetSaiClkHz) * pll3P;
constexpr uint32_t pll3N = static_cast<uint32_t>(targetPll3VcoHz / pll3RefHz);
constexpr uint32_t pll3FracN = static_cast<uint32_t>(
  (((targetPll3VcoHz % pll3RefHz) * 8192uLL) + (pll3RefHz / 2uLL)) / pll3RefHz
);

constexpr float piValF = 3.14159265358979323846f;
constexpr float invSqrt2F = 0.70710678118654752440f;       // 1 / sqrt(2)
constexpr float fourPhaseGainNormF = 1.41421356237309504880f; // +3 dB
constexpr int32_t adc24Min = -8388608;
constexpr int32_t adc24Max = 8388607;
constexpr float adc24MinF = static_cast<float>(adc24Min);
constexpr float adc24MaxF = static_cast<float>(adc24Max);
constexpr int32_t adcClipThreshold = 8380000;

int32_t roundClamp24(float val) {
  float clamped = std::clamp(val, adc24MinF, adc24MaxF);
  return static_cast<int32_t>(clamped + ((clamped >= 0.0f) ? 0.5f : -0.5f));
}

constexpr uint32_t dmamuxSai2BChannel = 0u; // DMA1 Stream 0
constexpr uint32_t dmamuxSai2AChannel = 1u; // DMA1 Stream 1

K_MSGQ_DEFINE(osdHalfMsgq, sizeof(uint8_t), 4, 4);

// Ping-pong circular DMA buffers placed in non-cached SRAM1 (0x30000000, 32 KB)
__attribute__((section("SRAM1_NOCACHE"), aligned(32)))
uint32_t osd0DmaBuf[2][OSDCapture::samplesPerHalf * OSDCapture::tdmSlotsPerSample];

__attribute__((section("SRAM1_NOCACHE"), aligned(32)))
uint32_t osd1DmaBuf[2][OSDCapture::samplesPerHalf * OSDCapture::tdmSlotsPerSample];

static_assert(sizeof(osd0DmaBuf) + sizeof(osd1DmaBuf) <= 32768u,
              "DMA buffers exceed 32KB SRAM1_NOCACHE region");

void onDma0Callback(const struct device* dev, void* userData, uint32_t channel, int status) {
  ARG_UNUSED(dev);
  ARG_UNUSED(userData);
  ARG_UNUSED(channel);

  if (status == DMA_STATUS_BLOCK) {
    OSDCapture::onDMABufferComplete(0u);
  } else if (status == DMA_STATUS_COMPLETE) {
    OSDCapture::onDMABufferComplete(1u);
  }
}

void configureGpioAf(GPIO_TypeDef* port, uint32_t pinMask, uint32_t pinPos, uint32_t af) {
  LL_GPIO_SetPinMode(port, pinMask, LL_GPIO_MODE_ALTERNATE);
  LL_GPIO_SetPinOutputType(port, pinMask, LL_GPIO_OUTPUT_PUSHPULL);
  LL_GPIO_SetPinSpeed(port, pinMask, LL_GPIO_SPEED_FREQ_VERY_HIGH);
  LL_GPIO_SetPinPull(port, pinMask, LL_GPIO_PULL_NO);
  if (pinPos < 8u) {
    LL_GPIO_SetAFPin_0_7(port, pinMask, af);
  } else {
    LL_GPIO_SetAFPin_8_15(port, pinMask, af);
  }
}

} // namespace

alignas(32) uint8_t OSDCapture::usbBufferA[OSDCapture::packetSize];
alignas(32) uint8_t OSDCapture::usbBufferB[OSDCapture::packetSize];

uint32_t OSDCapture::currentSequence = 0u;
uint32_t OSDCapture::totalOverruns = 0u;
bool OSDCapture::streamingActive = false;
bool OSDCapture::fourPhaseMode = false;
uint32_t OSDCapture::currentOffsetHz = 12000u;
OSDCapture::OSDSelect OSDCapture::currentOSDSelect = OSDCapture::OSDSelect::both;

namespace {
volatile uint32_t dmaHalfCount = 0u;
volatile uint32_t usbTxOkCount = 0u;
volatile uint32_t usbTxErrCount = 0u;
volatile int32_t lastPeakSample = 0;
volatile uint32_t lastRawWord0 = 0u;
volatile uint32_t lastRawWord1 = 0u;
} // namespace

float OSDCapture::rotCos = 1.0f;
float OSDCapture::rotSin = 0.0f;
float OSDCapture::deltaCos = 1.0f;
float OSDCapture::deltaSin = 0.0f;

K_THREAD_STACK_DEFINE(osdStack, 4096);
static struct k_thread osdThreadData;

void OSDCapture::configurePll3AndSai2Clocks() {
  // Disable PLL3 before reconfiguring
  RCC->CR &= ~RCC_CR_PLL3ON;
  while ((RCC->CR & RCC_CR_PLL3RDY) != 0u) {
  }

  // Configure DIVM3
  uint32_t ckSel = RCC->PLLCKSELR;
  ckSel &= ~RCC_PLLCKSELR_DIVM3_Msk;
  ckSel |= (pll3M << RCC_PLLCKSELR_DIVM3_Pos);
  RCC->PLLCKSELR = ckSel;

  // PLL3 range selected from compile-time reference frequency (pll3RgeBits), wide VCO (PLL3VCOSEL = 0), DIVP3EN
  uint32_t pllCfg = RCC->PLLCFGR;
  pllCfg &= ~(RCC_PLLCFGR_PLL3RGE_Msk | RCC_PLLCFGR_PLL3VCOSEL_Msk | RCC_PLLCFGR_PLL3FRACEN_Msk);
  pllCfg |= pll3RgeBits | RCC_PLLCFGR_DIVP3EN;
  RCC->PLLCFGR = pllCfg;

  RCC->PLL3DIVR = ((pll3N - 1u) << RCC_PLL3DIVR_N3_Pos) |
                  ((pll3P - 1u) << RCC_PLL3DIVR_P3_Pos) |
                  ((1u - 1u) << RCC_PLL3DIVR_Q3_Pos) |
                  ((1u - 1u) << RCC_PLL3DIVR_R3_Pos);

  RCC->PLL3FRACR = (pll3FracN << RCC_PLL3FRACR_FRACN3_Pos);
  RCC->PLLCFGR |= RCC_PLLCFGR_PLL3FRACEN;

  RCC->CR |= RCC_CR_PLL3ON;
  while ((RCC->CR & RCC_CR_PLL3RDY) == 0u) {
  }

  // Select PLL3P as SAI23 kernel clock
  LL_RCC_SetSAIClockSource(LL_RCC_SAI23_CLKSOURCE_PLL3P);
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_SAI2);

  LOG_INF("PLL3 configured for SAI2: HSE=%u Hz -> M=%u, N=%u, FRACN=%u, P=%u (~%u Hz)",
          hseClockHz, pll3M, pll3N, pll3FracN, pll3P, targetSaiClkHz);
}

void OSDCapture::configureSai2Pins() {
  LL_AHB4_GRP1_EnableClock(LL_AHB4_GRP1_PERIPH_GPIOA | LL_AHB4_GRP1_PERIPH_GPIOD);

  // SAI2 Block B (Master): PA0=SD_B (AF10), PA1=MCLK_B (AF10), PA2=SCK_B (AF8), PA12=FS_B (AF8)
  configureGpioAf(GPIOA, LL_GPIO_PIN_0, 0u, LL_GPIO_AF_10);
  configureGpioAf(GPIOA, LL_GPIO_PIN_1, 1u, LL_GPIO_AF_10);
  configureGpioAf(GPIOA, LL_GPIO_PIN_2, 2u, LL_GPIO_AF_8);
  configureGpioAf(GPIOA, LL_GPIO_PIN_12, 12u, LL_GPIO_AF_8);

  // SAI2 Block A (Sync Slave): PD11=SD_A (AF10)
  configureGpioAf(GPIOD, LL_GPIO_PIN_11, 11u, LL_GPIO_AF_10);
}

void OSDCapture::configureSai2Peripherals() {
  SAI2_Block_A->CR1 &= ~SAI_xCR1_SAIEN;
  SAI2_Block_B->CR1 &= ~SAI_xCR1_SAIEN;
  while (((SAI2_Block_A->CR1 & SAI_xCR1_SAIEN) != 0u) ||
         ((SAI2_Block_B->CR1 & SAI_xCR1_SAIEN) != 0u)) {
  }

  // Common TDM frame: 4 slots x 32-bit = 128 BCLKs, 1-BCLK active-high frame sync on first bit
  constexpr uint32_t frameLength = (OSDCapture::tdmSlotsPerSample * bitsPerSlot) - 1u;
  constexpr uint32_t frcrVal =
    (frameLength << SAI_xFRCR_FRL_Pos) |
    (0u << SAI_xFRCR_FSALL_Pos) |
    SAI_xFRCR_FSPOL;

  // Common TDM slots: 32-bit slot size, 4 slots, slots 0..3 enabled
  constexpr uint32_t slotEnMask = 0x000Fu;
  constexpr uint32_t slotrVal =
    (0u << SAI_xSLOTR_FBOFF_Pos) |
    (2u << SAI_xSLOTR_SLOTSZ_Pos) |
    ((OSDCapture::tdmSlotsPerSample - 1u) << SAI_xSLOTR_NBSLOT_Pos) |
    (slotEnMask << SAI_xSLOTR_SLOTEN_Pos);

  constexpr uint32_t cr2Val = SAI_xCR2_FTH_0 | SAI_xCR2_FFLUSH; // 1/4 FIFO threshold + flush

  // SAI2 Block B: Master Receiver (OSD0), 32-bit DS, CKSTR=0 samples on falling SCK edge in RX mode, NODIV=1 -> SCK = 12.288 MHz
  SAI2_Block_B->CR1 =
    SAI_xCR1_MODE_0 |                      // 01 = Master Receiver
    (7u << SAI_xCR1_DS_Pos) |              // 111 = 32-bit data size
    SAI_xCR1_NODIV |                       // Direct 12.288 MHz SCK without /256
    SAI_xCR1_DMAEN;
  SAI2_Block_B->FRCR = frcrVal;
  SAI2_Block_B->SLOTR = slotrVal;
  SAI2_Block_B->CR2 = cr2Val;

  // SAI2 Block A: Synchronous Slave Receiver (OSD1), synced to internal Block B (CKSTR=0 samples on falling SCK edge)
  SAI2_Block_A->CR1 =
    SAI_xCR1_MODE_1 | SAI_xCR1_MODE_0 |    // 11 = Slave Receiver
    (7u << SAI_xCR1_DS_Pos) |              // 111 = 32-bit data size
    SAI_xCR1_SYNCEN_0 |                    // 01 = Synchronous with other internal sub-block
    SAI_xCR1_DMAEN;
  SAI2_Block_A->FRCR = frcrVal;
  SAI2_Block_A->SLOTR = slotrVal;
  SAI2_Block_A->CR2 = cr2Val;
}

void OSDCapture::configureDmaStreams() {
  const struct device* dmamuxDev = DEVICE_DT_GET(DT_NODELABEL(dmamux1));
  if (!device_is_ready(dmamuxDev)) {
    LOG_ERR("OSDCapture: dmamux1 device not ready!");
    return;
  }

  static struct dma_block_config blockCfg0 = {};
  blockCfg0.source_address = reinterpret_cast<uint32_t>(&SAI2_Block_B->DR);
  blockCfg0.dest_address = reinterpret_cast<uint32_t>(osd0DmaBuf);
  blockCfg0.block_size = sizeof(osd0DmaBuf);
  blockCfg0.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
  blockCfg0.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
  blockCfg0.source_reload_en = 1;
  blockCfg0.dest_reload_en = 1;

  static struct dma_config dmaCfg0 = {};
  dmaCfg0.dma_slot = LL_DMAMUX1_REQ_SAI2_B;
  dmaCfg0.channel_direction = PERIPHERAL_TO_MEMORY;
  dmaCfg0.half_complete_callback_en = 1;
  dmaCfg0.complete_callback_en = 1;
  dmaCfg0.error_callback_dis = 0;
  dmaCfg0.source_data_size = 4;
  dmaCfg0.dest_data_size = 4;
  dmaCfg0.source_burst_length = 1;
  dmaCfg0.dest_burst_length = 1;
  dmaCfg0.channel_priority = 3;
  dmaCfg0.block_count = 1;
  dmaCfg0.head_block = &blockCfg0;
  dmaCfg0.dma_callback = onDma0Callback;

  static struct dma_block_config blockCfg1 = {};
  blockCfg1.source_address = reinterpret_cast<uint32_t>(&SAI2_Block_A->DR);
  blockCfg1.dest_address = reinterpret_cast<uint32_t>(osd1DmaBuf);
  blockCfg1.block_size = sizeof(osd1DmaBuf);
  blockCfg1.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
  blockCfg1.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
  blockCfg1.source_reload_en = 1;
  blockCfg1.dest_reload_en = 1;

  static struct dma_config dmaCfg1 = {};
  dmaCfg1.dma_slot = LL_DMAMUX1_REQ_SAI2_A;
  dmaCfg1.channel_direction = PERIPHERAL_TO_MEMORY;
  dmaCfg1.half_complete_callback_en = 0;
  dmaCfg1.complete_callback_en = 0;
  dmaCfg1.error_callback_dis = 1;
  dmaCfg1.source_data_size = 4;
  dmaCfg1.dest_data_size = 4;
  dmaCfg1.source_burst_length = 1;
  dmaCfg1.dest_burst_length = 1;
  dmaCfg1.channel_priority = 3;
  dmaCfg1.block_count = 1;
  dmaCfg1.head_block = &blockCfg1;
  dmaCfg1.dma_callback = nullptr;

  int err0 = dma_config(dmamuxDev, dmamuxSai2BChannel, &dmaCfg0);
  int err1 = dma_config(dmamuxDev, dmamuxSai2AChannel, &dmaCfg1);
  if (err0 != 0 || err1 != 0) {
    LOG_ERR("OSDCapture: dma_config failed (err0=%d, err1=%d)", err0, err1);
    return;
  }

  err0 = dma_start(dmamuxDev, dmamuxSai2BChannel);
  err1 = dma_start(dmamuxDev, dmamuxSai2AChannel);
  if (err0 != 0 || err1 != 0) {
    LOG_ERR("OSDCapture: dma_start failed (err0=%d, err1=%d)", err0, err1);
    return;
  }

  // Clear any stale error/overrun flags and enable Slave SAI2_Block_A before Master SAI2_Block_B so first FSYNC aligns both OSDs
  SAI2_Block_A->CLRFR = 0xFFFFFFFFu;
  SAI2_Block_B->CLRFR = 0xFFFFFFFFu;
  SAI2_Block_A->CR1 |= SAI_xCR1_SAIEN;
  SAI2_Block_B->CR1 |= SAI_xCR1_SAIEN;

  LOG_INF("SAI2 + Circular Ping-Pong DMA active (OSD0=0x%08X, OSD1=0x%08X)",
          reinterpret_cast<unsigned int>(osd0DmaBuf),
          reinterpret_cast<unsigned int>(osd1DmaBuf));
}

void OSDCapture::init() {
  LOG_INF("Initializing Dual OSD Audio Capture & Cortex-M7 DSP Engine...");

  currentSequence = 0u;
  totalOverruns = 0u;
  streamingActive = false;
  fourPhaseMode = false;
  currentOSDSelect = OSDSelect::both;
  setVFOOffsetHz(12000u);

  configurePll3AndSai2Clocks();
  configureSai2Pins();
  configureSai2Peripherals();
  configureDmaStreams();

  k_thread_create(&osdThreadData, osdStack, K_THREAD_STACK_SIZEOF(osdStack),
                  OSDCapture::pumpThread, nullptr, nullptr, nullptr,
                  K_PRIO_PREEMPT(1), K_FP_REGS, K_NO_WAIT);
  k_thread_name_set(&osdThreadData, "osd_capture");

  LOG_INF("OSD Audio Capture & DSP Engine Initialized.");
}

void OSDCapture::start() {
  k_msgq_purge(&osdHalfMsgq);
  currentSequence = 0u;
  rotCos = 1.0f;
  rotSin = 0.0f;
  streamingActive = true;
  LOG_INF("OSD Audio Stream STARTED (%u ksps I/Q).",
          static_cast<unsigned int>(OSDCapture::sampleRateHz / 1000u));
}

void OSDCapture::stop() {
  streamingActive = false;
  LOG_INF("OSD Audio Stream STOPPED.");
}

void OSDCapture::setFourPhaseMode(bool fourPhase) {
  fourPhaseMode = fourPhase;
  LOG_INF("OSD DSP: Mode set to %s (Gain normalization %s)",
          fourPhase ? "4-Phase QSD" : "8-Phase OSD",
          fourPhase ? "+3dB active" : "none");
}

void OSDCapture::setVFOOffsetHz(uint32_t offsetHz) {
  currentOffsetHz = offsetHz;
  float rotStepRad = (2.0f * piValF * static_cast<float>(offsetHz)) / static_cast<float>(OSDCapture::sampleRateHz);
  deltaCos = std::cos(rotStepRad);
  deltaSin = std::sin(rotStepRad);
}

void OSDCapture::setOSDSelect(OSDSelect sel) {
  currentOSDSelect = sel;
  const char* label = (sel == OSDSelect::osd0) ? "osd0" : ((sel == OSDSelect::osd1) ? "osd1" : "both");
  LOG_INF("OSD DSP: Capture selector set to %s", label);
}

OSDCapture::OSDSelect OSDCapture::getOSDSelect() {
  return currentOSDSelect;
}

void OSDCapture::onDMABufferComplete(uint8_t halfIndex) {
  ++dmaHalfCount;
  lastRawWord0 = osd0DmaBuf[halfIndex][0];
  lastRawWord1 = osd1DmaBuf[halfIndex][0];
  if (!streamingActive) {
    return;
  }
  if (k_msgq_put(&osdHalfMsgq, &halfIndex, K_NO_WAIT) != 0) {
    ++totalOverruns;
  }
}

void OSDCapture::pumpThread(void*, void*, void*) {
  uint8_t halfIdx = 0u;
  while (true) {
    if (k_msgq_get(&osdHalfMsgq, &halfIdx, K_FOREVER) == 0) {
      if (streamingActive) {
        processHalf(halfIdx);
      }
    }
  }
}

void OSDCapture::processHalf(uint8_t halfIndex) {
  uint8_t* targetBuf = (currentSequence % 2u == 0u) ? usbBufferA : usbBufferB;
  IQPacketHeader* header = reinterpret_cast<IQPacketHeader*>(targetBuf);
  header->magic = IQPacketHeader::MAGIC;
  header->version = IQPacketHeader::VERSION;
  header->streamId = 0u;
  header->flags = fourPhaseMode ? IQPacketHeader::FLAG_FOUR_PHASE : 0u;
  header->sequence = currentSequence++;
  header->timestampNS = k_ticks_to_ns_floor64(k_uptime_ticks());
  header->frameCount = samplesPerHalf;
  header->overrunCount = totalOverruns;

  int32_t* samplePayload = reinterpret_cast<int32_t*>(targetBuf + sizeof(IQPacketHeader));
  const uint32_t* osd0Ptr = osd0DmaBuf[halfIndex];
  const uint32_t* osd1Ptr = osd1DmaBuf[halfIndex];

  // Ensure CPU reads fresh DMA-written samples even if D-Cache is enabled
  sys_cache_data_invd_range(osd0DmaBuf[halfIndex], sizeof(osd0DmaBuf[halfIndex]));
  sys_cache_data_invd_range(osd1DmaBuf[halfIndex], sizeof(osd1DmaBuf[halfIndex]));

  int32_t maxPeak = 0;
  float locCos = rotCos;
  float locSin = rotSin;
  const float locDeltaCos = deltaCos;
  const float locDeltaSin = deltaSin;
  const OSDSelect activeOSDSelect = currentOSDSelect;

  for (int i = 0; i < static_cast<int>(samplesPerHalf); ++i) {
    const int base = i * static_cast<int>(tdmSlotsPerSample);

    // 24-bit ADC samples are MSB-aligned inside 32-bit TDM words; arithmetic >> 8 sign-extends
    // Slot 0 = IN1 (0 deg), Slot 1 = IN2 (90 deg), Slot 2 = IN3 (45 deg), Slot 3 = IN4 (135 deg)
    float c0_0 = static_cast<float>(static_cast<int32_t>(osd0Ptr[base + 0]) >> 8);
    float c0_1 = static_cast<float>(static_cast<int32_t>(osd0Ptr[base + 1]) >> 8);
    float c0_2 = static_cast<float>(static_cast<int32_t>(osd0Ptr[base + 2]) >> 8);
    float c0_3 = static_cast<float>(static_cast<int32_t>(osd0Ptr[base + 3]) >> 8);

    float c1_0 = static_cast<float>(static_cast<int32_t>(osd1Ptr[base + 0]) >> 8);
    float c1_1 = static_cast<float>(static_cast<int32_t>(osd1Ptr[base + 1]) >> 8);
    float c1_2 = static_cast<float>(static_cast<int32_t>(osd1Ptr[base + 2]) >> 8);
    float c1_3 = static_cast<float>(static_cast<int32_t>(osd1Ptr[base + 3]) >> 8);

    float i0 = 0.0f;
    float q0 = 0.0f;
    float i1 = 0.0f;
    float q1 = 0.0f;

    // Ascending phase sampling (0, 45, 90, 135 deg) produces cos(dPhi + theta_k),
    // so IN2 (90 deg) = -sin(dPhi); negate Q so I + jQ = e^{+j * dPhi} (+df = above LO).
    if (fourPhaseMode) {
      i0 = c0_0;
      q0 = -c0_1;
      i1 = c1_0;
      q1 = -c1_1;
    } else {
      i0 = c0_0 + invSqrt2F * (c0_2 - c0_3);
      q0 = -(c0_1 + invSqrt2F * (c0_2 + c0_3));
      i1 = c1_0 + invSqrt2F * (c1_2 - c1_3);
      q1 = -(c1_1 + invSqrt2F * (c1_2 + c1_3));
    }

    // Shift OSD0 DOWN by offsetHz: (I + jQ) * (cos - j*sin)
    float s0_i = i0 * locCos + q0 * locSin;
    float s0_q = q0 * locCos - i0 * locSin;

    // Shift OSD1 UP by offsetHz: (I + jQ) * (cos + j*sin)
    float s1_i = i1 * locCos - q1 * locSin;
    float s1_q = q1 * locCos + i1 * locSin;

    float nextCos = locCos * locDeltaCos - locSin * locDeltaSin;
    float nextSin = locSin * locDeltaCos + locCos * locDeltaSin;
    locCos = nextCos;
    locSin = nextSin;

    if ((i & 0x7F) == 0) {
      float invMag = 1.0f / std::sqrtf(locCos * locCos + locSin * locSin);
      locCos *= invMag;
      locSin *= invMag;
    }

    float combI = 0.0f;
    float combQ = 0.0f;
    if (activeOSDSelect == OSDSelect::osd0) {
      combI = s0_i;
      combQ = s0_q;
    } else if (activeOSDSelect == OSDSelect::osd1) {
      combI = s1_i;
      combQ = s1_q;
    } else {
      combI = (s0_i + s1_i) * 0.5f;
      combQ = (s0_q + s1_q) * 0.5f;
    }

    if (fourPhaseMode) {
      combI *= fourPhaseGainNormF;
      combQ *= fourPhaseGainNormF;
    }

    int32_t finalI = roundClamp24(combI);
    int32_t finalQ = roundClamp24(combQ);

    int32_t peak = std::max(std::abs(finalI), std::abs(finalQ));
    if (peak > maxPeak) {
      maxPeak = peak;
    }

    samplePayload[i * 2 + 0] = finalI;
    samplePayload[i * 2 + 1] = finalQ;
  }

  rotCos = locCos;
  rotSin = locSin;

  if (maxPeak >= adcClipThreshold) {
    header->flags |= IQPacketHeader::FLAG_ADC_CLIP;
  }

  header->finalize();

  lastPeakSample = maxPeak;
  AGCManager::processReflex(maxPeak);

  if (USBManager::isHostConfigured()) {
    int err = USBManager::submitStreamPacket(targetBuf, packetSize);
    if (err != 0) {
      ++usbTxErrCount;
      ++totalOverruns;
    } else {
      ++usbTxOkCount;
    }
  }
}

uint32_t OSDCapture::getOverrunCount() {
  return totalOverruns;
}

uint32_t OSDCapture::getSequence() {
  return currentSequence;
}

OSDCapture::CaptureStats OSDCapture::getStats() {
  CaptureStats stats{};
  stats.dmaHalfCount = dmaHalfCount;
  stats.usbTxOk = usbTxOkCount;
  stats.usbTxErr = usbTxErrCount;
  stats.overruns = totalOverruns;
  stats.sequence = currentSequence;
  stats.lastPeak = lastPeakSample;
  stats.rawWord0 = lastRawWord0;
  stats.rawWord1 = lastRawWord1;
  stats.sai2BCr1 = SAI2_Block_B->CR1;
  stats.sai2BSr = SAI2_Block_B->SR;
  stats.sai2ACr1 = SAI2_Block_A->CR1;
  stats.sai2ASr = SAI2_Block_A->SR;
  stats.streaming = streamingActive;
  stats.osdSelect = static_cast<uint8_t>(currentOSDSelect);
  return stats;
}

} // namespace nexrx
