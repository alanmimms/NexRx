#pragma once

#include "USBDeviceHandle.hpp"
#include "WireProtocol.hpp"
#include "transport/Transport.hpp"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace nexrx {

/**
 * @brief RPCTransport implementation over the NexRx Vendor Control Bulk OUT/IN
 *        endpoints using ControlPacketHeader + CRC-16 + seqId correlation.
 */
class USBControlClient : public RPCTransport {
public:
  explicit USBControlClient(std::shared_ptr<USBDeviceHandle> handle);
  ~USBControlClient() override;

  USBControlClient(const USBControlClient&) = delete;
  USBControlClient& operator=(const USBControlClient&) = delete;

  bool connect() override;
  void disconnect() override;
  [[nodiscard]] bool isConnected() const override;
  [[nodiscard]] std::string name() const override;

  Result<std::vector<uint8_t>> sendRequest(
    std::span<const uint8_t> request,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{1000}
  ) override;

  Result<std::vector<uint8_t>> receiveRequest(
    std::chrono::milliseconds timeout = std::chrono::milliseconds{1000}
  ) override;

  TransportError sendResponse(std::span<const uint8_t> response) override;

private:
  std::shared_ptr<USBDeviceHandle> usbHandle;
  std::mutex ioMutex;
  ControlFrameAccumulator<32768> rxAccum;
  std::deque<std::pair<ControlPacketHeader, std::vector<uint8_t>>> rxQueue;
  std::atomic<uint32_t> txSeqId{1u};
  std::atomic<bool> active{false};
};

} // namespace nexrx
