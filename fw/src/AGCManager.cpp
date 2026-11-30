#include "AGCManager.hpp"
#include <zephyr/logging/log.h>
#include <cmath>
#include <algorithm>
#include "OSDCapture.hpp"
#include "TLV320ADC5140.hpp"
#include "FrontEndDriver.hpp"

LOG_MODULE_DECLARE(nexrx_main, LOG_LEVEL_INF);

namespace nexrx {

AGCManager::Mode AGCManager::currentMode = Mode::MANUAL;
int32_t AGCManager::currentPGACode = 0;
int32_t AGCManager::currentAttenDB = 0;

namespace {

constexpr float minNetGainDB = -45.0f;
constexpr float maxNetGainDB = 42.0f;
constexpr float attenStepDB = 3.0f;
constexpr float minGainUpdateStepDB = 1.0f;
constexpr float fullScalePeakF = 8388607.0f;

// RF AGC overload-protection window (deadband avoids +/-1 dB hunting on steady LO bleed)
constexpr float agcUpdateRateHz =
  static_cast<float>(OSDCapture::sampleRateHz) / static_cast<float>(OSDCapture::samplesPerHalf);
constexpr float attackThreshDB = -6.0f;
constexpr float releaseThreshDB = -12.0f;
constexpr float attackStepGain = 0.5f;

constexpr float fastDecayGain = 0.02f;
constexpr float fastMaxReleaseDBPerSec = 20.0f;
constexpr float fastMaxReleaseDBPerHalf = fastMaxReleaseDBPerSec / agcUpdateRateHz;
constexpr uint32_t fastHangHalves = static_cast<uint32_t>(0.200f * agcUpdateRateHz);

constexpr float medDecayGain = 0.005f;
constexpr float medMaxReleaseDBPerSec = 6.0f;
constexpr float medMaxReleaseDBPerHalf = medMaxReleaseDBPerSec / agcUpdateRateHz;
constexpr uint32_t medHangHalves = static_cast<uint32_t>(0.500f * agcUpdateRateHz);

constexpr float slowDecayGain = 0.001f;
constexpr float slowMaxReleaseDBPerSec = 2.0f;
constexpr float slowMaxReleaseDBPerHalf = slowMaxReleaseDBPerSec / agcUpdateRateHz;
constexpr uint32_t slowHangHalves = static_cast<uint32_t>(1.500f * agcUpdateRateHz);

// Gentle upward ramp when engaging RF AGC from MANUAL mode
constexpr float engageMaxReleaseDBPerSec = 4.0f;
constexpr float engageMaxReleaseDBPerHalf = engageMaxReleaseDBPerSec / agcUpdateRateHz;
constexpr uint32_t engageInitialHangHalves = static_cast<uint32_t>(0.150f * agcUpdateRateHz);

/* Internal Gain State (in dB) */
float virtualGainDB = 0.0f;
float lastPeakDB = -100.0f;
uint32_t hangHalvesRemaining = 0u;
bool engageRampActive = false;

} // namespace

void AGCManager::init() {
  currentMode = Mode::MANUAL;
  currentPGACode = 0;
  currentAttenDB = 0;
  virtualGainDB = 0.0f;
  hangHalvesRemaining = 0u;
  engageRampActive = false;
}

void AGCManager::setMode(Mode mode) {
  if (currentMode == Mode::MANUAL && mode != Mode::MANUAL) {
    virtualGainDB = static_cast<float>(TLV320ADC5140::getPGAGain()) -
                    static_cast<float>(FrontEndDriver::getAttenuation());
    virtualGainDB = std::clamp(virtualGainDB, minNetGainDB, maxNetGainDB);
    engageRampActive = true;
    hangHalvesRemaining = engageInitialHangHalves;
  } else if (mode == Mode::MANUAL) {
    engageRampActive = false;
    hangHalvesRemaining = 0u;
  } else {
    hangHalvesRemaining = 0u;
  }
  currentMode = mode;
  LOG_INF("AGC: Mode set to %d", static_cast<int>(mode));
}

void AGCManager::processReflex(int32_t peakValue) {
  if (currentMode == Mode::MANUAL) {
    return;
  }

  /* 1. Convert peak to dBFS */
  float peakDB = 20.0f * std::log10(static_cast<float>(std::max(1, std::abs(peakValue))) / fullScalePeakF);
  lastPeakDB = peakDB;

  /* 2. Select hang duration and release dynamics for active mode */
  uint32_t hangDuration = slowHangHalves;
  float decayGain = slowDecayGain;
  float maxReleaseStep = slowMaxReleaseDBPerHalf;
  if (currentMode == Mode::FAST) {
    hangDuration = fastHangHalves;
    decayGain = fastDecayGain;
    maxReleaseStep = fastMaxReleaseDBPerHalf;
  } else if (currentMode == Mode::MEDIUM) {
    hangDuration = medHangHalves;
    decayGain = medDecayGain;
    maxReleaseStep = medMaxReleaseDBPerHalf;
  }

  /* 3. Deadband + hang attack/decay logic */
  if (peakDB > attackThreshDB) {
    virtualGainDB -= (peakDB - attackThreshDB) * attackStepGain;
    hangHalvesRemaining = hangDuration;
    engageRampActive = false;
  } else if (peakDB > releaseThreshDB) {
    // Inside [-12, -6] dBFS deadband: hold gain steady and refresh hang timer
    hangHalvesRemaining = hangDuration;
    engageRampActive = false;
  } else if (hangHalvesRemaining > 0u) {
    --hangHalvesRemaining;
  } else {
    float effectiveMaxRelease = engageRampActive ? std::min(maxReleaseStep, engageMaxReleaseDBPerHalf) : maxReleaseStep;
    float releaseStep = std::min((releaseThreshDB - peakDB) * decayGain, effectiveMaxRelease);
    virtualGainDB += releaseStep;
    if (virtualGainDB >= maxNetGainDB) {
      engageRampActive = false;
    }
  }

  /* 4. Clamp to hardware limits ([-45 dB atten .. +42 dB PGA]) */
  virtualGainDB = std::clamp(virtualGainDB, minNetGainDB, maxNetGainDB);

  /* 5. Update Hardware if gain diverges from live hardware by >= 1.0 dB */
  float hwNetGainDB = static_cast<float>(TLV320ADC5140::getPGAGain()) -
                      static_cast<float>(FrontEndDriver::getAttenuation());
  if (std::abs(virtualGainDB - hwNetGainDB) >= minGainUpdateStepDB) {
    setTotalGain(virtualGainDB);
  }
}

void AGCManager::setTotalGain(float totalGainDB) {
  float clampedGain = std::clamp(totalGainDB, minNetGainDB, maxNetGainDB);
  int32_t newAtten = 0;
  int32_t newPGA = 0;

  if (clampedGain >= 0.0f) {
    newAtten = 0;
    newPGA = std::clamp(static_cast<int32_t>(std::lround(clampedGain)),
                        0,
                        static_cast<int32_t>(TLV320ADC5140::MAX_GAIN_DB));
  } else {
    int32_t steps = static_cast<int32_t>(std::ceil((-clampedGain) / attenStepDB));
    newAtten = std::clamp(steps * static_cast<int32_t>(attenStepDB), 0, 45);
    newPGA = std::clamp(static_cast<int32_t>(std::lround(clampedGain + static_cast<float>(newAtten))),
                        0,
                        static_cast<int32_t>(TLV320ADC5140::MAX_GAIN_DB));
  }

  currentAttenDB = newAtten;
  currentPGACode = newPGA;

  applyHardwareGain();
}

void AGCManager::applyHardwareGain() {
  if (currentAttenDB != FrontEndDriver::getAttenuation()) {
    FrontEndDriver::setAttenuation(currentAttenDB);
  }
  if (currentPGACode != static_cast<int32_t>(TLV320ADC5140::getPGAGain())) {
    OSDCapture::setPGAGain(static_cast<uint8_t>(currentPGACode));
  }
}

} // namespace nexrx
