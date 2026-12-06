#include "OSDCapture.hpp"
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_dmamux.h>
#include <stm32_ll_gpio.h>
#include <stm32_ll_rcc.h>
#include <algorithm>
#include <cmath>
#include "AGCManager.hpp"
#include "TLV320ADC5140.hpp"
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

constexpr double piVal = 3.14159265358979323846;
constexpr double twoPiVal = 2.0 * piVal;
constexpr double radToDeg = 180.0 / piVal;
constexpr double invSqrt2 = 0.70710678118654752440;       // 1 / sqrt(2)
constexpr double fourPhaseGainNorm = 1.41421356237309504880; // +3 dB
constexpr float fourPhaseGainNormF = static_cast<float>(fourPhaseGainNorm);
constexpr double sampleRateD = static_cast<double>(OSDCapture::sampleRateHz);
constexpr double halfLenD = static_cast<double>(OSDCapture::samplesPerHalf);
constexpr double halfPeriodSec = halfLenD / sampleRateD; // 2.0 ms at 96 ksps / 192 samples
constexpr uint32_t tempUsbSubmitDelayUs = 500u; // TEMP TEST: split CPU/SRAM burst from USB TX burst (~48 samples)

constexpr int32_t adc24Min = -8388608;
constexpr int32_t adc24Max = 8388607;
constexpr float adc24MinF = static_cast<float>(adc24Min);
constexpr float adc24MaxF = static_cast<float>(adc24Max);
constexpr int32_t adcClipThreshold = 8380000;

// Narrow complex notches applied prior to +/- offset shift
constexpr double loNotchCutoffHz = 12.0;
constexpr double loNotchAlpha = (twoPiVal * loNotchCutoffHz) / sampleRateD; // 2-stage for primary +/-2*offsetHz LO bleed
constexpr double spurNotchCutoffHz = 8.0;
constexpr double spurNotchAlpha = (twoPiVal * spurNotchCutoffHz) / sampleRateD; // 1-stage for image and +/-4*offsetHz spurs
constexpr float spurNotchAlphaF = static_cast<float>(spurNotchAlpha);

// Clock-ratio FLL (tracks Si5351 TCXO vs STM32 HSE clock offset using OSD0 +2*offsetHz LO bleed)
constexpr double fllMaxClkRatioErr = 500.0e-6; // +/-500 ppm safety clamp
constexpr double fllAcquireGain = 0.08;        // Fast initial pull-in per 2 ms half-buffer
constexpr double fllTrackGain = 0.015;         // Low-jitter steady-state tracking gain
constexpr uint32_t fllAcquireHalves = 150u;    // 300 ms fast acquisition before tightening
constexpr double fllMinToneCounts = 50.0;      // ~-104 dBFS minimum LO tone magnitude
constexpr double fllMinBlkMagSq = (fllMinToneCounts * halfLenD) * (fllMinToneCounts * halfLenD);
constexpr double fllMaxStepRad = 0.35;         // Reject retune phase discontinuities
constexpr double fllMagRatioMin = 0.25;
constexpr double fllMagRatioMax = 4.0;

// Adaptive OSD0/OSD1 complex phase alignment for coherent OSD:Both combining
constexpr double phaseAvgTimeSec = 0.5;
constexpr double phaseAvgAlpha = halfPeriodSec / phaseAvgTimeSec;
constexpr uint32_t phaseFastWarmupHalves = 25u;  // 50 ms fast lock for strong correlated signals
constexpr uint32_t phaseFullWarmupHalves = 250u; // 500 ms full averaging window
constexpr double phaseFastCohSqThresh = 0.04;    // |rho| >= 0.20 for fast lock
constexpr double phaseSteadyCohSqThresh = 2.5e-4; // |rho| >= 0.016 after full warmup
constexpr double phaseSlewAlpha = 0.05;          // Unit-circle angle slew per 2 ms half-buffer

// DMA-synchronized per-sample PGA notch scaling parameters
constexpr uint32_t halfDmaWords = static_cast<uint32_t>(OSDCapture::samplesPerHalf * OSDCapture::tdmSlotsPerSample);
constexpr uint32_t totalDmaWords = 2u * halfDmaWords;
// TLV320ADC5140 17.1-sample linear-phase decimation filter group delay at 96 ksps + ~1 sample TDM/SAI FIFO pipeline
constexpr int32_t adcLinearPhaseDelaySamples = 18;
constexpr int32_t minPgaRampSamples = 2; // Matches ~1.5-sample linear-phase step transition

struct ComplexD {
  double re = 0.0;
  double im = 0.0;
};

struct ComplexF {
  float re = 0.0f;
  float im = 0.0f;
};

// Single-stage 1-pole complex notch centered at phasor (c + j*s) in single precision
[[gnu::always_inline]] inline void applyComplexNotch1F(float& re, float& im, float c, float s,
                                                       ComplexF& st, float alpha) {
  float dcRe = re * c + im * s;
  float dcIm = im * c - re * s;
  st.re += alpha * (dcRe - st.re);
  st.im += alpha * (dcIm - st.im);
  re -= (st.re * c - st.im * s);
  im -= (st.im * c + st.re * s);
}

// Two cascaded 1-pole complex notches centered at phasor (c + j*s)
[[gnu::always_inline]] inline void applyComplexNotch2(double& re, double& im, double c, double s,
                                                      ComplexD& s1, ComplexD& s2, double alpha,
                                                      double* dcBlkRe = nullptr, double* dcBlkIm = nullptr) {
  double dcRe = re * c + im * s;
  double dcIm = im * c - re * s;
  if (dcBlkRe != nullptr) {
    *dcBlkRe += dcRe;
    *dcBlkIm += dcIm;
  }
  s1.re += alpha * (dcRe - s1.re);
  s1.im += alpha * (dcIm - s1.im);
  double r1Re = dcRe - s1.re;
  double r1Im = dcIm - s1.im;
  s2.re += alpha * (r1Re - s2.re);
  s2.im += alpha * (r1Im - s2.im);
  double totRe = s1.re + s2.re;
  double totIm = s1.im + s2.im;
  re -= (totRe * c - totIm * s);
  im -= (totIm * c + totRe * s);
}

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
  LL_GPIO_SetPinSpeed(port, pinMask, LL_GPIO_SPEED_FREQ_HIGH);
  LL_GPIO_SetPinPull(port, pinMask, LL_GPIO_PULL_NO);
  if (pinPos < 8u) {
    LL_GPIO_SetAFPin_0_7(port, pinMask, af);
  } else {
    LL_GPIO_SetAFPin_8_15(port, pinMask, af);
  }
}

} // namespace

alignas(32) uint8_t OSDCapture::usbBufferA[OSDCapture::rawPacketSize];
alignas(32) uint8_t OSDCapture::usbBufferB[OSDCapture::rawPacketSize];

uint32_t OSDCapture::currentSequence = 0u;
uint32_t OSDCapture::rawSequence = 0u;
uint32_t OSDCapture::totalOverruns = 0u;
bool OSDCapture::streamingActive = false;
volatile bool OSDCapture::rawStreamEnabled = false;
volatile bool OSDCapture::rawStreamResetPending = false;
bool OSDCapture::fourPhaseMode = false;
volatile uint32_t OSDCapture::targetOffsetHz = 12000u;
volatile bool OSDCapture::retunePending = false;
OSDCapture::OSDSelect OSDCapture::currentOSDSelect = OSDCapture::OSDSelect::both;

namespace {
volatile uint32_t dmaHalfCount = 0u;
volatile uint32_t usbTxOkCount = 0u;
volatile uint32_t usbTxErrCount = 0u;
volatile int32_t lastPeakSample = 0;
volatile uint32_t lastRawWord0 = 0u;
volatile uint32_t lastRawWord1 = 0u;
volatile float lastClockErrPpm = 0.0f;
volatile float lastPhaseAlignDeg = 0.0f;
volatile float lastPhaseCoherence = 0.0f;

K_SEM_DEFINE(pgaDoneSem, 0, 1);
atomic_t pendingManualPga = ATOMIC_INIT(-1);
volatile bool pendingManualPgaOk = false;
uint8_t activeProcessHalfIndex = 0u;

// Double-precision DSP state owned exclusively by pumpThread (no 64-bit cross-thread tearing)
struct DSPState {
  struct PgaScaleSchedule {
    int32_t delaySamples = 0;
    int32_t stepsLeft = 0;
    double stepScaleD = 1.0;
    float stepScaleF = 1.0f;
  };

  uint32_t appliedOffsetHz = 12000u;
  double nominalOmega1 = (twoPiVal * 12000.0) / sampleRateD;
  double clkRatioErr = 0.0;
  double rotCos = 1.0;
  double rotSin = 0.0;
  double deltaCos = 1.0;
  double deltaSin = 0.0;

  double fllPrevRe = 0.0;
  double fllPrevIm = 0.0;
  double fllPrevMagSq = 0.0;
  bool fllPrevValid = false;
  uint32_t fllLockedCount = 0u;

  ComplexD n0Pos1{};
  ComplexD n0Pos2{};
  ComplexF n0Neg{};
  ComplexF n0H2Pos{};
  ComplexF n0H2Neg{};

  ComplexD n1Neg1{};
  ComplexD n1Neg2{};
  ComplexF n1Pos{};
  ComplexF n1H2Pos{};
  ComplexF n1H2Neg{};

  int32_t lastAppliedPgaDB = -1;
  PgaScaleSchedule pgaSched0{};
  PgaScaleSchedule pgaSched1{};

  double alignCos = 1.0;
  double alignSin = 0.0;
  double phaseCorrRe = 0.0;
  double phaseCorrIm = 0.0;
  double phaseP0Avg = 0.0;
  double phaseP1Avg = 0.0;
  uint32_t phaseWarmupHalves = 0u;
};

DSPState dsp{};

void updateShiftDelta() {
  double omega1 = dsp.nominalOmega1 * (1.0 + dsp.clkRatioErr);
  dsp.deltaCos = std::cos(omega1);
  dsp.deltaSin = std::sin(omega1);
}

void scaleComplexD(ComplexD& st, double s) {
  st.re *= s;
  st.im *= s;
}

void scaleComplexF(ComplexF& st, float s) {
  st.re *= s;
  st.im *= s;
}

void scaleOsd0Notches(double scaleD, float scaleF) {
  scaleComplexD(dsp.n0Pos1, scaleD);
  scaleComplexD(dsp.n0Pos2, scaleD);
  scaleComplexF(dsp.n0Neg, scaleF);
  scaleComplexF(dsp.n0H2Pos, scaleF);
  scaleComplexF(dsp.n0H2Neg, scaleF);
}

void scaleOsd1Notches(double scaleD, float scaleF) {
  scaleComplexD(dsp.n1Neg1, scaleD);
  scaleComplexD(dsp.n1Neg2, scaleD);
  scaleComplexF(dsp.n1Pos, scaleF);
  scaleComplexF(dsp.n1H2Pos, scaleF);
  scaleComplexF(dsp.n1H2Neg, scaleF);
}

void scaleNotchesForPgaChange(int32_t deltaPgaDB) {
  double scaleD = std::pow(10.0, static_cast<double>(deltaPgaDB) / 20.0);
  float scaleF = static_cast<float>(scaleD);
  scaleOsd0Notches(scaleD, scaleF);
  scaleOsd1Notches(scaleD, scaleF);
  dsp.fllPrevValid = false;
}

void resetNotchAndPhaseState() {
  dsp.n0Pos1 = {};
  dsp.n0Pos2 = {};
  dsp.n0Neg = {};
  dsp.n0H2Pos = {};
  dsp.n0H2Neg = {};
  dsp.n1Neg1 = {};
  dsp.n1Neg2 = {};
  dsp.n1Pos = {};
  dsp.n1H2Pos = {};
  dsp.n1H2Neg = {};
  dsp.pgaSched0 = {};
  dsp.pgaSched1 = {};

  dsp.fllPrevValid = false;
  dsp.phaseCorrRe = 0.0;
  dsp.phaseCorrIm = 0.0;
  dsp.phaseP0Avg = 0.0;
  dsp.phaseP1Avg = 0.0;
  dsp.phaseWarmupHalves = 0u;
}

int32_t readDmaSampleInNextHalf(uint8_t completedHalfIndex) {
  const struct device* dmamuxDev = DEVICE_DT_GET(DT_NODELABEL(dmamux1));
  struct dma_status stat = {};
  if (dma_get_status(dmamuxDev, dmamuxSai2BChannel, &stat) != 0) {
    return 0;
  }
  // On STM32, dma_status::pending_length holds NDTR (32-bit TDM word transfers remaining, 1..totalDmaWords)
  uint32_t ndtr = std::clamp<uint32_t>(stat.pending_length, 1u, totalDmaWords);
  uint32_t totalWritten = (totalDmaWords - ndtr) % totalDmaWords;
  uint8_t curDmaHalf = (totalWritten >= halfDmaWords) ? 1u : 0u;
  int32_t sampleInHalf = static_cast<int32_t>((totalWritten % halfDmaWords) / OSDCapture::tdmSlotsPerSample);
  uint8_t nextHalf = static_cast<uint8_t>(1u - completedHalfIndex);
  return (curDmaHalf == nextHalf) ? sampleInHalf : (static_cast<int32_t>(OSDCapture::samplesPerHalf) + sampleInHalf);
}

void scheduleDevicePgaScale(DSPState::PgaScaleSchedule& sched,
                            bool isOsd0,
                            int32_t deltaPgaDB,
                            int32_t sStart,
                            int32_t sEnd) {
  if (sched.stepsLeft > 0) {
    double remD = std::pow(sched.stepScaleD, static_cast<double>(sched.stepsLeft));
    float remF = static_cast<float>(remD);
    if (isOsd0) {
      scaleOsd0Notches(remD, remF);
    } else {
      scaleOsd1Notches(remD, remF);
    }
  }
  if (dsp.appliedOffsetHz == 0u || deltaPgaDB == 0) {
    sched = {};
    return;
  }
  int32_t startSample = std::max<int32_t>(0, sStart + adcLinearPhaseDelaySamples);
  int32_t span = std::max<int32_t>(minPgaRampSamples, (sEnd - sStart) + 1);
  double stepD = std::pow(10.0, static_cast<double>(deltaPgaDB) / (20.0 * static_cast<double>(span)));
  sched.delaySamples = startSample;
  sched.stepsLeft = span;
  sched.stepScaleD = stepD;
  sched.stepScaleF = static_cast<float>(stepD);
}

bool applyPGAGainTimed(uint8_t gainDB, uint8_t completedHalfIndex) {
  if (gainDB > TLV320ADC5140::MAX_GAIN_DB) {
    gainDB = TLV320ADC5140::MAX_GAIN_DB;
  }
  int32_t oldPga = static_cast<int32_t>(TLV320ADC5140::getPGAGain());
  if (static_cast<int32_t>(gainDB) == oldPga) {
    dsp.lastAppliedPgaDB = oldPga;
    return true;
  }

  int32_t s0Start = readDmaSampleInNextHalf(completedHalfIndex);
  bool ok0 = TLV320ADC5140::setDevicePGAGain(0, gainDB);
  int32_t s0End = readDmaSampleInNextHalf(completedHalfIndex);
  int32_t s1Start = s0End;
  bool ok1 = TLV320ADC5140::setDevicePGAGain(1, gainDB);
  int32_t s1End = readDmaSampleInNextHalf(completedHalfIndex);

  if (ok0 && ok1) {
    TLV320ADC5140::updateCachedPGAGain(gainDB);
    int32_t deltaPgaDB = static_cast<int32_t>(gainDB) - oldPga;
    dsp.lastAppliedPgaDB = static_cast<int32_t>(gainDB);
    scheduleDevicePgaScale(dsp.pgaSched0, true, deltaPgaDB, s0Start, s0End);
    scheduleDevicePgaScale(dsp.pgaSched1, false, deltaPgaDB, s1Start, s1End);
  }
  return ok0 && ok1;
}
} // namespace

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
  rawSequence = 0u;
  totalOverruns = 0u;
  streamingActive = false;
  rawStreamEnabled = false;
  rawStreamResetPending = false;
  fourPhaseMode = false;
  currentOSDSelect = OSDSelect::both;
  dsp = DSPState{};
  updateShiftDelta();
  targetOffsetHz = 12000u;
  retunePending = true;
  lastClockErrPpm = 0.0f;
  lastPhaseAlignDeg = 0.0f;
  lastPhaseCoherence = 0.0f;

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
  retunePending = true;
  streamingActive = true;
  LOG_INF("OSD Audio Stream STARTED (%u ksps I/Q).",
          static_cast<unsigned int>(OSDCapture::sampleRateHz / 1000u));
}

void OSDCapture::stop() {
  streamingActive = false;
  rawStreamEnabled = false;
  k_sem_give(&pgaDoneSem);
  LOG_INF("OSD Audio Stream STOPPED.");
}

void OSDCapture::setFourPhaseMode(bool fourPhase) {
  fourPhaseMode = fourPhase;
  LOG_INF("OSD DSP: Mode set to %s (Gain normalization %s)",
          fourPhase ? "4-Phase QSD" : "8-Phase OSD",
          fourPhase ? "+3dB active" : "none");
}

void OSDCapture::setVFOOffsetHz(uint32_t offsetHz) {
  targetOffsetHz = offsetHz;
}

void OSDCapture::notifyRetune() {
  retunePending = true;
}

void OSDCapture::setOSDSelect(OSDSelect sel) {
  currentOSDSelect = sel;
  const char* label = (sel == OSDSelect::osd0) ? "osd0" : ((sel == OSDSelect::osd1) ? "osd1" : "both");
  LOG_INF("OSD DSP: Capture selector set to %s", label);
}

OSDCapture::OSDSelect OSDCapture::getOSDSelect() {
  return currentOSDSelect;
}

void OSDCapture::setRawStreamEnabled(bool enabled) {
  if (enabled) {
    rawStreamResetPending = true;
    rawStreamEnabled = true;
    LOG_INF("OSD Raw 8-ch Stream ENABLED.");
  } else {
    if (rawStreamEnabled) {
      retunePending = true;
    }
    rawStreamEnabled = false;
    LOG_INF("OSD Raw 8-ch Stream DISABLED.");
  }
}

bool OSDCapture::isRawStreamEnabled() {
  return rawStreamEnabled;
}

bool OSDCapture::setPGAGain(uint8_t gainDB) {
  if (gainDB > TLV320ADC5140::MAX_GAIN_DB) {
    gainDB = TLV320ADC5140::MAX_GAIN_DB;
  }
  if (k_current_get() == &osdThreadData) {
    if (streamingActive) {
      return applyPGAGainTimed(gainDB, activeProcessHalfIndex);
    }
    return TLV320ADC5140::setPGAGain(gainDB);
  }
  if (!streamingActive) {
    return TLV320ADC5140::setPGAGain(gainDB);
  }

  k_sem_reset(&pgaDoneSem);
  atomic_val_t targetVal = static_cast<atomic_val_t>(gainDB);
  atomic_set(&pendingManualPga, targetVal);
  k_sem_take(&pgaDoneSem, K_MSEC(10));
  if (atomic_cas(&pendingManualPga, targetVal, -1)) {
    return TLV320ADC5140::setPGAGain(gainDB);
  }
  return pendingManualPgaOk;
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

void __attribute__((optimize("O3"))) OSDCapture::processHalf(uint8_t halfIndex) {
  activeProcessHalfIndex = halfIndex;
  const uint32_t* osd0Ptr = osd0DmaBuf[halfIndex];
  const uint32_t* osd1Ptr = osd1DmaBuf[halfIndex];

  // Ensure CPU reads fresh DMA-written samples even if D-Cache is enabled
  sys_cache_data_invd_range(osd0DmaBuf[halfIndex], sizeof(osd0DmaBuf[halfIndex]));
  sys_cache_data_invd_range(osd1DmaBuf[halfIndex], sizeof(osd1DmaBuf[halfIndex]));

  if (!USBManager::isHostConfigured() && rawStreamEnabled) {
    rawStreamEnabled = false;
    retunePending = true;
  }

  if (rawStreamEnabled) {
    if (rawStreamResetPending) {
      rawSequence = 0u;
      rawStreamResetPending = false;
    }

    uint8_t* targetBuf = (rawSequence % 2u == 0u) ? usbBufferA : usbBufferB;
    IQPacketHeader* header = reinterpret_cast<IQPacketHeader*>(targetBuf);
    header->magic = IQPacketHeader::MAGIC;
    header->version = IQPacketHeader::VERSION;
    header->streamId = IQPacketHeader::STREAM_RAW_OSD8;
    header->flags = fourPhaseMode ? IQPacketHeader::FLAG_FOUR_PHASE : 0u;
    header->sequence = rawSequence++;
    header->timestampNS = k_ticks_to_ns_floor64(k_uptime_ticks());
    header->frameCount = samplesPerHalf;
    header->overrunCount = totalOverruns;

    int32_t* rawPayload = reinterpret_cast<int32_t*>(targetBuf + sizeof(IQPacketHeader));
    int32_t maxPeak = 0;

    for (int i = 0; i < static_cast<int>(samplesPerHalf); ++i) {
      const int base = i * static_cast<int>(tdmSlotsPerSample);
      const int outBase = i * static_cast<int>(rawChannelCount);

      int32_t raw0Ch0 = static_cast<int32_t>(osd0Ptr[base + 0]) >> 8;
      int32_t raw0Ch1 = static_cast<int32_t>(osd0Ptr[base + 1]) >> 8;
      int32_t raw0Ch2 = static_cast<int32_t>(osd0Ptr[base + 2]) >> 8;
      int32_t raw0Ch3 = static_cast<int32_t>(osd0Ptr[base + 3]) >> 8;

      int32_t raw1Ch0 = static_cast<int32_t>(osd1Ptr[base + 0]) >> 8;
      int32_t raw1Ch1 = static_cast<int32_t>(osd1Ptr[base + 1]) >> 8;
      int32_t raw1Ch2 = static_cast<int32_t>(osd1Ptr[base + 2]) >> 8;
      int32_t raw1Ch3 = static_cast<int32_t>(osd1Ptr[base + 3]) >> 8;

      rawPayload[outBase + 0] = raw0Ch0;
      rawPayload[outBase + 1] = raw0Ch1;
      rawPayload[outBase + 2] = raw0Ch2;
      rawPayload[outBase + 3] = raw0Ch3;
      rawPayload[outBase + 4] = raw1Ch0;
      rawPayload[outBase + 5] = raw1Ch1;
      rawPayload[outBase + 6] = raw1Ch2;
      rawPayload[outBase + 7] = raw1Ch3;

      int32_t rawPeak = std::max({
        std::abs(raw0Ch0), std::abs(raw0Ch1), std::abs(raw0Ch2), std::abs(raw0Ch3),
        std::abs(raw1Ch0), std::abs(raw1Ch1), std::abs(raw1Ch2), std::abs(raw1Ch3)
      });
      if (rawPeak > maxPeak) {
        maxPeak = rawPeak;
      }
    }

    if (maxPeak >= adcClipThreshold) {
      header->flags |= IQPacketHeader::FLAG_ADC_CLIP;
    }
    header->finalize();
    k_busy_wait(tempUsbSubmitDelayUs);

    if (USBManager::isHostConfigured()) {
      int err = USBManager::submitStreamPacket(targetBuf, rawPacketSize);
      if (err != 0) {
        ++usbTxErrCount;
        ++totalOverruns;
      } else {
        ++usbTxOkCount;
      }
    }

    lastPeakSample = maxPeak;
    AGCManager::processReflex(maxPeak);

    atomic_val_t reqManualPga = atomic_set(&pendingManualPga, -1);
    if (reqManualPga >= 0) {
      pendingManualPgaOk = applyPGAGainTimed(static_cast<uint8_t>(reqManualPga), halfIndex);
      k_sem_give(&pgaDoneSem);
    }
    return;
  }

  uint8_t* targetBuf = (currentSequence % 2u == 0u) ? usbBufferA : usbBufferB;
  IQPacketHeader* header = reinterpret_cast<IQPacketHeader*>(targetBuf);
  header->magic = IQPacketHeader::MAGIC;
  header->version = IQPacketHeader::VERSION;
  header->streamId = IQPacketHeader::STREAM_BASEBAND_IQ;
  header->flags = fourPhaseMode ? IQPacketHeader::FLAG_FOUR_PHASE : 0u;
  header->sequence = currentSequence++;
  header->timestampNS = k_ticks_to_ns_floor64(k_uptime_ticks());
  header->frameCount = samplesPerHalf;
  header->overrunCount = totalOverruns;

  int32_t* samplePayload = reinterpret_cast<int32_t*>(targetBuf + sizeof(IQPacketHeader));

  bool resetDone = false;
  uint32_t desiredOffset = targetOffsetHz;
  if (desiredOffset != dsp.appliedOffsetHz) {
    dsp.appliedOffsetHz = desiredOffset;
    dsp.nominalOmega1 = (twoPiVal * static_cast<double>(desiredOffset)) / sampleRateD;
    updateShiftDelta();
    resetNotchAndPhaseState();
    retunePending = false;
    resetDone = true;
  } else if (retunePending) {
    retunePending = false;
    resetNotchAndPhaseState();
    resetDone = true;
  }

  int32_t curPgaDB = static_cast<int32_t>(TLV320ADC5140::getPGAGain());
  if (!resetDone && dsp.lastAppliedPgaDB >= 0 && curPgaDB != dsp.lastAppliedPgaDB) {
    scaleNotchesForPgaChange(curPgaDB - dsp.lastAppliedPgaDB);
  }
  dsp.lastAppliedPgaDB = curPgaDB;

  const bool offsetActive = (dsp.appliedOffsetHz > 0u);
  bool pgaSteppedInHalf = false;
  int32_t maxPeak = 0;
  double locCos = dsp.rotCos;
  double locSin = dsp.rotSin;
  const double locDeltaCos = dsp.deltaCos;
  const double locDeltaSin = dsp.deltaSin;
  const float locAlignCosF = static_cast<float>(dsp.alignCos);
  const float locAlignSinF = static_cast<float>(dsp.alignSin);
  const OSDSelect activeOSDSelect = currentOSDSelect;

  double blkRe = 0.0;
  double blkIm = 0.0;
  float corrHalfReF = 0.0f;
  float corrHalfImF = 0.0f;
  float p0HalfF = 0.0f;
  float p1HalfF = 0.0f;

  for (int i = 0; i < static_cast<int>(samplesPerHalf); ++i) {
    const int base = i * static_cast<int>(tdmSlotsPerSample);

    // 24-bit ADC samples are MSB-aligned inside 32-bit TDM words; arithmetic >> 8 sign-extends
    // Slot 0 = IN1 (0 deg), Slot 1 = IN2 (90 deg), Slot 2 = IN3 (45 deg), Slot 3 = IN4 (135 deg)
    int32_t raw0Ch0 = static_cast<int32_t>(osd0Ptr[base + 0]) >> 8;
    int32_t raw0Ch1 = static_cast<int32_t>(osd0Ptr[base + 1]) >> 8;
    int32_t raw0Ch2 = static_cast<int32_t>(osd0Ptr[base + 2]) >> 8;
    int32_t raw0Ch3 = static_cast<int32_t>(osd0Ptr[base + 3]) >> 8;

    int32_t raw1Ch0 = static_cast<int32_t>(osd1Ptr[base + 0]) >> 8;
    int32_t raw1Ch1 = static_cast<int32_t>(osd1Ptr[base + 1]) >> 8;
    int32_t raw1Ch2 = static_cast<int32_t>(osd1Ptr[base + 2]) >> 8;
    int32_t raw1Ch3 = static_cast<int32_t>(osd1Ptr[base + 3]) >> 8;

    int32_t rawPeak = 0;
    if (activeOSDSelect != OSDSelect::osd1) {
      rawPeak = std::max({rawPeak, std::abs(raw0Ch0), std::abs(raw0Ch1)});
      if (!fourPhaseMode) {
        rawPeak = std::max({rawPeak, std::abs(raw0Ch2), std::abs(raw0Ch3)});
      }
    }
    if (activeOSDSelect != OSDSelect::osd0) {
      rawPeak = std::max({rawPeak, std::abs(raw1Ch0), std::abs(raw1Ch1)});
      if (!fourPhaseMode) {
        rawPeak = std::max({rawPeak, std::abs(raw1Ch2), std::abs(raw1Ch3)});
      }
    }
    if (rawPeak > maxPeak) {
      maxPeak = rawPeak;
    }

    double c0Ch0 = static_cast<double>(raw0Ch0);
    double c0Ch1 = static_cast<double>(raw0Ch1);
    double c0Ch2 = static_cast<double>(raw0Ch2);
    double c0Ch3 = static_cast<double>(raw0Ch3);

    double c1Ch0 = static_cast<double>(raw1Ch0);
    double c1Ch1 = static_cast<double>(raw1Ch1);
    double c1Ch2 = static_cast<double>(raw1Ch2);
    double c1Ch3 = static_cast<double>(raw1Ch3);

    double i0 = 0.0;
    double q0 = 0.0;
    double i1 = 0.0;
    double q1 = 0.0;

    // Ascending phase sampling (0, 45, 90, 135 deg) produces cos(dPhi + theta_k),
    // so IN2 (90 deg) = -sin(dPhi); negate Q so I + jQ = e^{+j * dPhi} (+df = above LO).
    if (fourPhaseMode) {
      i0 = c0Ch0;
      q0 = -c0Ch1;
      i1 = c1Ch0;
      q1 = -c1Ch1;
    } else {
      i0 = c0Ch0 + invSqrt2 * (c0Ch2 - c0Ch3);
      q0 = -(c0Ch1 + invSqrt2 * (c0Ch2 + c0Ch3));
      i1 = c1Ch0 + invSqrt2 * (c1Ch2 - c1Ch3);
      q1 = -(c1Ch1 + invSqrt2 * (c1Ch2 + c1Ch3));
    }

    float s0IF = 0.0f;
    float s0QF = 0.0f;
    float s1IF = 0.0f;
    float s1QF = 0.0f;

    if (offsetActive) {
      if (dsp.pgaSched0.stepsLeft > 0) {
        if (dsp.pgaSched0.delaySamples > 0) {
          --dsp.pgaSched0.delaySamples;
        } else {
          scaleOsd0Notches(dsp.pgaSched0.stepScaleD, dsp.pgaSched0.stepScaleF);
          --dsp.pgaSched0.stepsLeft;
          pgaSteppedInHalf = true;
        }
      }
      if (dsp.pgaSched1.stepsLeft > 0) {
        if (dsp.pgaSched1.delaySamples > 0) {
          --dsp.pgaSched1.delaySamples;
        } else {
          scaleOsd1Notches(dsp.pgaSched1.stepScaleD, dsp.pgaSched1.stepScaleF);
          --dsp.pgaSched1.stepsLeft;
        }
      }

      double cos2 = locCos * locCos - locSin * locSin;
      double sin2 = 2.0 * locCos * locSin;

      // Primary 2-stage double-precision LO notches and FLL block accumulator
      applyComplexNotch2(i0, q0, cos2, sin2, dsp.n0Pos1, dsp.n0Pos2, loNotchAlpha, &blkRe, &blkIm);
      applyComplexNotch2(i1, q1, cos2, -sin2, dsp.n1Neg1, dsp.n1Neg2, loNotchAlpha);

      // Cast post-LO-notch residuals to single precision for outer notches, shifts, and combine
      float f0I = static_cast<float>(i0);
      float f0Q = static_cast<float>(q0);
      float f1I = static_cast<float>(i1);
      float f1Q = static_cast<float>(q1);
      float locCosF = static_cast<float>(locCos);
      float locSinF = static_cast<float>(locSin);
      float cos2F = static_cast<float>(cos2);
      float sin2F = static_cast<float>(sin2);
      float cos4F = cos2F * cos2F - sin2F * sin2F;
      float sin4F = 2.0f * cos2F * sin2F;

      applyComplexNotch1F(f0I, f0Q, cos2F, -sin2F, dsp.n0Neg, spurNotchAlphaF);
      applyComplexNotch1F(f0I, f0Q, cos4F, sin4F, dsp.n0H2Pos, spurNotchAlphaF);
      applyComplexNotch1F(f0I, f0Q, cos4F, -sin4F, dsp.n0H2Neg, spurNotchAlphaF);

      applyComplexNotch1F(f1I, f1Q, cos2F, sin2F, dsp.n1Pos, spurNotchAlphaF);
      applyComplexNotch1F(f1I, f1Q, cos4F, sin4F, dsp.n1H2Pos, spurNotchAlphaF);
      applyComplexNotch1F(f1I, f1Q, cos4F, -sin4F, dsp.n1H2Neg, spurNotchAlphaF);

      // Shift OSD0 DOWN by offsetHz: (I + jQ) * (cos - j*sin)
      s0IF = f0I * locCosF + f0Q * locSinF;
      s0QF = f0Q * locCosF - f0I * locSinF;

      // Shift OSD1 UP by offsetHz: (I + jQ) * (cos + j*sin)
      s1IF = f1I * locCosF - f1Q * locSinF;
      s1QF = f1Q * locCosF + f1I * locSinF;

      double nextCos = locCos * locDeltaCos - locSin * locDeltaSin;
      double nextSin = locSin * locDeltaCos + locCos * locDeltaSin;
      locCos = nextCos;
      locSin = nextSin;
    } else {
      s0IF = static_cast<float>(i0);
      s0QF = static_cast<float>(q0);
      s1IF = static_cast<float>(i1);
      s1QF = static_cast<float>(q1);
    }

    corrHalfReF += s0IF * s1IF + s0QF * s1QF;
    corrHalfImF += s0QF * s1IF - s0IF * s1QF;
    p0HalfF += s0IF * s0IF + s0QF * s0QF;
    p1HalfF += s1IF * s1IF + s1QF * s1QF;

    float combIF = 0.0f;
    float combQF = 0.0f;
    if (activeOSDSelect == OSDSelect::osd0) {
      combIF = s0IF;
      combQF = s0QF;
    } else if (activeOSDSelect == OSDSelect::osd1) {
      combIF = s1IF;
      combQF = s1QF;
    } else {
      float s1RotIF = s1IF * locAlignCosF - s1QF * locAlignSinF;
      float s1RotQF = s1QF * locAlignCosF + s1IF * locAlignSinF;
      combIF = (s0IF + s1RotIF) * 0.5f;
      combQF = (s0QF + s1RotQF) * 0.5f;
    }

    if (fourPhaseMode) {
      combIF *= fourPhaseGainNormF;
      combQF *= fourPhaseGainNormF;
    }

    int32_t finalI = roundClamp24(combIF);
    int32_t finalQ = roundClamp24(combQF);

    int32_t outPeak = std::max(std::abs(finalI), std::abs(finalQ));
    if (outPeak > maxPeak) {
      maxPeak = outPeak;
    }

    samplePayload[i * 2 + 0] = finalI;
    samplePayload[i * 2 + 1] = finalQ;
  }

  double rotMag = std::sqrt(locCos * locCos + locSin * locSin);
  if (rotMag > 0.0) {
    dsp.rotCos = locCos / rotMag;
    dsp.rotSin = locSin / rotMag;
  } else {
    dsp.rotCos = 1.0;
    dsp.rotSin = 0.0;
  }

  // Update clock-ratio FLL from +2*offsetHz LO bleed tone in OSD0
  if (offsetActive && !pgaSteppedInHalf) {
    double curMagSq = blkRe * blkRe + blkIm * blkIm;
    if (dsp.fllPrevValid &&
        curMagSq > fllMinBlkMagSq &&
        dsp.fllPrevMagSq > fllMinBlkMagSq &&
        curMagSq > (fllMagRatioMin * dsp.fllPrevMagSq) &&
        curMagSq < (fllMagRatioMax * dsp.fllPrevMagSq)) {
      double crossRe = blkRe * dsp.fllPrevRe + blkIm * dsp.fllPrevIm;
      double crossIm = blkIm * dsp.fllPrevRe - blkRe * dsp.fllPrevIm;
      double dPhi = std::atan2(crossIm, crossRe);
      if (std::abs(dPhi) < fllMaxStepRad) {
        double errRatio = dPhi / (halfLenD * 2.0 * dsp.nominalOmega1);
        double gain = (dsp.fllLockedCount < fllAcquireHalves) ? fllAcquireGain : fllTrackGain;
        dsp.clkRatioErr = std::clamp(dsp.clkRatioErr + gain * errRatio, -fllMaxClkRatioErr, fllMaxClkRatioErr);
        ++dsp.fllLockedCount;
        updateShiftDelta();
      }
    }
    dsp.fllPrevRe = blkRe;
    dsp.fllPrevIm = blkIm;
    dsp.fllPrevMagSq = curMagSq;
    dsp.fllPrevValid = true;
  } else {
    dsp.fllPrevValid = false;
  }

  // Update adaptive OSD0/OSD1 complex phase alignment
  double corrHalfRe = static_cast<double>(corrHalfReF);
  double corrHalfIm = static_cast<double>(corrHalfImF);
  double p0Half = static_cast<double>(p0HalfF);
  double p1Half = static_cast<double>(p1HalfF);
  dsp.phaseCorrRe += phaseAvgAlpha * (corrHalfRe - dsp.phaseCorrRe);
  dsp.phaseCorrIm += phaseAvgAlpha * (corrHalfIm - dsp.phaseCorrIm);
  dsp.phaseP0Avg += phaseAvgAlpha * (p0Half - dsp.phaseP0Avg);
  dsp.phaseP1Avg += phaseAvgAlpha * (p1Half - dsp.phaseP1Avg);
  if (dsp.phaseWarmupHalves < phaseFullWarmupHalves) {
    ++dsp.phaseWarmupHalves;
  }

  double corrMagSq = dsp.phaseCorrRe * dsp.phaseCorrRe + dsp.phaseCorrIm * dsp.phaseCorrIm;
  double denom = dsp.phaseP0Avg * dsp.phaseP1Avg;
  double cohSq = (denom > 1.0) ? (corrMagSq / denom) : 0.0;
  if (cohSq > 1.0) {
    cohSq = 1.0;
  }

  bool canSlew =
    ((dsp.phaseWarmupHalves >= phaseFastWarmupHalves) && (cohSq >= phaseFastCohSqThresh)) ||
    ((dsp.phaseWarmupHalves >= phaseFullWarmupHalves) && (cohSq >= phaseSteadyCohSqThresh));

  if (canSlew) {
    double corrMag = std::sqrt(corrMagSq);
    if (corrMag > 1.0) {
      double tgtCos = dsp.phaseCorrRe / corrMag;
      double tgtSin = dsp.phaseCorrIm / corrMag;
      double sinDiff = tgtSin * dsp.alignCos - tgtCos * dsp.alignSin;
      double cosDiff = tgtCos * dsp.alignCos + tgtSin * dsp.alignSin;
      double dAng = std::atan2(sinDiff, cosDiff);
      double stepAng = phaseSlewAlpha * dAng;
      double stepCos = std::cos(stepAng);
      double stepSin = std::sin(stepAng);
      double nextAlignCos = dsp.alignCos * stepCos - dsp.alignSin * stepSin;
      double nextAlignSin = dsp.alignSin * stepCos + dsp.alignCos * stepSin;
      double nextMag = std::sqrt(nextAlignCos * nextAlignCos + nextAlignSin * nextAlignSin);
      if (nextMag > 0.0) {
        dsp.alignCos = nextAlignCos / nextMag;
        dsp.alignSin = nextAlignSin / nextMag;
      }
    }
  }

  lastClockErrPpm = static_cast<float>(dsp.clkRatioErr * 1.0e6);
  lastPhaseAlignDeg = static_cast<float>(std::atan2(dsp.alignSin, dsp.alignCos) * radToDeg);
  lastPhaseCoherence = static_cast<float>(std::sqrt(cohSq));

  if (maxPeak >= adcClipThreshold) {
    header->flags |= IQPacketHeader::FLAG_ADC_CLIP;
  }

  header->finalize();
  k_busy_wait(tempUsbSubmitDelayUs);

  if (USBManager::isHostConfigured()) {
    int err = USBManager::submitStreamPacket(targetBuf, packetSize);
    if (err != 0) {
      ++usbTxErrCount;
      ++totalOverruns;
    } else {
      ++usbTxOkCount;
    }
  }

  lastPeakSample = maxPeak;
  AGCManager::processReflex(maxPeak);

  atomic_val_t reqManualPga = atomic_set(&pendingManualPga, -1);
  if (reqManualPga >= 0) {
    pendingManualPgaOk = applyPGAGainTimed(static_cast<uint8_t>(reqManualPga), halfIndex);
    k_sem_give(&pgaDoneSem);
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
  stats.rawStream = rawStreamEnabled;
  stats.osdSelect = static_cast<uint8_t>(currentOSDSelect);
  stats.clockErrPpm = lastClockErrPpm;
  stats.phaseAlignDeg = lastPhaseAlignDeg;
  stats.phaseCoherence = lastPhaseCoherence;
  return stats;
}

} // namespace nexrx
