#include "AGCManager.hpp"
#include <zephyr/logging/log.h>
#include <cmath>
#include <algorithm>
#include "TLV320ADC5140.hpp"
#include "FrontEndDriver.hpp"

LOG_MODULE_DECLARE(nexrx_main, LOG_LEVEL_INF);

namespace nexrx {

AGCManager::Mode AGCManager::currentMode = Mode::MANUAL;
float AGCManager::targetHeadroomDB = -15.0f;
int32_t AGCManager::currentPGACode = 0;
int32_t AGCManager::currentAttenDB = 0;

namespace {

constexpr float minNetGainDB = -45.0f;
constexpr float maxNetGainDB = 42.0f;
constexpr float attenStepDB = 3.0f;
constexpr float minGainUpdateStepDB = 1.0f;

/* Internal Gain State (in dB) */
float virtualGainDB = 0.0f;
float lastPeakDB = -100.0f;

} // namespace

void AGCManager::init() {
  currentMode = Mode::MANUAL;
  currentPGACode = 0;
  currentAttenDB = 0;
  virtualGainDB = 0.0f;
}

void AGCManager::setMode(Mode mode) {
  if (currentMode == Mode::MANUAL && mode != Mode::MANUAL) {
    virtualGainDB = static_cast<float>(TLV320ADC5140::getPGAGain()) -
                    static_cast<float>(FrontEndDriver::getAttenuation());
    virtualGainDB = std::clamp(virtualGainDB, minNetGainDB, maxNetGainDB);
  }
  currentMode = mode;
  LOG_INF("AGC: Mode set to %d", static_cast<int>(mode));
}

void AGCManager::processReflex(int32_t peakValue) {
  if (currentMode == Mode::MANUAL) {
    return;
  }

  /* 1. Convert peak to dBFS */
  float peakDB = 20.0f * std::log10(std::max(1, std::abs(peakValue)) / 8388607.0f);
  lastPeakDB = peakDB;

  /* 2. Calculate Error relative to target headroom */
  float error = peakDB - targetHeadroomDB;

  /* 3. Apply Attack/Decay Timing */
  if (error > 0) {
    /* ATTACK: Drop gain fast */
    virtualGainDB -= error * 0.5f;
  } else {
    /* DECAY: Increase gain slowly based on mode */
    float decayFactor = 0.001f;
    if (currentMode == Mode::FAST) {
      decayFactor = 0.05f;
    }
    if (currentMode == Mode::MEDIUM) {
      decayFactor = 0.01f;
    }
    virtualGainDB -= error * decayFactor;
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
    TLV320ADC5140::setPGAGain(static_cast<uint8_t>(currentPGACode));
  }
}

} // namespace nexrx
