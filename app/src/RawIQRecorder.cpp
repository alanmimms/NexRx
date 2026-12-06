#include "RawIQRecorder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>

namespace nexrx {

RawIQRecorder::RawIQRecorder()
  : ring(ringSlotCount),
    fileBuf(fileBufBytes) {}

RawIQRecorder::~RawIQRecorder() {
  stop();
}

void RawIQRecorder::writeLE16(uint8_t* dst, uint16_t val) {
  dst[0] = static_cast<uint8_t>(val & 0xFFu);
  dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

void RawIQRecorder::writeLE32(uint8_t* dst, uint32_t val) {
  dst[0] = static_cast<uint8_t>(val & 0xFFu);
  dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
  dst[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

void RawIQRecorder::buildWavHeader(uint8_t (&hdr)[44],
                                   uint32_t sampleRateHz,
                                   uint32_t riffSize,
                                   uint32_t dataSize) {
  constexpr uint16_t pcmFormat = 1u;
  constexpr uint16_t bitsPerSample = 32u;
  constexpr uint16_t blockAlign = static_cast<uint16_t>(numChannels * sizeof(int32_t));
  const uint32_t byteRate = sampleRateHz * static_cast<uint32_t>(blockAlign);

  std::memcpy(hdr + 0, "RIFF", 4);
  writeLE32(hdr + 4, riffSize);
  std::memcpy(hdr + 8, "WAVE", 4);
  std::memcpy(hdr + 12, "fmt ", 4);
  writeLE32(hdr + 16, 16u);
  writeLE16(hdr + 20, pcmFormat);
  writeLE16(hdr + 22, static_cast<uint16_t>(numChannels));
  writeLE32(hdr + 24, sampleRateHz);
  writeLE32(hdr + 28, byteRate);
  writeLE16(hdr + 32, blockAlign);
  writeLE16(hdr + 34, bitsPerSample);
  std::memcpy(hdr + 36, "data", 4);
  writeLE32(hdr + 40, dataSize);
}

bool RawIQRecorder::buildUniqueFilename(char* outPath, size_t outSize) {
  std::time_t now = std::time(nullptr);
  std::tm localTm{};
  localtime_r(&now, &localTm);

  char stamp[32];
  if (std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &localTm) == 0) {
    std::snprintf(stamp, sizeof(stamp), "nexrx-raw");
  }

  std::snprintf(outPath, outSize, "%s.wav", stamp);
  std::FILE* probe = std::fopen(outPath, "rb");
  if (probe == nullptr) {
    return true;
  }
  std::fclose(probe);

  for (int suffix = 1; suffix < 100; ++suffix) {
    std::snprintf(outPath, outSize, "%s-%d.wav", stamp, suffix);
    probe = std::fopen(outPath, "rb");
    if (probe == nullptr) {
      return true;
    }
    std::fclose(probe);
  }
  return false;
}

bool RawIQRecorder::start(double durationSec, uint32_t sampleRateHz, const char* metadataText) {
  stop();

  if (durationSec <= 0.0 || sampleRateHz == 0u) {
    return false;
  }

  char pathBuf[256] = {};
  if (!buildUniqueFilename(pathBuf, sizeof(pathBuf))) {
    std::lock_guard<std::mutex> lock(ringMutex);
    currentState = State::error;
    std::snprintf(activeErrorMsg, sizeof(activeErrorMsg), "Could not allocate unique filename");
    return false;
  }

  std::FILE* fp = std::fopen(pathBuf, "wb");
  if (fp == nullptr) {
    std::lock_guard<std::mutex> lock(ringMutex);
    currentState = State::error;
    std::snprintf(activeErrorMsg, sizeof(activeErrorMsg), "Failed to open %s", pathBuf);
    return false;
  }

  std::setvbuf(fp, reinterpret_cast<char*>(fileBuf.data()), _IOFBF, fileBuf.size());

  uint8_t placeholderHdr[44];
  buildWavHeader(placeholderHdr, sampleRateHz, 36u, 0u);
  if (std::fwrite(placeholderHdr, 1, sizeof(placeholderHdr), fp) != sizeof(placeholderHdr)) {
    std::fclose(fp);
    std::lock_guard<std::mutex> lock(ringMutex);
    currentState = State::error;
    std::snprintf(activeErrorMsg, sizeof(activeErrorMsg), "Failed to write WAV header");
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(ringMutex);
    outFile = fp;
    activeSampleRateHz = sampleRateHz;
    targetFrames = static_cast<uint64_t>(std::llround(durationSec * static_cast<double>(sampleRateHz)));
    framesWritten = 0;
    ringHead = 0;
    ringTail = 0;
    firstPacket = true;
    lastSequence = 0;
    firstFwOverruns = 0;
    lastFwOverruns = 0;
    droppedPackets = 0;
    queueOverruns = 0;
    std::snprintf(activeFilePath, sizeof(activeFilePath), "%s", pathBuf);
    activeErrorMsg[0] = '\0';
    if (metadataText != nullptr) {
      std::snprintf(metadataBuf, sizeof(metadataBuf), "%s", metadataText);
    } else {
      metadataBuf[0] = '\0';
    }
    currentState = State::recording;
  }

  stopRequested.store(false, std::memory_order_release);
  abortRequested.store(false, std::memory_order_release);
  completionNotice.store(false, std::memory_order_release);
  recording.store(true, std::memory_order_release);

  writerThread = std::thread(&RawIQRecorder::writerLoop, this);
  std::cout << "[RawDump] Recording " << durationSec << "s (8ch, " << sampleRateHz
            << " Hz, 32-bit PCM) -> " << pathBuf << std::endl;
  return true;
}

void RawIQRecorder::stop() {
  stopRequested.store(true, std::memory_order_release);
  ringCv.notify_all();
  if (writerThread.joinable()) {
    writerThread.join();
  }
  recording.store(false, std::memory_order_release);
}

void RawIQRecorder::abortWithError(const char* errMsg) {
  {
    std::lock_guard<std::mutex> lock(ringMutex);
    std::snprintf(activeErrorMsg, sizeof(activeErrorMsg), "%s",
                  (errMsg != nullptr) ? errMsg : "Recording aborted");
  }
  abortRequested.store(true, std::memory_order_release);
  stop();
}

void RawIQRecorder::onRawPacket(const IQPacketHeader& hdr, const int32_t* samples) {
  if (!recording.load(std::memory_order_acquire) || samples == nullptr) {
    return;
  }
  if (hdr.streamId != IQPacketHeader::STREAM_RAW_OSD8 ||
      hdr.frameCount == 0u ||
      hdr.frameCount > maxFramesPerSlot) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(ringMutex);
    if (!recording.load(std::memory_order_relaxed)) {
      return;
    }

    if (!firstPacket) {
      const uint32_t expectedSeq = lastSequence + 1u;
      if (hdr.sequence > expectedSeq) {
        droppedPackets += static_cast<uint64_t>(hdr.sequence - expectedSeq);
      }
    } else {
      firstPacket = false;
      firstFwOverruns = hdr.overrunCount;
    }
    lastSequence = hdr.sequence;
    lastFwOverruns = hdr.overrunCount;

    const size_t nextHead = (ringHead + 1u) % ringSlotCount;
    if (nextHead == ringTail) {
      ++queueOverruns;
      return;
    }

    PacketSlot& slot = ring[ringHead];
    slot.frameCount = hdr.frameCount;
    const size_t sampleCount = static_cast<size_t>(hdr.frameCount) * numChannels;
    std::memcpy(slot.samples, samples, sampleCount * sizeof(int32_t));
    ringHead = nextHead;
  }
  ringCv.notify_one();
}

void RawIQRecorder::writerLoop() {
  bool writeOk = true;

  while (true) {
    uint32_t chunkFrames = 0;
    {
      std::unique_lock<std::mutex> lock(ringMutex);
      ringCv.wait(lock, [this]() {
        return (ringHead != ringTail) || stopRequested.load(std::memory_order_acquire);
      });

      if (ringHead == ringTail) {
        if (stopRequested.load(std::memory_order_acquire)) {
          break;
        }
        continue;
      }

      if (framesWritten >= targetFrames) {
        ringTail = ringHead;
        break;
      }

      const PacketSlot& slot = ring[ringTail];
      const uint64_t remaining = targetFrames - framesWritten;
      chunkFrames = static_cast<uint32_t>(std::min<uint64_t>(slot.frameCount, remaining));
      const size_t sampleCount = static_cast<size_t>(chunkFrames) * numChannels;
      for (int i = 0; i < static_cast<int>(sampleCount); ++i) {
        pcmScratch[i] = static_cast<int32_t>(static_cast<uint32_t>(slot.samples[i]) << 8);
      }
      ringTail = (ringTail + 1u) % ringSlotCount;
    }

    if (chunkFrames > 0u) {
      const size_t sampleCount = static_cast<size_t>(chunkFrames) * numChannels;
      const size_t written = std::fwrite(pcmScratch, sizeof(int32_t), sampleCount, outFile);
      if (written != sampleCount) {
        writeOk = false;
        std::lock_guard<std::mutex> lock(ringMutex);
        std::snprintf(activeErrorMsg, sizeof(activeErrorMsg), "Disk write error");
        break;
      }
      std::lock_guard<std::mutex> lock(ringMutex);
      framesWritten += chunkFrames;
      if (framesWritten >= targetFrames) {
        break;
      }
    }
  }

  recording.store(false, std::memory_order_release);
  const bool aborted = abortRequested.load(std::memory_order_acquire);
  finalizeFile(writeOk && !aborted);
  if (!aborted) {
    completionNotice.store(true, std::memory_order_release);
  }
}

void RawIQRecorder::finalizeFile(bool writeOk) {
  std::FILE* fp = nullptr;
  uint32_t sampleRate = 96000u;
  uint64_t totalFrames = 0;
  uint64_t drops = 0;
  uint64_t ovr = 0;
  uint32_t fwDelta = 0;
  char pathCopy[256] = {};
  char metaCopy[512] = {};

  {
    std::lock_guard<std::mutex> lock(ringMutex);
    fp = outFile;
    outFile = nullptr;
    sampleRate = activeSampleRateHz;
    totalFrames = framesWritten;
    drops = droppedPackets;
    ovr = queueOverruns;
    fwDelta = (lastFwOverruns >= firstFwOverruns) ? (lastFwOverruns - firstFwOverruns) : 0u;
    std::snprintf(pathCopy, sizeof(pathCopy), "%s", activeFilePath);
    std::snprintf(metaCopy, sizeof(metaCopy), "%s", metadataBuf);
    currentState = writeOk ? State::saved : State::error;
  }

  if (fp == nullptr) {
    return;
  }

  if (abortRequested.load(std::memory_order_acquire) && totalFrames == 0u) {
    std::fclose(fp);
    if (pathCopy[0] != '\0') {
      std::remove(pathCopy);
    }
    return;
  }

  char icmtBuf[1024];
  std::snprintf(
    icmtBuf,
    sizeof(icmtBuf),
    "NexRx DVT5b 8ch Raw ADC | fs=%u | fmt=s32le(24<<8) | "
    "ch=OSD0_0,OSD0_90,OSD0_45,OSD0_135,OSD1_0,OSD1_90,OSD1_45,OSD1_135 | "
    "%s | frames=%llu droppedPkts=%llu queueOvr=%llu fwOvrDelta=%u",
    sampleRate,
    metaCopy,
    static_cast<unsigned long long>(totalFrames),
    static_cast<unsigned long long>(drops),
    static_cast<unsigned long long>(ovr),
    fwDelta
  );

  const uint32_t icmtLen = static_cast<uint32_t>(std::strlen(icmtBuf) + 1u);
  const uint32_t icmtPad = icmtLen & 1u;
  const uint32_t listPayloadSize = 4u + 8u + icmtLen + icmtPad;

  uint8_t listHdr[16];
  std::memcpy(listHdr + 0, "LIST", 4);
  writeLE32(listHdr + 4, listPayloadSize);
  std::memcpy(listHdr + 8, "INFO", 4);
  std::memcpy(listHdr + 12, "ICMT", 4);

  uint8_t icmtLenBytes[4];
  writeLE32(icmtLenBytes, icmtLen);

  bool metaOk = (std::fwrite(listHdr, 1, sizeof(listHdr), fp) == sizeof(listHdr)) &&
                (std::fwrite(icmtLenBytes, 1, sizeof(icmtLenBytes), fp) == sizeof(icmtLenBytes)) &&
                (std::fwrite(icmtBuf, 1, icmtLen, fp) == icmtLen);
  if (metaOk && icmtPad != 0u) {
    const uint8_t zeroPad = 0u;
    metaOk = (std::fwrite(&zeroPad, 1, 1, fp) == 1u);
  }

  const uint32_t dataSize = static_cast<uint32_t>(totalFrames * numChannels * sizeof(int32_t));
  const uint32_t listChunkTotal = metaOk ? (8u + listPayloadSize) : 0u;
  const uint32_t riffSize = 4u + 24u + 8u + dataSize + listChunkTotal;

  uint8_t finalHdr[44];
  buildWavHeader(finalHdr, sampleRate, riffSize, dataSize);
  if (std::fseek(fp, 0, SEEK_SET) == 0) {
    std::fwrite(finalHdr, 1, sizeof(finalHdr), fp);
  }
  std::fflush(fp);
  std::fclose(fp);

  const double sec = (sampleRate > 0u)
                       ? (static_cast<double>(totalFrames) / static_cast<double>(sampleRate))
                       : 0.0;
  std::cout << "[RawDump] Saved " << pathCopy << " (" << totalFrames << " frames, "
            << sec << "s, drops=" << drops << ", queueOvr=" << ovr
            << ", fwOvr=" << fwDelta << ")" << std::endl;
}

bool RawIQRecorder::consumeCompletionNotice() {
  return completionNotice.exchange(false, std::memory_order_acq_rel);
}

RawIQRecorder::Status RawIQRecorder::getStatus() const {
  std::lock_guard<std::mutex> lock(ringMutex);
  Status s{};
  s.state = currentState;
  s.active = recording.load(std::memory_order_acquire);
  s.framesWritten = framesWritten;
  s.targetFrames = targetFrames;
  s.elapsedSec = (activeSampleRateHz > 0u)
                   ? (static_cast<double>(framesWritten) / static_cast<double>(activeSampleRateHz))
                   : 0.0;
  s.targetSec = (activeSampleRateHz > 0u)
                  ? (static_cast<double>(targetFrames) / static_cast<double>(activeSampleRateHz))
                  : 0.0;
  s.droppedPackets = droppedPackets;
  s.queueOverruns = queueOverruns;
  s.fwOverrunDelta = (lastFwOverruns >= firstFwOverruns) ? (lastFwOverruns - firstFwOverruns) : 0u;
  std::snprintf(s.filePath, sizeof(s.filePath), "%s", activeFilePath);
  std::snprintf(s.errorMsg, sizeof(s.errorMsg), "%s", activeErrorMsg);
  return s;
}

} // namespace nexrx
