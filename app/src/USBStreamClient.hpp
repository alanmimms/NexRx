#pragma once

#include "USBDeviceHandle.hpp"
#include "WireProtocol.hpp"
#include "transport/IQFrame.hpp"
#include "transport/Transport.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace nexrx {

/**
 * @brief High-speed async Bulk IN stream receiver keeping 16 libusb_transfer
 *        buffers continuously queued and reassembling IQPacketHeader frames.
 */
class USBStreamClient : public StreamTransport {
public:
  using RawPacketCallback = std::function<void(const IQPacketHeader&, const int32_t*)>;

  static constexpr int numAsyncTransfers = 16;
  static constexpr int transferBufferBytes = 16384;

  USBStreamClient(std::shared_ptr<USBDeviceHandle> handle, size_t receiveBufferSize = 65536);
  ~USBStreamClient() override;

  USBStreamClient(const USBStreamClient&) = delete;
  USBStreamClient& operator=(const USBStreamClient&) = delete;

  bool connect() override;
  void disconnect() override;
  [[nodiscard]] bool isConnected() const override;
  [[nodiscard]] std::string name() const override;

  TransportError write(const IQFrame&) override { return TransportError::Other; }
  TransportError writeBatch(std::span<const IQFrame>) override { return TransportError::Other; }

  Result<IQFrame> read(
    std::chrono::milliseconds timeout = std::chrono::milliseconds{100}
  ) override;

  Result<std::vector<IQFrame>> readBatch(
    size_t maxFrames,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{100}
  ) override;

  [[nodiscard]] size_t available() const override;
  [[nodiscard]] size_t capacity() const override { return receiveBuffer.size(); }
  void clear() override;

  [[nodiscard]] uint64_t packetsReceived() const override { return packetsReceivedCount.load(); }
  [[nodiscard]] uint64_t framesReceived() const override { return framesReceivedCount.load(); }
  [[nodiscard]] uint64_t framesDropped() const override { return framesDroppedCount.load(); }
  [[nodiscard]] uint64_t bufferOverruns() const override { return bufferOverrunsCount.load(); }

  void setRawPacketCallback(RawPacketCallback cb);

private:
  struct TransferSlot {
    USBStreamClient* owner = nullptr;
    libusb_transfer* transfer = nullptr;
    std::vector<uint8_t> buffer;
    bool inFlight = false;
  };

  static void LIBUSB_CALL transferCallback(libusb_transfer* xfer);
  void handleTransferComplete(TransferSlot* slot, libusb_transfer* xfer);
  void handleDecodedPacket(const IQPacketHeader& hdr, const int32_t* samples);

  std::shared_ptr<USBDeviceHandle> usbHandle;
  std::vector<IQFrame> receiveBuffer;
  std::atomic<size_t> writePos{0};
  std::atomic<size_t> readPos{0};

  TransferSlot slots[numAsyncTransfers];
  IQFrameAccumulator<65536> iqAccum;
  std::mutex transferMutex;
  std::condition_variable transferCv;
  int inFlightCount = 0;
  std::atomic<bool> running{false};

  uint32_t lastSequence = 0u;
  bool firstPacket = true;

  std::atomic<uint64_t> packetsReceivedCount{0};
  std::atomic<uint64_t> framesReceivedCount{0};
  std::atomic<uint64_t> framesDroppedCount{0};
  std::atomic<uint64_t> bufferOverrunsCount{0};

  std::mutex rawCallbackMutex;
  RawPacketCallback rawPacketCallback;
};

} // namespace nexrx
