/**
 * @file DSPEngine.hpp
 * @brief IQ Signal Processing and Image Rejection
 */

#pragma once

#include <array>
#include <vector>
#include <atomic>
#include <mutex>
#include "transport/IQFrame.hpp"
#include "Demodulator.hpp"
#include "BasebandFilter.hpp"
#include "RateAdaptiveBuffer.hpp"

using namespace nexrx;

struct DSPDiagnostics {
  std::atomic<uint64_t> framesProcessed{0};
  std::atomic<float> signalRms{0.0f};
  std::atomic<float> maxRaw{0.0f};
  std::atomic<float> maxAudio{0.0f};
  std::atomic<float> lmsWeightR{0.0f}; // Magnitude of wA0
  std::atomic<float> lmsWeightI{0.0f}; // Magnitude of wA1
  std::atomic<float> gainErr0{0.0f};
  std::atomic<float> phaseErr0{0.0f};
  std::atomic<float> gainErr1{0.0f};
  std::atomic<float> phaseErr1{0.0f};
  std::atomic<float> gainErr2{0.0f};
  std::atomic<float> phaseErr2{0.0f};
  std::atomic<float> alignPhase0{0.0f};
  std::atomic<float> alignPhase1{0.0f};
};

class DSPEngine {
public:
  static constexpr int FFT_SIZE = 1024;
  static constexpr double inputSampleRate = 96000.0;
  static constexpr double outputAudioRate = 48000.0;

  DSPEngine();

  void processIQFrame(const nexrx::IQFrame& frame);
  void computeSpectrum();
  
  // Property controls
  void setVfo(double freqHz);
  void setOSDOffset(double offsetKhz);
  double getOSDOffset() const { return osdOffsetKhz; }
  void setOsdOffset(double offsetKhz) { setOSDOffset(offsetKhz); }
  double getOsdOffset() const { return getOSDOffset(); }
  void setQsdOffset(double offsetKhz) { setOSDOffset(offsetKhz); }
  double getQsdOffset() const { return getOSDOffset(); }
  void setRfGain(float db) { rfGainDB.store(db); }
  void setLmsMu(float mu) { lmsMu = mu; }
  void setLmsEnabled(bool en) { lmsEnabled.store(en); }
  void setMatrixBypass(bool en) { matrixBypass.store(en); }
  void setModeId(int id);
  int getModeId() const { return static_cast<int>(demod.getMode()); }
  void setTuningOffset(double offsetHz) { tuningOffsetHz = offsetHz; }
  double getTuningOffset() const { return tuningOffsetHz; }
  
  // Calibration
  void setCalibration(int ch, float gainDB, float phaseDeg, float alignR = 1.0f, float alignI = 0.0f);
  void startManualCalibration();
  bool isCalibrating() const { return calibrationActive.load(); }

  // Data access
  std::vector<float> getSpectrumData();
  const DSPDiagnostics& getDiagnostics() const { return dspDiag; }
  RateAdaptiveBuffer<float>& getAudioBuffer() { return audioBuffer; }
  Demodulator& getDemod() { return demod; }
  BasebandFilter& getFilter() { return basebandFilter; }

  // Time Machine Historical Audio Playback
  void seekPlayback(float offsetSec);
  void stopPlayback();
  bool isPlaybackActive() const { return playbackActive.load(); }
  float getPlaybackOffsetSec() const;

private:
  void fftInPlace(float* re, float* im, size_t n);

  // State
  std::mutex spectrumMutex;
  std::vector<float> spectrumData;
  std::vector<float> iqBuffer;
  std::atomic<size_t> iqBufferWritePos{0};

  std::atomic<float> rfGainDB{0.0f};
  double osdOffsetKhz = 12.0;
  double tuningOffsetHz = 0.0;
  double lastK_hz = -1.0;
  double shiftCos = 1.0, shiftSin = 0.0;
  double shiftCos_d = 1.0, shiftSin_d = 0.0;
  double tuneCos = 1.0, tuneSin = 0.0;
  double tuneCos_d = 1.0, tuneSin_d = 0.0;
  double lastTune_hz = -1e9;
  double lastVFOHz = 14.2e6;
  std::atomic<float> lmsMu{0.01f};
  std::atomic<bool> lmsEnabled{true};
  std::atomic<bool> matrixBypass{false};
  std::atomic<bool> calibrationActive{false};
  
  struct OsdCal {
    float gainErrDB = 0.0f;
    float phaseErrDeg = 0.0f;
    float alignR = 1.0f;
    float alignI = 0.0f;
  };
  OsdCal staticCal[2];
  
  // Independent I/Q correction weights for each OSD
  float wIQ0_r = 0, wIQ0_i = 0;
  float wIQ1_r = 0, wIQ1_i = 0;
  
  // Alignment weights (to match OSD0 to OSD1 reference)
  float wA0_r = 1.0f, wA0_i = 0;

  // Accumulators
  float accIQ0_r = 0, accIQ0_i = 0, pIQ0 = 0;
  float accIQ1_r = 0, accIQ1_i = 0, pIQ1 = 0;
  float accA0_r = 0, accA0_i = 0, pA0 = 0;

  uint64_t totalSamplesProcessed = 0;
  uint32_t sampleBlockCounter = 0;

  float dc0_i = 0.0f, dc0_q = 0.0f;
  float dc1_i = 0.0f, dc1_q = 0.0f;

  static constexpr int audioDecimationFactor = static_cast<int>(inputSampleRate / outputAudioRate);

  static constexpr int decimTaps = 25;
  static constexpr int decimBufSize = 32;
  static constexpr int decimBufMask = decimBufSize - 1;

  std::array<float, decimTaps> decimCoeffs{};
  float decimHistoryI[decimBufSize] = {};
  float decimHistoryQ[decimBufSize] = {};
  int decimRingPos = 0;
  int decimPhase = 0;

  Demodulator demod;
  BasebandFilter basebandFilter{48000};
  DSPDiagnostics dspDiag;
  RateAdaptiveBuffer<float> audioBuffer;

  struct PassbandSample {
    float i;
    float q;
  };

  static constexpr size_t passbandHistoryCapacity = static_cast<size_t>(inputSampleRate * 64.0);
  std::vector<PassbandSample> passbandHistoryRing;
  std::atomic<uint64_t> passbandHistoryWritePos{0};
  std::atomic<uint64_t> passbandPlaybackReadPos{0};
  std::atomic<bool> playbackActive{false};
};
