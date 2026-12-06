#include "USBStreamClient.hpp"
#include <iostream>

namespace nexrx {

USBStreamClient::USBStreamClient(std::shared_ptr<USBDeviceHandle> handle, size_t receiveBufferSize)
  : usbHandle(std::move(handle)) {
  receiveBuffer.resize(receiveBufferSize);
}

USBStreamClient::~USBStreamClient() {
  disconnect();
}

bool USBStreamClient::connect() {
  if (!usbHandle || !usbHandle->isOpen()) {
    return false;
  }
  if (running.load()) {
    return true;
  }

  iqAccum.reset();
  firstPacket = true;
  lastSequence = 0u;
  readPos.store(0u);
  writePos.store(0u);

  libusb_device_handle* raw = usbHandle->rawHandle();
  const uint8_t epIn = usbHandle->streamInEndpoint();

  running.store(true);

  std::lock_guard<std::mutex> lock(transferMutex);
  inFlightCount = 0;

  for (int i = 0; i < numAsyncTransfers; ++i) {
    slots[i].owner = this;
    slots[i].buffer.assign(transferBufferBytes, 0u);
    slots[i].transfer = libusb_alloc_transfer(0);
    if (slots[i].transfer == nullptr) {
      std::cerr << "[USB Stream] Failed to allocate transfer slot " << i << std::endl;
      break;
    }

    libusb_fill_bulk_transfer(
      slots[i].transfer,
      raw,
      epIn,
      slots[i].buffer.data(),
      static_cast<int>(slots[i].buffer.size()),
      &USBStreamClient::transferCallback,
      &slots[i],
      500
    );

    int err = libusb_submit_transfer(slots[i].transfer);
    if (err != LIBUSB_SUCCESS) {
      std::cerr << "[USB Stream] Initial submit failed on slot " << i
                << ": " << libusb_error_name(err) << std::endl;
      libusb_free_transfer(slots[i].transfer);
      slots[i].transfer = nullptr;
      break;
    }

    slots[i].inFlight = true;
    ++inFlightCount;
  }

  if (inFlightCount == 0) {
    running.store(false);
    return false;
  }

  std::cout << "[USB Stream] Queued " << inFlightCount << " async Bulk IN transfers ("
            << transferBufferBytes << " B each)" << std::endl;
  return true;
}

void USBStreamClient::disconnect() {
  if (!running.exchange(false)) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(transferMutex);
    for (int i = 0; i < numAsyncTransfers; ++i) {
      if (slots[i].transfer != nullptr && slots[i].inFlight) {
        libusb_cancel_transfer(slots[i].transfer);
      }
    }
  }

  {
    std::unique_lock<std::mutex> lock(transferMutex);
    transferCv.wait(lock, [this]() { return inFlightCount == 0; });

    for (int i = 0; i < numAsyncTransfers; ++i) {
      if (slots[i].transfer != nullptr) {
        libusb_free_transfer(slots[i].transfer);
        slots[i].transfer = nullptr;
      }
      slots[i].inFlight = false;
    }
  }
}

bool USBStreamClient::isConnected() const {
  return running.load() && usbHandle && usbHandle->isOpen();
}

std::string USBStreamClient::name() const {
  return "USB Stream Client";
}

void LIBUSB_CALL USBStreamClient::transferCallback(libusb_transfer* xfer) {
  if (xfer == nullptr || xfer->user_data == nullptr) {
    return;
  }
  TransferSlot* slot = static_cast<TransferSlot*>(xfer->user_data);
  if (slot->owner != nullptr) {
    slot->owner->handleTransferComplete(slot, xfer);
  }
}

void USBStreamClient::handleTransferComplete(TransferSlot* slot, libusb_transfer* xfer) {
  bool shouldResubmit = false;

  if (running.load() &&
      (xfer->status == LIBUSB_TRANSFER_COMPLETED || xfer->status == LIBUSB_TRANSFER_TIMED_OUT)) {
    if (xfer->actual_length > 0) {
      iqAccum.feed(xfer->buffer, static_cast<size_t>(xfer->actual_length),
        [this](const IQPacketHeader& hdr, const int32_t* samples) {
          handleDecodedPacket(hdr, samples);
        });
    }
    shouldResubmit = running.load();
  }

  if (shouldResubmit) {
    int err = libusb_submit_transfer(xfer);
    if (err == LIBUSB_SUCCESS) {
      return;
    }
  }

  std::lock_guard<std::mutex> lock(transferMutex);
  slot->inFlight = false;
  if (inFlightCount > 0) {
    --inFlightCount;
  }
  if (inFlightCount == 0) {
    transferCv.notify_all();
  }
}

void USBStreamClient::setRawPacketCallback(RawPacketCallback cb) {
  std::lock_guard<std::mutex> lock(rawCallbackMutex);
  rawPacketCallback = std::move(cb);
}

void USBStreamClient::handleDecodedPacket(const IQPacketHeader& hdr, const int32_t* samples) {
  if (hdr.streamId == IQPacketHeader::STREAM_RAW_OSD8) {
    std::lock_guard<std::mutex> lock(rawCallbackMutex);
    if (rawPacketCallback) {
      rawPacketCallback(hdr, samples);
    }
    return;
  }

  const size_t framesInPacket = hdr.frameCount;
  if (!firstPacket) {
    const uint32_t expectedSeq = lastSequence + 1u;
    if (hdr.sequence > expectedSeq) {
      const uint32_t lostPkts = hdr.sequence - expectedSeq;
      framesDroppedCount += static_cast<uint64_t>(lostPkts) * framesInPacket;
    }
  } else {
    firstPacket = false;
  }
  lastSequence = hdr.sequence;

  const size_t bufCap = receiveBuffer.size();
  size_t w = writePos.load(std::memory_order_relaxed);
  const size_t r = readPos.load(std::memory_order_acquire);

  for (int i = 0; i < static_cast<int>(framesInPacket); ++i) {
    const size_t nextWrite = (w + 1u) % bufCap;
    if (nextWrite == r) {
      ++bufferOverrunsCount;
    } else {
      IQFrame frame;
      frame.sequence = hdr.sequence;
      frame.timestampNS = hdr.timestampNS;
      frame.sample.i = samples[i * 2 + 0];
      frame.sample.q = samples[i * 2 + 1];
      receiveBuffer[w] = frame;
      w = nextWrite;
      ++framesReceivedCount;
    }
  }

  writePos.store(w, std::memory_order_release);
  ++packetsReceivedCount;
}

Result<IQFrame> USBStreamClient::read(std::chrono::milliseconds) {
  const size_t r = readPos.load(std::memory_order_relaxed);
  const size_t w = writePos.load(std::memory_order_acquire);
  if (r == w) {
    return {{}, TransportError::Timeout};
  }
  IQFrame frame = receiveBuffer[r];
  readPos.store((r + 1u) % receiveBuffer.size(), std::memory_order_release);
  return {frame, TransportError::None};
}

Result<std::vector<IQFrame>> USBStreamClient::readBatch(size_t maxFrames, std::chrono::milliseconds) {
  std::vector<IQFrame> batch;
  while (batch.size() < maxFrames) {
    auto res = read(std::chrono::milliseconds{0});
    if (!res.ok()) {
      break;
    }
    batch.push_back(std::move(res.value));
  }
  if (batch.empty()) {
    return {{}, TransportError::Timeout};
  }
  return {std::move(batch), TransportError::None};
}

size_t USBStreamClient::available() const {
  const size_t w = writePos.load(std::memory_order_acquire);
  const size_t r = readPos.load(std::memory_order_acquire);
  if (w >= r) {
    return w - r;
  }
  return receiveBuffer.size() - (r - w);
}

void USBStreamClient::clear() {
  readPos.store(writePos.load(std::memory_order_acquire), std::memory_order_release);
}

} // namespace nexrx
