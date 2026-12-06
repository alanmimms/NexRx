#pragma once

#include "WireProtocol.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace nexrx {

/**
 * @brief Lock-free-producer / background-writer recorder for 8-channel raw
 *        ADC I/Q streams into 32-bit signed PCM WAV files with RIFF metadata.
 */
class RawIQRecorder {
public:
  static constexpr uint32_t numChannels = IQPacketHeader::RAW8_CHANNELS;
  static constexpr size_t maxFramesPerSlot = 256u;
  static constexpr size_t ringSlotCount = 512u;
  static constexpr size_t fileBufBytes = 256u * 1024u;

  enum class State : uint8_t {
    idle = 0,
    recording = 1,
    saved = 2,
    error = 3
  };

  struct Status {
    State state = State::idle;
    bool active = false;
    double elapsedSec = 0.0;
    double targetSec = 0.0;
    uint64_t framesWritten = 0;
    uint64_t targetFrames = 0;
    uint64_t droppedPackets = 0;
    uint64_t queueOverruns = 0;
    uint32_t fwOverrunDelta = 0;
    char filePath[256] = {};
    char errorMsg[128] = {};
  };

  RawIQRecorder();
  ~RawIQRecorder();

  RawIQRecorder(const RawIQRecorder&) = delete;
  RawIQRecorder& operator=(const RawIQRecorder&) = delete;

  /** @brief Opens a timestamped WAV file in CWD and starts the writer thread. */
  bool start(double durationSec, uint32_t sampleRateHz, const char* metadataText);

  /** @brief Stops recording (draining queued packets) and finalizes the WAV file. */
  void stop();

  /** @brief Aborts recording with an error message and removes any empty WAV file. */
  void abortWithError(const char* errMsg);

  /** @brief Enqueues a raw 8-channel packet from the USB stream callback thread. */
  void onRawPacket(const IQPacketHeader& hdr, const int32_t* samples);

  [[nodiscard]] bool isRecording() const { return recording.load(std::memory_order_acquire); }
  bool consumeCompletionNotice();
  [[nodiscard]] Status getStatus() const;

private:
  struct PacketSlot {
    uint32_t frameCount = 0;
    int32_t samples[maxFramesPerSlot * numChannels] = {};
  };

  void writerLoop();
  bool buildUniqueFilename(char* outPath, size_t outSize);
  static void writeLE16(uint8_t* dst, uint16_t val);
  static void writeLE32(uint8_t* dst, uint32_t val);
  static void buildWavHeader(uint8_t (&hdr)[44],
                             uint32_t sampleRateHz,
                             uint32_t riffSize,
                             uint32_t dataSize);
  void finalizeFile(bool writeOk);

  std::vector<PacketSlot> ring;
  std::vector<uint8_t> fileBuf;
  int32_t pcmScratch[maxFramesPerSlot * numChannels] = {};

  mutable std::mutex ringMutex;
  std::condition_variable ringCv;
  size_t ringHead = 0;
  size_t ringTail = 0;

  std::thread writerThread;
  std::atomic<bool> recording{false};
  std::atomic<bool> stopRequested{false};
  std::atomic<bool> abortRequested{false};
  std::atomic<bool> completionNotice{false};

  std::FILE* outFile = nullptr;
  uint32_t activeSampleRateHz = 96000u;
  uint64_t targetFrames = 0;
  uint64_t framesWritten = 0;

  bool firstPacket = true;
  uint32_t lastSequence = 0;
  uint32_t firstFwOverruns = 0;
  uint32_t lastFwOverruns = 0;
  uint64_t droppedPackets = 0;
  uint64_t queueOverruns = 0;

  char metadataBuf[512] = {};
  char activeFilePath[256] = {};
  char activeErrorMsg[128] = {};
  State currentState = State::idle;
};

} // namespace nexrx
