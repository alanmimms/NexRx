#pragma once

#include "Control.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nexrx {

/* Standard CRC-16-CCITT (poly 0x1021, init 0xFFFF) */
constexpr uint16_t computeCRC16(const uint8_t* data, size_t len) {
  if (data == nullptr || len == 0) {
    return 0u;
  }
  uint16_t crc = 0xFFFFu;
  for (int i = 0; i < static_cast<int>(len); ++i) {
    crc ^= static_cast<uint16_t>(data[i]) << 8;
    for (int bit = 0; bit < 8; ++bit) {
      constexpr uint16_t poly = 0x1021u;
      crc = (crc & 0x8000u) ? static_cast<uint16_t>((crc << 1) ^ poly)
                            : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

/* Extract the uint32 opcode (element 0) from a CBOR command array, or 0 if not present */
inline uint32_t extractCBOROpcode(const uint8_t* data, size_t len) {
  if (data == nullptr || len < 2u) {
    return 0u;
  }
  uint8_t major = data[0] >> 5;
  if (major != 4u) {
    return 0u;
  }
  uint8_t addInfo = data[0] & 0x1Fu;
  size_t pos = 1u;
  if (addInfo == 24u) {
    pos = 2u;
  } else if (addInfo == 25u) {
    pos = 3u;
  } else if (addInfo > 27u && addInfo != 31u) {
    return 0u;
  }
  if (pos >= len) {
    return 0u;
  }
  uint8_t elemType = data[pos];
  if ((elemType >> 5) != 0u) {
    return 0u;
  }
  uint8_t elemInfo = elemType & 0x1Fu;
  if (elemInfo < 24u) {
    return elemInfo;
  }
  if (elemInfo == 24u && pos + 1u < len) {
    return data[pos + 1u];
  }
  if (elemInfo == 25u && pos + 2u < len) {
    return (static_cast<uint32_t>(data[pos + 1u]) << 8) | data[pos + 2u];
  }
  if (elemInfo == 26u && pos + 4u < len) {
    return (static_cast<uint32_t>(data[pos + 1u]) << 24) |
           (static_cast<uint32_t>(data[pos + 2u]) << 16) |
           (static_cast<uint32_t>(data[pos + 3u]) << 8) |
           static_cast<uint32_t>(data[pos + 4u]);
  }
  return 0u;
}

/* Control & Telemetry Request/Response Packet Header (28 bytes) */
struct ControlPacketHeader {
  static constexpr uint32_t MAGIC = makeControlId("NXRC");
  static constexpr uint16_t VERSION = 1u;
  static constexpr uint16_t FLAG_RESPONSE = (1u << 0);
  static constexpr uint16_t FLAG_ERROR = (1u << 1);
  static constexpr uint32_t MAX_PAYLOAD_LEN = 16384u;

  uint32_t magic;        /* "NXRC" */
  uint16_t version;      /* 1 */
  uint16_t flags;        /* Bit 0: Response, Bit 1: Error */
  uint32_t seqId;        /* Monotonic correlation sequence ID */
  uint32_t opcode;       /* 4-char ASCII command opcode */
  int32_t status;        /* 0 = OK, non-zero = error code */
  uint32_t payloadLen;   /* Byte length of following payload */
  uint16_t payloadCRC16; /* CRC-16-CCITT over payload bytes */
  uint16_t headerCRC16;  /* CRC-16-CCITT over header bytes prior to headerCRC16 */

  uint16_t computeHeaderCRC() const {
    return computeCRC16(reinterpret_cast<const uint8_t*>(this),
                        offsetof(ControlPacketHeader, headerCRC16));
  }

  void finalize(const uint8_t* payload) {
    magic = MAGIC;
    version = VERSION;
    payloadCRC16 = (payloadLen > 0 && payload != nullptr)
                     ? computeCRC16(payload, payloadLen)
                     : 0u;
    headerCRC16 = computeHeaderCRC();
  }

  bool isHeaderValid() const {
    return magic == MAGIC &&
           version == VERSION &&
           payloadLen <= MAX_PAYLOAD_LEN &&
           headerCRC16 == computeHeaderCRC();
  }

  bool isPayloadValid(const uint8_t* payload) const {
    if (payloadLen == 0) {
      return payloadCRC16 == 0u;
    }
    if (payload == nullptr) {
      return false;
    }
    return payloadCRC16 == computeCRC16(payload, payloadLen);
  }
} __attribute__((packed));

static_assert(sizeof(ControlPacketHeader) == 28, "ControlPacketHeader must be 28 bytes");

/* High-Rate I/Q Data Stream Packet Header (32 bytes, 8-byte aligned) */
struct IQPacketHeader {
  static constexpr uint32_t MAGIC = makeControlId("NXRQ");
  static constexpr uint16_t VERSION = 2u;
  static constexpr uint8_t STREAM_BASEBAND_IQ = 0u;
  static constexpr uint8_t STREAM_RAW_OSD8 = 1u;
  static constexpr uint8_t FLAG_FOUR_PHASE = (1u << 0);
  static constexpr uint8_t FLAG_ADC_CLIP = (1u << 1);
  static constexpr uint32_t MAX_FRAMES_PER_PACKET = 1024u;
  static constexpr size_t BYTES_PER_FRAME = 2u * sizeof(int32_t);
  static constexpr size_t RAW8_CHANNELS = 8u;
  static constexpr size_t BYTES_PER_RAW8_FRAME = RAW8_CHANNELS * sizeof(int32_t);

  uint32_t magic;        /* "NXRQ" */
  uint16_t version;      /* 2 */
  uint8_t streamId;      /* 0 = Primary Baseband I/Q, 1 = Raw 8-ch OSD ADC */
  uint8_t flags;         /* Mode & status flags */
  uint32_t sequence;     /* Monotonic packet sequence number */
  uint64_t timestampNS;  /* Nanoseconds since boot/start */
  uint32_t frameCount;   /* Number of frames following */
  uint32_t overrunCount; /* Cumulative MCU/DMA/USB ring overrun count */
  uint16_t payloadCRC16; /* Optional payload CRC-16 (0 when skipped) */
  uint16_t headerCRC16;  /* CRC-16-CCITT over header bytes prior to headerCRC16 */

  size_t bytesPerFrame() const {
    return (streamId == STREAM_RAW_OSD8) ? BYTES_PER_RAW8_FRAME : BYTES_PER_FRAME;
  }

  size_t payloadByteLength() const {
    return static_cast<size_t>(frameCount) * bytesPerFrame();
  }

  uint16_t computeHeaderCRC() const {
    return computeCRC16(reinterpret_cast<const uint8_t*>(this),
                        offsetof(IQPacketHeader, headerCRC16));
  }

  void finalize(const int32_t* payload = nullptr, bool computePayloadCRC = false) {
    magic = MAGIC;
    version = VERSION;
    payloadCRC16 = (computePayloadCRC && frameCount > 0 && payload != nullptr)
                     ? computeCRC16(reinterpret_cast<const uint8_t*>(payload),
                                    payloadByteLength())
                     : 0u;
    headerCRC16 = computeHeaderCRC();
  }

  bool isHeaderValid() const {
    return magic == MAGIC &&
           version == VERSION &&
           (streamId == STREAM_BASEBAND_IQ || streamId == STREAM_RAW_OSD8) &&
           frameCount <= MAX_FRAMES_PER_PACKET &&
           headerCRC16 == computeHeaderCRC();
  }
} __attribute__((packed));

static_assert(sizeof(IQPacketHeader) == 32, "IQPacketHeader must be 32 bytes");

namespace detail {

inline size_t findMagicOffset(const uint8_t* buf, size_t len, uint32_t magic, size_t startOffset) {
  const uint8_t m0 = static_cast<uint8_t>(magic & 0xFFu);
  const uint8_t m1 = static_cast<uint8_t>((magic >> 8) & 0xFFu);
  const uint8_t m2 = static_cast<uint8_t>((magic >> 16) & 0xFFu);
  const uint8_t m3 = static_cast<uint8_t>((magic >> 24) & 0xFFu);
  for (int i = static_cast<int>(startOffset); i + 4 <= static_cast<int>(len); ++i) {
    if (buf[i] == m0 && buf[i + 1] == m1 && buf[i + 2] == m2 && buf[i + 3] == m3) {
      return static_cast<size_t>(i);
    }
  }
  return len;
}

} // namespace detail

/*
 * Stateful byte-stream reassembler for ControlPacketHeader messages.
 * Handles packets split across arbitrary Bulk or TCP reads as well as
 * coalesced transfers.
 */
template<size_t MAX_BUF>
class ControlFrameAccumulator {
public:
  void reset() {
    used = 0;
  }

  uint64_t getCrcErrors() const { return crcErrors; }
  uint64_t getResyncCount() const { return resyncCount; }

  template<typename CALLBACK>
  size_t feed(const uint8_t* data, size_t len, CALLBACK&& onPacket) {
    if (data == nullptr || len == 0) {
      return 0;
    }

    size_t packetsDecoded = 0;
    size_t offset = 0;

    while (offset < len) {
      size_t space = MAX_BUF - used;
      if (space == 0) {
        /* Buffer full without a valid frame; drop 1 byte to resync */
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++resyncCount;
        space = 1;
      }

      size_t toCopy = (len - offset < space) ? (len - offset) : space;
      std::memcpy(buf + used, data + offset, toCopy);
      used += toCopy;
      offset += toCopy;

      packetsDecoded += drain(onPacket);
    }

    return packetsDecoded;
  }

private:
  template<typename CALLBACK>
  size_t drain(CALLBACK&& onPacket) {
    size_t decoded = 0;

    while (used >= sizeof(ControlPacketHeader)) {
      ControlPacketHeader hdr{};
      std::memcpy(&hdr, buf, sizeof(ControlPacketHeader));

      if (!hdr.isHeaderValid()) {
        size_t nextMagic = detail::findMagicOffset(buf, used, ControlPacketHeader::MAGIC, 1);
        if (nextMagic < used) {
          std::memmove(buf, buf + nextMagic, used - nextMagic);
          used -= nextMagic;
        } else {
          /* Keep up to 3 trailing bytes in case MAGIC spans read boundary */
          size_t keep = (used >= 3) ? 3 : used;
          if (used > keep) {
            std::memmove(buf, buf + (used - keep), keep);
            used = keep;
          }
          ++resyncCount;
          break;
        }
        ++resyncCount;
        continue;
      }

      size_t totalLen = sizeof(ControlPacketHeader) + static_cast<size_t>(hdr.payloadLen);
      if (totalLen > MAX_BUF) {
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++crcErrors;
        continue;
      }

      if (used < totalLen) {
        break;
      }

      const uint8_t* payload = buf + sizeof(ControlPacketHeader);
      if (!hdr.isPayloadValid(payload)) {
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++crcErrors;
        continue;
      }

      onPacket(hdr, payload, hdr.payloadLen);
      ++decoded;

      if (used > totalLen) {
        std::memmove(buf, buf + totalLen, used - totalLen);
      }
      used -= totalLen;
    }

    return decoded;
  }

  uint8_t buf[MAX_BUF] = {};
  size_t used = 0;
  uint64_t crcErrors = 0;
  uint64_t resyncCount = 0;
};

/*
 * Stateful byte-stream reassembler for IQPacketHeader messages.
 * Handles packets split across 512-byte USB Bulk packets or coalesced transfers.
 */
template<size_t MAX_BUF>
class IQFrameAccumulator {
public:
  void reset() {
    used = 0;
  }

  uint64_t getCrcErrors() const { return crcErrors; }
  uint64_t getResyncCount() const { return resyncCount; }

  template<typename CALLBACK>
  size_t feed(const uint8_t* data, size_t len, CALLBACK&& onPacket) {
    if (data == nullptr || len == 0) {
      return 0;
    }

    size_t packetsDecoded = 0;
    size_t offset = 0;

    while (offset < len) {
      size_t space = MAX_BUF - used;
      if (space == 0) {
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++resyncCount;
        space = 1;
      }

      size_t toCopy = (len - offset < space) ? (len - offset) : space;
      std::memcpy(buf + used, data + offset, toCopy);
      used += toCopy;
      offset += toCopy;

      packetsDecoded += drain(onPacket);
    }

    return packetsDecoded;
  }

private:
  template<typename CALLBACK>
  size_t drain(CALLBACK&& onPacket) {
    size_t decoded = 0;

    while (used >= sizeof(IQPacketHeader)) {
      IQPacketHeader hdr{};
      std::memcpy(&hdr, buf, sizeof(IQPacketHeader));

      if (!hdr.isHeaderValid()) {
        size_t nextMagic = detail::findMagicOffset(buf, used, IQPacketHeader::MAGIC, 1);
        if (nextMagic < used) {
          std::memmove(buf, buf + nextMagic, used - nextMagic);
          used -= nextMagic;
        } else {
          size_t keep = (used >= 3) ? 3 : used;
          if (used > keep) {
            std::memmove(buf, buf + (used - keep), keep);
            used = keep;
          }
          ++resyncCount;
          break;
        }
        ++resyncCount;
        continue;
      }

      size_t payloadBytes = hdr.payloadByteLength();
      size_t totalLen = sizeof(IQPacketHeader) + payloadBytes;
      if (totalLen > MAX_BUF) {
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++crcErrors;
        continue;
      }

      if (used < totalLen) {
        break;
      }

      const uint8_t* payload = buf + sizeof(IQPacketHeader);
      if (hdr.payloadCRC16 != 0u && computeCRC16(payload, payloadBytes) != hdr.payloadCRC16) {
        std::memmove(buf, buf + 1, used - 1);
        --used;
        ++crcErrors;
        continue;
      }

      onPacket(hdr, reinterpret_cast<const int32_t*>(payload));
      ++decoded;

      if (used > totalLen) {
        std::memmove(buf, buf + totalLen, used - totalLen);
      }
      used -= totalLen;
    }

    return decoded;
  }

  uint8_t buf[MAX_BUF] = {};
  size_t used = 0;
  uint64_t crcErrors = 0;
  uint64_t resyncCount = 0;
};

} // namespace nexrx
