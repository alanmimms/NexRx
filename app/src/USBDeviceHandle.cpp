#include "USBDeviceHandle.hpp"
#include <cstdio>
#include <iostream>

namespace nexrx {

USBDeviceHandle::~USBDeviceHandle() {
  close();
}

std::shared_ptr<USBDeviceHandle> USBDeviceHandle::open(uint16_t vid, uint16_t pid, std::string* errorOut) {
  std::shared_ptr<USBDeviceHandle> instance(new USBDeviceHandle());
  if (!instance->initAndClaim(vid, pid, errorOut)) {
    return nullptr;
  }
  return instance;
}

bool USBDeviceHandle::initAndClaim(uint16_t vid, uint16_t pid, std::string* errorOut) {
  auto setError = [&](const std::string& msg) {
    if (errorOut != nullptr) {
      *errorOut = msg;
    }
  };

  int err = libusb_init(&usbCtx);
  if (err != LIBUSB_SUCCESS || usbCtx == nullptr) {
    char msg[128];
    std::snprintf(msg, sizeof(msg), "libusb_init failed: %s", libusb_error_name(err));
    setError(msg);
    std::cerr << "[USB] " << msg << std::endl;
    return false;
  }

  libusb_device** devList = nullptr;
  ssize_t devCount = libusb_get_device_list(usbCtx, &devList);
  if (devCount < 0) {
    char msg[128];
    std::snprintf(msg, sizeof(msg), "libusb_get_device_list failed: %s",
                  libusb_error_name(static_cast<int>(devCount)));
    setError(msg);
    close();
    return false;
  }

  bool sawMatchingVidPid = false;

  for (int i = 0; i < static_cast<int>(devCount); ++i) {
    libusb_device* dev = devList[i];
    libusb_device_descriptor desc{};
    if (libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS) {
      continue;
    }
    if (desc.idVendor != vid || desc.idProduct != pid) {
      continue;
    }
    sawMatchingVidPid = true;

    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) != LIBUSB_SUCCESS || cfg == nullptr) {
      if (libusb_get_config_descriptor(dev, 0, &cfg) != LIBUSB_SUCCESS || cfg == nullptr) {
        setError("Failed to read USB config descriptor");
        continue;
      }
    }

    int foundIf = -1;
    uint8_t foundStreamIn = 0u;
    uint8_t foundCtrlOut = 0u;
    uint8_t foundCtrlIn = 0u;
    uint16_t foundStreamMps = 512u;
    uint16_t foundCtrlOutMps = 512u;
    uint16_t foundCtrlInMps = 512u;

    for (int ifIdx = 0; ifIdx < cfg->bNumInterfaces && foundIf < 0; ++ifIdx) {
      const libusb_interface& iface = cfg->interface[ifIdx];
      for (int altIdx = 0; altIdx < iface.num_altsetting; ++altIdx) {
        const libusb_interface_descriptor& alt = iface.altsetting[altIdx];
        if (alt.bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC) {
          continue;
        }

        uint8_t sIn = 0u;
        uint8_t cOut = 0u;
        uint8_t cIn = 0u;
        uint16_t sMps = 512u;
        uint16_t coMps = 512u;
        uint16_t ciMps = 512u;

        for (int epIdx = 0; epIdx < alt.bNumEndpoints; ++epIdx) {
          const libusb_endpoint_descriptor& ep = alt.endpoint[epIdx];
          if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) {
            continue;
          }
          bool isIn = (ep.bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN;
          if (isIn) {
            if (sIn == 0u) {
              sIn = ep.bEndpointAddress;
              sMps = ep.wMaxPacketSize;
            } else if (cIn == 0u) {
              cIn = ep.bEndpointAddress;
              ciMps = ep.wMaxPacketSize;
            }
          } else {
            if (cOut == 0u) {
              cOut = ep.bEndpointAddress;
              coMps = ep.wMaxPacketSize;
            }
          }
        }

        if (sIn != 0u && cOut != 0u && cIn != 0u) {
          foundIf = alt.bInterfaceNumber;
          foundStreamIn = sIn;
          foundCtrlOut = cOut;
          foundCtrlIn = cIn;
          foundStreamMps = sMps;
          foundCtrlOutMps = coMps;
          foundCtrlInMps = ciMps;
          break;
        }
      }
    }

    libusb_free_config_descriptor(cfg);

    if (foundIf < 0) {
      setError("USB Vendor IF (class 0xFF, 3 Bulk EPs) not present in config descriptor");
      continue;
    }

    err = libusb_open(dev, &devHandle);
    if (err != LIBUSB_SUCCESS || devHandle == nullptr) {
      char msg[224];
      std::snprintf(msg, sizeof(msg),
                    "Found %04X:%04X but libusb_open failed: %s%s",
                    vid, pid, libusb_error_name(err),
                    (err == LIBUSB_ERROR_ACCESS) ? " (check /etc/udev/rules.d/99-nexrx.rules & re-plug)" : "");
      setError(msg);
      std::cerr << "[USB] " << msg << std::endl;
      devHandle = nullptr;
      continue;
    }

    err = libusb_claim_interface(devHandle, foundIf);
    if (err != LIBUSB_SUCCESS) {
      char msg[192];
      std::snprintf(msg, sizeof(msg),
                    "libusb_claim_interface(IF %d) failed: %s",
                    foundIf, libusb_error_name(err));
      setError(msg);
      std::cerr << "[USB] " << msg << std::endl;
      libusb_close(devHandle);
      devHandle = nullptr;
      continue;
    }

    vendorIfNum = foundIf;
    ifClaimed = true;
    epStreamIn = foundStreamIn;
    epCtrlOut = foundCtrlOut;
    epCtrlIn = foundCtrlIn;
    epStreamInMps = foundStreamMps;
    epCtrlOutMps = foundCtrlOutMps;
    epCtrlInMps = foundCtrlInMps;

    char labelBuf[96];
    std::snprintf(labelBuf, sizeof(labelBuf),
                  "USB Vendor IF %d (StreamIN=0x%02X, CtrlOUT=0x%02X, CtrlIN=0x%02X)",
                  vendorIfNum, epStreamIn, epCtrlOut, epCtrlIn);
    label = labelBuf;

    eventThreadRunning.store(true);
    eventThread = std::thread(&USBDeviceHandle::eventLoop, this);
    break;
  }

  libusb_free_device_list(devList, 1);

  if (devHandle == nullptr) {
    if (!sawMatchingVidPid && errorOut != nullptr && errorOut->empty()) {
      char msg[96];
      std::snprintf(msg, sizeof(msg), "USB device %04X:%04X not found", vid, pid);
      *errorOut = msg;
    }
    close();
    return false;
  }

  std::cout << "[USB] Claimed " << label << std::endl;
  return true;
}

void USBDeviceHandle::close() {
  eventThreadRunning.store(false);
  if (eventThread.joinable()) {
    eventThread.join();
  }
  if (devHandle != nullptr) {
    if (ifClaimed && vendorIfNum >= 0) {
      libusb_release_interface(devHandle, vendorIfNum);
    }
    libusb_close(devHandle);
    devHandle = nullptr;
  }
  ifClaimed = false;
  vendorIfNum = -1;
  if (usbCtx != nullptr) {
    libusb_exit(usbCtx);
    usbCtx = nullptr;
  }
}

void USBDeviceHandle::eventLoop() {
  while (eventThreadRunning.load()) {
    struct timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 50000;
    int err = libusb_handle_events_timeout_completed(usbCtx, &tv, nullptr);
    if (err != LIBUSB_SUCCESS && err != LIBUSB_ERROR_TIMEOUT && err != LIBUSB_ERROR_INTERRUPTED) {
      if (eventThreadRunning.load()) {
        std::cerr << "[USB] libusb event error: " << libusb_error_name(err) << std::endl;
      }
      break;
    }
  }
}

} // namespace nexrx
