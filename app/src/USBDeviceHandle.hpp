#pragma once

#include <libusb.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace nexrx {

/**
 * @brief Owns an open libusb-1.0 session and claims only the NexRx Vendor Bulk
 *        interface (0xFF), leaving the CDC-ACM serial console interfaces intact.
 */
class USBDeviceHandle {
public:
  static constexpr uint16_t vendorId = 0x1209u;
  static constexpr uint16_t productId = 0x4E75u;

  ~USBDeviceHandle();

  USBDeviceHandle(const USBDeviceHandle&) = delete;
  USBDeviceHandle& operator=(const USBDeviceHandle&) = delete;

  static std::shared_ptr<USBDeviceHandle> open(uint16_t vid = vendorId,
                                               uint16_t pid = productId,
                                               std::string* errorOut = nullptr);

  void close();
  [[nodiscard]] bool isOpen() const { return devHandle != nullptr; }

  libusb_context* context() const { return usbCtx; }
  libusb_device_handle* rawHandle() const { return devHandle; }

  uint8_t streamInEndpoint() const { return epStreamIn; }
  uint8_t ctrlOutEndpoint() const { return epCtrlOut; }
  uint8_t ctrlInEndpoint() const { return epCtrlIn; }

  uint16_t streamInMps() const { return epStreamInMps; }
  uint16_t ctrlOutMps() const { return epCtrlOutMps; }
  uint16_t ctrlInMps() const { return epCtrlInMps; }
  int vendorInterface() const { return vendorIfNum; }
  std::string deviceLabel() const { return label; }

private:
  USBDeviceHandle() = default;

  bool initAndClaim(uint16_t vid, uint16_t pid, std::string* errorOut);
  void eventLoop();

  libusb_context* usbCtx = nullptr;
  libusb_device_handle* devHandle = nullptr;
  int vendorIfNum = -1;
  bool ifClaimed = false;

  uint8_t epStreamIn = 0u;
  uint8_t epCtrlOut = 0u;
  uint8_t epCtrlIn = 0u;
  uint16_t epStreamInMps = 512u;
  uint16_t epCtrlOutMps = 512u;
  uint16_t epCtrlInMps = 512u;
  std::string label;

  std::atomic<bool> eventThreadRunning{false};
  std::thread eventThread;
};

} // namespace nexrx
