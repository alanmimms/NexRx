#pragma once

#include <zephyr/kernel.h>
#include <zephyr/usb/usbd.h>
#include <stdint.h>
#include "WireProtocol.hpp"

namespace nexrx {

class USBManager {
public:
  static void init();

  /**
   * @brief Submits a framed IQPacketHeader + samples packet to the high-speed
   *        Vendor Stream Bulk IN endpoint.
   * @param data Pointer to the framed IQ packet.
   * @param len Byte length of the packet.
   * @return 0 on success, negative error code otherwise.
   */
  static int submitStreamPacket(const uint8_t* data, size_t len);

  /**
   * @brief Waits for a complete, CRC-verified control request packet on the
   *        Vendor Control Bulk OUT endpoint.
   */
  static bool receiveControlPacket(ControlPacketHeader& hdrOut,
                                   uint8_t* payloadOut,
                                   size_t maxPayloadLen,
                                   k_timeout_t timeout);

  /**
   * @brief Sends a correlated ControlPacketHeader + payload response on the
   *        Vendor Control Bulk IN endpoint.
   */
  static int sendControlPacket(const ControlPacketHeader& hdr,
                               const uint8_t* payload);

  /**
   * @brief Returns true when the Vendor interface is enabled by the USB host.
   */
  struct USBStats {
    bool hostConfigured;
    uint8_t vendorIf;
    uint8_t epStreamIn;
    uint8_t epCtrlOut;
    uint8_t epCtrlIn;
    uint32_t streamTxOk;
    uint32_t streamTxErr;
    uint32_t ctrlRxPackets;
    uint32_t ctrlTxPackets;
    uint32_t ctrlTxErr;
    uint32_t ctrlCrcErrors;
    uint32_t ctrlResyncs;
  };

  static bool isHostConfigured();
  static USBStats getStats();

  // NexRx vendor/device from pidcodes.github.com.
  static constexpr uint16_t vendor = 0x1209;
  static constexpr uint16_t device = 0x4E75;

private:
  static struct usbd_context* usbCtx;
};

} // namespace nexrx
