#include "USBControlClient.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>

namespace nexrx {

USBControlClient::USBControlClient(std::shared_ptr<USBDeviceHandle> handle)
  : usbHandle(std::move(handle)) {
}

USBControlClient::~USBControlClient() {
  disconnect();
}

bool USBControlClient::connect() {
  if (!usbHandle || !usbHandle->isOpen()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(ioMutex);
  rxAccum.reset();
  rxQueue.clear();
  active.store(true);
  return true;
}

void USBControlClient::disconnect() {
  active.store(false);
}

bool USBControlClient::isConnected() const {
  return active.load() && usbHandle && usbHandle->isOpen();
}

std::string USBControlClient::name() const {
  return usbHandle ? ("USB Control (" + usbHandle->deviceLabel() + ")") : "USB Control";
}

Result<std::vector<uint8_t>> USBControlClient::sendRequest(
  std::span<const uint8_t> request,
  std::chrono::milliseconds timeout
) {
  std::lock_guard<std::mutex> lock(ioMutex);
  if (!isConnected()) {
    return {{}, TransportError::NotConnected};
  }

  const uint32_t reqSeq = txSeqId.fetch_add(1u);
  ControlPacketHeader reqHdr{};
  reqHdr.flags = 0u;
  reqHdr.seqId = reqSeq;
  reqHdr.opcode = extractCBOROpcode(request.data(), request.size());
  reqHdr.status = 0;
  reqHdr.payloadLen = static_cast<uint32_t>(request.size());
  reqHdr.finalize(request.data());

  const size_t totalLen = sizeof(ControlPacketHeader) + request.size();
  std::vector<uint8_t> txBuf(totalLen);
  std::memcpy(txBuf.data(), &reqHdr, sizeof(ControlPacketHeader));
  if (!request.empty()) {
    std::memcpy(txBuf.data() + sizeof(ControlPacketHeader), request.data(), request.size());
  }

  libusb_device_handle* raw = usbHandle->rawHandle();
  const uint8_t epOut = usbHandle->ctrlOutEndpoint();
  const uint8_t epIn = usbHandle->ctrlInEndpoint();
  const int timeoutMs = std::max(100, static_cast<int>(timeout.count()));

  size_t sent = 0u;
  while (sent < txBuf.size()) {
    int actual = 0;
    int err = libusb_bulk_transfer(raw, epOut, txBuf.data() + sent,
                                   static_cast<int>(txBuf.size() - sent),
                                   &actual, timeoutMs);
    if (err != LIBUSB_SUCCESS && !(err == LIBUSB_ERROR_TIMEOUT && actual > 0)) {
      std::cerr << "[USB Ctrl] Bulk OUT failed: " << libusb_error_name(err) << std::endl;
      return {{}, (err == LIBUSB_ERROR_TIMEOUT) ? TransportError::Timeout : TransportError::IOError};
    }
    sent += static_cast<size_t>(actual);
  }

  // Send zero-length packet when total payload length is an exact multiple of MPS
  uint16_t outMps = usbHandle->ctrlOutMps();
  if (outMps > 0u && (txBuf.size() % outMps) == 0u) {
    int actual = 0;
    libusb_bulk_transfer(raw, epOut, nullptr, 0, &actual, timeoutMs);
  }

  auto tryPopMatching = [&]() -> std::optional<std::vector<uint8_t>> {
    while (!rxQueue.empty()) {
      auto item = std::move(rxQueue.front());
      rxQueue.pop_front();
      if (item.first.seqId != reqSeq) {
        continue;
      }
      return std::move(item.second);
    }
    return std::nullopt;
  };

  if (auto matched = tryPopMatching()) {
    return {std::move(*matched), TransportError::None};
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  uint8_t rxChunk[2048];

  while (true) {
    auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now());
    if (remainingMs.count() <= 0) {
      return {{}, TransportError::Timeout};
    }

    int sliceMs = std::min(50, static_cast<int>(remainingMs.count()));
    int actual = 0;
    int err = libusb_bulk_transfer(raw, epIn, rxChunk, sizeof(rxChunk), &actual, sliceMs);
    if (actual > 0) {
      rxAccum.feed(rxChunk, static_cast<size_t>(actual),
        [&](const ControlPacketHeader& hdr, const uint8_t* payload, size_t payloadLen) {
          std::vector<uint8_t> vec;
          if (payloadLen > 0u && payload != nullptr) {
            vec.assign(payload, payload + payloadLen);
          }
          rxQueue.emplace_back(hdr, std::move(vec));
        });

      if (auto matched = tryPopMatching()) {
        return {std::move(*matched), TransportError::None};
      }
    }

    if (err != LIBUSB_SUCCESS && err != LIBUSB_ERROR_TIMEOUT) {
      if (err == LIBUSB_ERROR_NO_DEVICE || err == LIBUSB_ERROR_IO) {
        active.store(false);
        return {{}, TransportError::Closed};
      }
      return {{}, TransportError::IOError};
    }
  }
}

Result<std::vector<uint8_t>> USBControlClient::receiveRequest(std::chrono::milliseconds) {
  return {{}, TransportError::Other};
}

TransportError USBControlClient::sendResponse(std::span<const uint8_t>) {
  return TransportError::Other;
}

} // namespace nexrx
