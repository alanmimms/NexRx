#pragma once

#include <stdint.h>
#include <zephyr/kernel.h>
#include "IQPacketHeader.hpp"

namespace nexrx {

class OSDCapture {
public:
  enum class OSDSelect : uint8_t {
    both = 0u,
    osd0 = 1u,
    osd1 = 2u
  };

  static constexpr uint32_t sampleRateHz = 96000u;
  static constexpr size_t samplesPerHalf = 192; /* 2.0 ms at 96 ksps -> 500 pkt/s, 1568 B/pkt */
  static constexpr size_t tdmSlotsPerSample = 4; /* 4 differential channels per OSD */
  static constexpr size_t channelCount = 2;      /* Interleaved I/Q */
  static constexpr size_t rawChannelCount = 8;   /* 4 TDM slots x 2 OSDs */
  static constexpr size_t packetSize = sizeof(IQPacketHeader) + (samplesPerHalf * channelCount * sizeof(int32_t));
  static constexpr size_t rawPacketSize = sizeof(IQPacketHeader) + (samplesPerHalf * rawChannelCount * sizeof(int32_t));

  static void init();
  static void start();
  static void stop();
  static void setFourPhaseMode(bool fourPhase);
  static void setVFOOffsetHz(uint32_t offsetHz);
  static void notifyRetune();
  static void setOSDSelect(OSDSelect sel);
  static OSDSelect getOSDSelect();
  static void setRawStreamEnabled(bool enabled);
  static bool isRawStreamEnabled();
  static bool setPGAGain(uint8_t gainDB);

  static void onDMABufferComplete(uint8_t halfIndex);

  struct CaptureStats {
    uint32_t dmaHalfCount;
    uint32_t usbTxOk;
    uint32_t usbTxErr;
    uint32_t overruns;
    uint32_t sequence;
    int32_t lastPeak;
    uint32_t rawWord0;
    uint32_t rawWord1;
    uint32_t sai2BCr1;
    uint32_t sai2BSr;
    uint32_t sai2ACr1;
    uint32_t sai2ASr;
    bool streaming;
    bool rawStream;
    uint8_t osdSelect;
    float clockErrPpm;
    float phaseAlignDeg;
    float phaseCoherence;
  };

  static uint32_t getOverrunCount();
  static uint32_t getSequence();
  static bool isStreaming() { return streamingActive; }
  static CaptureStats getStats();

private:
  static void configurePll3AndSai2Clocks();
  static void configureSai2Pins();
  static void configureSai2Peripherals();
  static void configureDmaStreams();

  static void pumpThread(void*, void*, void*);
  static void processHalf(uint8_t halfIndex);

  static_assert(sizeof(IQPacketHeader) % alignof(int32_t) == 0u,
                "IQPacketHeader size must preserve int32_t payload alignment");
  alignas(32) static uint8_t usbBufferA[rawPacketSize];
  alignas(32) static uint8_t usbBufferB[rawPacketSize];

  static uint32_t currentSequence;
  static uint32_t rawSequence;
  static uint32_t totalOverruns;
  static bool streamingActive;
  static volatile bool rawStreamEnabled;
  static volatile bool rawStreamResetPending;
  static bool fourPhaseMode;
  static volatile uint32_t targetOffsetHz;
  static volatile bool retunePending;
  static OSDSelect currentOSDSelect;
};

} // namespace nexrx
