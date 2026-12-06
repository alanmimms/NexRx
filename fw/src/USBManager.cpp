#include "USBManager.hpp"
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/usb/msos_desc.h>
#include <zephyr/usb/usbd.h>
#include <algorithm>
#include <cstdint>
#include <cstring>

LOG_MODULE_REGISTER(USBManager, LOG_LEVEL_INF);

/* USB Device Next Instance - High Speed Composite - StarviewLabs NexRx */
USBD_DEVICE_DEFINE(nexrxUsbDev, DEVICE_DT_GET(DT_CHOSEN(zephyr_udc0)),
                   nexrx::USBManager::vendor, nexrx::USBManager::device);

USBD_DESC_LANG_DEFINE(nexrxLang);
USBD_DESC_MANUFACTURER_DEFINE(nexrxMfg, "Starview Labs");
USBD_DESC_PRODUCT_DEFINE(nexrxProduct, "NexRx SDR");

USBD_CONFIGURATION_DEFINE(nexrxHsConfig, USB_SCD_SELF_POWERED, 100, nullptr);
USBD_CONFIGURATION_DEFINE(nexrxFsConfig, USB_SCD_SELF_POWERED, 100, nullptr);

namespace {

constexpr uintptr_t usbOtgHsBase = DT_REG_ADDR(DT_NODELABEL(usbotg_hs));
constexpr uintptr_t otgDcfgOffset = 0x800U; // RM0433 OTG_DCFG register offset
constexpr uint32_t dcfgXcvrdlyBitPos = 14U; // Transceiver delay for ULPI HS chirp
constexpr uint32_t dcfgXcvrdlyMask = 1UL << dcfgXcvrdlyBitPos;

void enableUlpiXcvrDelay() {
  sys_set_bits(usbOtgHsBase + otgDcfgOffset, dcfgXcvrdlyMask);
}

constexpr uint16_t hsBulkMps = 512U;
constexpr uint16_t fsBulkMps = 64U;

constexpr size_t streamPoolCount = 8U;
constexpr size_t streamPoolBufSize = 6400U; // Fits 32B IQPacketHeader + 192*8*4B (6176B)
constexpr size_t ctrlOutPoolCount = 4U;
constexpr size_t ctrlInPoolCount = 4U;
constexpr size_t ctrlInPoolBufSize = 2048U;
constexpr size_t ctrlAccumBufSize = 8448U; // Fits 28B ControlPacketHeader + >8KB bitstream

UDC_BUF_POOL_DEFINE(iqStreamPool, streamPoolCount, streamPoolBufSize,
                    sizeof(struct udc_buf_info), nullptr);
UDC_BUF_POOL_DEFINE(ctrlOutPool, ctrlOutPoolCount, hsBulkMps,
                    sizeof(struct udc_buf_info), nullptr);
UDC_BUF_POOL_DEFINE(ctrlInPool, ctrlInPoolCount, ctrlInPoolBufSize,
                    sizeof(struct udc_buf_info), nullptr);

struct NexRxVendorDesc {
  struct usb_if_descriptor if0;
  struct usb_ep_descriptor if0StreamInEp;
  struct usb_ep_descriptor if0CtrlOutEp;
  struct usb_ep_descriptor if0CtrlInEp;
  struct usb_ep_descriptor if0HsStreamInEp;
  struct usb_ep_descriptor if0HsCtrlOutEp;
  struct usb_ep_descriptor if0HsCtrlInEp;
  struct usb_desc_header nilDesc;
};

static struct NexRxVendorDesc vendorDesc = {
  .if0 = {
    .bLength = sizeof(struct usb_if_descriptor),
    .bDescriptorType = USB_DESC_INTERFACE,
    .bInterfaceNumber = 0,
    .bAlternateSetting = 0,
    .bNumEndpoints = 3,
    .bInterfaceClass = USB_BCC_VENDOR,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0x01,
    .iInterface = 0,
  },
  .if0StreamInEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x81,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(fsBulkMps),
    .bInterval = 0x00,
  },
  .if0CtrlOutEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x01,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(fsBulkMps),
    .bInterval = 0x00,
  },
  .if0CtrlInEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x82,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(fsBulkMps),
    .bInterval = 0x00,
  },
  .if0HsStreamInEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x81,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(hsBulkMps),
    .bInterval = 0x00,
  },
  .if0HsCtrlOutEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x01,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(hsBulkMps),
    .bInterval = 0x00,
  },
  .if0HsCtrlInEp = {
    .bLength = sizeof(struct usb_ep_descriptor),
    .bDescriptorType = USB_DESC_ENDPOINT,
    .bEndpointAddress = 0x82,
    .bmAttributes = USB_EP_TYPE_BULK,
    .wMaxPacketSize = sys_cpu_to_le16(hsBulkMps),
    .bInterval = 0x00,
  },
  .nilDesc = {
    .bLength = 0,
    .bDescriptorType = 0,
  },
};

const static struct usb_desc_header* vendorFsDesc[] = {
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0StreamInEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0CtrlOutEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0CtrlInEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.nilDesc),
};

const static struct usb_desc_header* vendorHsDesc[] = {
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0HsStreamInEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0HsCtrlOutEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.if0HsCtrlInEp),
  reinterpret_cast<struct usb_desc_header*>(&vendorDesc.nilDesc),
};

/* Windows MS OS 2.0 BOS & Descriptor Set (scoped to Vendor Bulk Interface) */
constexpr uint8_t msos2VendorCode = 0x02U;
constexpr uint32_t msos2WindowsVersion = 0x0A000000UL; // Windows 10/11

// GUID {8E4A6F10-7C2B-4D8A-9E31-5A1B2C3D4E5F}
#define NEXRX_DEVICE_INTERFACE_GUID \
  '{', 0x00, '8', 0x00, 'E', 0x00, '4', 0x00, 'A', 0x00, '6', 0x00, \
  'F', 0x00, '1', 0x00, '0', 0x00, '-', 0x00, '7', 0x00, 'C', 0x00, \
  '2', 0x00, 'B', 0x00, '-', 0x00, '4', 0x00, 'D', 0x00, '8', 0x00, \
  'A', 0x00, '-', 0x00, '9', 0x00, 'E', 0x00, '3', 0x00, '1', 0x00, \
  '-', 0x00, '5', 0x00, 'A', 0x00, '1', 0x00, 'B', 0x00, '2', 0x00, \
  'C', 0x00, '3', 0x00, 'D', 0x00, '4', 0x00, 'E', 0x00, '5', 0x00, \
  'F', 0x00, '}', 0x00, 0x00, 0x00, 0x00, 0x00

struct MsosV2Descriptor {
  struct msosv2_descriptor_set_header header;
  struct msosv2_function_subset_header subsetHeader;
  struct msosv2_compatible_id compatibleId;
  struct msosv2_guids_property guidsProperty;
} __packed;

constexpr uint16_t msosSubsetLength = static_cast<uint16_t>(
  sizeof(struct msosv2_function_subset_header) +
  sizeof(struct msosv2_compatible_id) +
  sizeof(struct msosv2_guids_property)
);

static struct MsosV2Descriptor msosV2Desc = {
  .header = {
    .wLength = sizeof(struct msosv2_descriptor_set_header),
    .wDescriptorType = MS_OS_20_SET_HEADER_DESCRIPTOR,
    .dwWindowsVersion = sys_cpu_to_le32(msos2WindowsVersion),
    .wTotalLength = sizeof(struct MsosV2Descriptor),
  },
  .subsetHeader = {
    .wLength = sizeof(struct msosv2_function_subset_header),
    .wDescriptorType = MS_OS_20_SUBSET_HEADER_FUNCTION,
    .bFirstInterface = 2, // Updated dynamically in nexrxVendorInit
    .bReserved = 0,
    .wSubsetLength = sys_cpu_to_le16(msosSubsetLength),
  },
  .compatibleId = {
    .wLength = sizeof(struct msosv2_compatible_id),
    .wDescriptorType = MS_OS_20_FEATURE_COMPATIBLE_ID,
    .CompatibleID = {'W', 'I', 'N', 'U', 'S', 'B', 0x00, 0x00},
    .SubCompatibleID = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
  },
  .guidsProperty = {
    .wLength = sizeof(struct msosv2_guids_property),
    .wDescriptorType = MS_OS_20_FEATURE_REG_PROPERTY,
    .wPropertyDataType = MS_OS_20_PROPERTY_DATA_REG_MULTI_SZ,
    .wPropertyNameLength = 42,
    .PropertyName = {DEVICE_INTERFACE_GUIDS_PROPERTY_NAME},
    .wPropertyDataLength = 80,
    .bPropertyData = {NEXRX_DEVICE_INTERFACE_GUID},
  },
};

struct BosMsosV2Descriptor {
  struct usb_bos_platform_descriptor platform;
  struct usb_bos_capability_msos cap;
} __packed;

static struct BosMsosV2Descriptor bosMsosV2Desc = {
  .platform = {
    .bLength = sizeof(struct usb_bos_platform_descriptor) +
               sizeof(struct usb_bos_capability_msos),
    .bDescriptorType = USB_DESC_DEVICE_CAPABILITY,
    .bDevCapabilityType = USB_BOS_CAPABILITY_PLATFORM,
    .bReserved = 0,
    /* Microsoft OS 2.0 platform capability UUID D8DD60DF-4589-4CC7-9CD2-659D9E648A9F */
    .PlatformCapabilityUUID = {
      0xDF, 0x60, 0xDD, 0xD8,
      0x89, 0x45,
      0xC7, 0x4C,
      0x9C, 0xD2,
      0x65, 0x9D, 0x9E, 0x64, 0x8A, 0x9F,
    },
  },
  .cap = {
    .dwWindowsVersion = sys_cpu_to_le32(msos2WindowsVersion),
    .wMSOSDescriptorSetTotalLength = sys_cpu_to_le16(sizeof(msosV2Desc)),
    .bMS_VendorCode = msos2VendorCode,
    .bAltEnumCode = 0x00,
  },
};

static const struct usb_bos_capability_lpm bosUsbExtDesc = {
  .bLength = sizeof(struct usb_bos_capability_lpm),
  .bDescriptorType = USB_DESC_DEVICE_CAPABILITY,
  .bDevCapabilityType = USB_BOS_CAPABILITY_EXTENSION,
  .bmAttributes = 0UL,
};

static int msosv2ToHostCb(const struct usbd_context* const ctx,
                           const struct usb_setup_packet* const setup,
                           struct net_buf* const buf) {
  ARG_UNUSED(ctx);
  if (setup->bRequest == msos2VendorCode && setup->wIndex == MS_OS_20_DESCRIPTOR_INDEX) {
    net_buf_add_mem(buf, &msosV2Desc, MIN(net_buf_tailroom(buf), sizeof(msosV2Desc)));
    return 0;
  }
  return -ENOTSUP;
}

USBD_DESC_BOS_DEFINE(nexrxBosUsbExt, sizeof(bosUsbExtDesc), &bosUsbExtDesc);
USBD_DESC_BOS_VREQ_DEFINE(nexrxBosMsosV2, sizeof(bosMsosV2Desc), &bosMsosV2Desc,
                          msos2VendorCode, msosv2ToHostCb, nullptr);

struct VendorClassState {
  struct usbd_class_data* classData;
  atomic_t enabled;
  atomic_t outEngaged;
  nexrx::ControlFrameAccumulator<ctrlAccumBufSize> ctrlAccum;
  struct k_mutex ctrlSlotMutex;
  struct k_sem ctrlRxSem;
  bool ctrlReqPending;
  nexrx::ControlPacketHeader pendingHdr;
  uint8_t pendingPayload[ctrlAccumBufSize];
  volatile uint32_t streamTxOk;
  volatile uint32_t streamTxErr;
  volatile uint32_t ctrlRxPackets;
  volatile uint32_t ctrlTxPackets;
  volatile uint32_t ctrlTxErr;
};

static VendorClassState vendorState = {};

static uint8_t getStreamInEp(struct usbd_class_data* const cData) {
  struct usbd_context* ctx = usbd_class_get_ctx(cData);
  if (usbd_bus_speed(ctx) == USBD_SPEED_HS) {
    return vendorDesc.if0HsStreamInEp.bEndpointAddress;
  }
  return vendorDesc.if0StreamInEp.bEndpointAddress;
}

static uint8_t getCtrlOutEp(struct usbd_class_data* const cData) {
  struct usbd_context* ctx = usbd_class_get_ctx(cData);
  if (usbd_bus_speed(ctx) == USBD_SPEED_HS) {
    return vendorDesc.if0HsCtrlOutEp.bEndpointAddress;
  }
  return vendorDesc.if0CtrlOutEp.bEndpointAddress;
}

static uint8_t getCtrlInEp(struct usbd_class_data* const cData) {
  struct usbd_context* ctx = usbd_class_get_ctx(cData);
  if (usbd_bus_speed(ctx) == USBD_SPEED_HS) {
    return vendorDesc.if0HsCtrlInEp.bEndpointAddress;
  }
  return vendorDesc.if0CtrlInEp.bEndpointAddress;
}

static int submitCtrlOut(struct usbd_class_data* const cData) {
  if (atomic_get(&vendorState.enabled) == 0) {
    return -EPERM;
  }
  if (atomic_cas(&vendorState.outEngaged, 0, 1) == false) {
    return -EBUSY;
  }

  struct net_buf* buf = net_buf_alloc(&ctrlOutPool, K_NO_WAIT);
  if (buf == nullptr) {
    atomic_set(&vendorState.outEngaged, 0);
    return -ENOMEM;
  }

  struct udc_buf_info* bi = udc_get_buf_info(buf);
  bi->ep = getCtrlOutEp(cData);

  int err = usbd_ep_enqueue(cData, buf);
  if (err != 0) {
    net_buf_unref(buf);
    atomic_set(&vendorState.outEngaged, 0);
  }
  return err;
}

static int nexrxVendorRequestHandler(struct usbd_class_data* const cData,
                                     struct net_buf* const buf,
                                     const int err) {
  struct udc_buf_info* bi = udc_get_buf_info(buf);
  const uint8_t ep = bi->ep;

  if (ep == getCtrlOutEp(cData)) {
    atomic_set(&vendorState.outEngaged, 0);
    if (err == 0 && buf->len > 0) {
      vendorState.ctrlAccum.feed(buf->data, buf->len,
        [](const nexrx::ControlPacketHeader& hdr, const uint8_t* payload, size_t payloadLen) {
          k_mutex_lock(&vendorState.ctrlSlotMutex, K_FOREVER);
          vendorState.pendingHdr = hdr;
          size_t copyLen = std::min(payloadLen, sizeof(vendorState.pendingPayload));
          if (copyLen > 0 && payload != nullptr) {
            std::memcpy(vendorState.pendingPayload, payload, copyLen);
          }
          vendorState.ctrlReqPending = true;
          ++vendorState.ctrlRxPackets;
          k_mutex_unlock(&vendorState.ctrlSlotMutex);
          k_sem_give(&vendorState.ctrlRxSem);
        });
    }
    net_buf_unref(buf);
    if (atomic_get(&vendorState.enabled) != 0 && err != -ECONNABORTED) {
      submitCtrlOut(cData);
    }
    return (err == -ECONNABORTED) ? 0 : err;
  }

  net_buf_unref(buf);
  return 0;
}

static void nexrxVendorUpdate(struct usbd_class_data* cData, uint8_t iface, uint8_t alternate) {
  ARG_UNUSED(cData);
  ARG_UNUSED(iface);
  ARG_UNUSED(alternate);
}

static void* nexrxVendorGetDesc(struct usbd_class_data* const cData, const enum usbd_speed speed) {
  ARG_UNUSED(cData);
  if (USBD_SUPPORTS_HIGH_SPEED && speed == USBD_SPEED_HS) {
    return vendorHsDesc;
  }
  return vendorFsDesc;
}

static void nexrxVendorEnable(struct usbd_class_data* const cData) {
  vendorState.classData = cData;
  vendorState.ctrlAccum.reset();
  atomic_set(&vendorState.enabled, 1);
  atomic_set(&vendorState.outEngaged, 0);
  submitCtrlOut(cData);
  LOG_INF("USB Vendor Bulk Interface enabled (IF=%u, StreamIN=0x%02X, CtrlOUT=0x%02X, CtrlIN=0x%02X)",
          vendorDesc.if0.bInterfaceNumber,
          getStreamInEp(cData),
          getCtrlOutEp(cData),
          getCtrlInEp(cData));
}

static void nexrxVendorDisable(struct usbd_class_data* const cData) {
  ARG_UNUSED(cData);
  atomic_set(&vendorState.enabled, 0);
  LOG_INF("USB Vendor Bulk Interface disabled");
}

static int nexrxVendorInit(struct usbd_class_data* const cData) {
  vendorState.classData = cData;
  msosV2Desc.subsetHeader.bFirstInterface = vendorDesc.if0.bInterfaceNumber;
  LOG_INF("USB Vendor Bulk Class initialized on IF=%u (MS OS 2.0 target IF=%u)",
          vendorDesc.if0.bInterfaceNumber,
          msosV2Desc.subsetHeader.bFirstInterface);
  return 0;
}

static const struct usbd_class_api nexrxVendorApi = {
  .update = nexrxVendorUpdate,
  .request = nexrxVendorRequestHandler,
  .enable = nexrxVendorEnable,
  .disable = nexrxVendorDisable,
  .init = nexrxVendorInit,
  .get_desc = nexrxVendorGetDesc,
};

USBD_DEFINE_CLASS(nexrxVendorClass, &nexrxVendorApi, &vendorState, nullptr);

} // namespace

namespace nexrx {

struct usbd_context* USBManager::usbCtx = &nexrxUsbDev;

static void fixCodeTriple(struct usbd_context* udsCtx, const enum usbd_speed speed) {
  if (IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS)) {
    usbd_device_set_code_triple(udsCtx, speed, USB_BCC_MISCELLANEOUS, 0x02, 0x01);
  } else {
    usbd_device_set_code_triple(udsCtx, speed, 0, 0, 0);
  }
}

void USBManager::init() {
  k_mutex_init(&vendorState.ctrlSlotMutex);
  k_sem_init(&vendorState.ctrlRxSem, 0, 1);
  vendorState.ctrlReqPending = false;
  atomic_set(&vendorState.enabled, 0);
  atomic_set(&vendorState.outEngaged, 0);

  int err = usbd_add_descriptor(usbCtx, &nexrxLang);
  if (err != 0) {
    LOG_ERR("usbd_add_descriptor(lang) failed: %d", err);
    return;
  }

  err = usbd_add_descriptor(usbCtx, &nexrxMfg);
  if (err != 0) {
    LOG_ERR("usbd_add_descriptor(mfg) failed: %d", err);
    return;
  }

  err = usbd_add_descriptor(usbCtx, &nexrxProduct);
  if (err != 0) {
    LOG_ERR("usbd_add_descriptor(product) failed: %d", err);
    return;
  }

  if (USBD_SUPPORTS_HIGH_SPEED && (usbd_caps_speed(usbCtx) == USBD_SPEED_HS)) {
    err = usbd_add_configuration(usbCtx, USBD_SPEED_HS, &nexrxHsConfig);
    if (err != 0) {
      LOG_ERR("usbd_add_configuration(HS) failed: %d", err);
      return;
    }

    err = usbd_register_all_classes(usbCtx, USBD_SPEED_HS, 1, nullptr);
    if (err != 0) {
      LOG_ERR("usbd_register_all_classes(HS) failed: %d", err);
      return;
    }

    fixCodeTriple(usbCtx, USBD_SPEED_HS);
  }

  err = usbd_add_configuration(usbCtx, USBD_SPEED_FS, &nexrxFsConfig);
  if (err != 0) {
    LOG_ERR("usbd_add_configuration(FS) failed: %d", err);
    return;
  }

  err = usbd_register_all_classes(usbCtx, USBD_SPEED_FS, 1, nullptr);
  if (err != 0) {
    LOG_ERR("usbd_register_all_classes(FS) failed: %d", err);
    return;
  }

  fixCodeTriple(usbCtx, USBD_SPEED_FS);

  // Advertise USB 2.01 + BOS descriptors so Windows queries MS OS 2.0
  usbd_device_set_bcd_usb(usbCtx, USBD_SPEED_FS, 0x0201);
  usbd_device_set_bcd_usb(usbCtx, USBD_SPEED_HS, 0x0201);

  err = usbd_add_descriptor(usbCtx, &nexrxBosUsbExt);
  if (err != 0) {
    LOG_ERR("usbd_add_descriptor(bosUsbExt) failed: %d", err);
    return;
  }

  err = usbd_add_descriptor(usbCtx, &nexrxBosMsosV2);
  if (err != 0) {
    LOG_ERR("usbd_add_descriptor(bosMsosV2) failed: %d", err);
    return;
  }

  err = usbd_init(usbCtx);
  if (err != 0) {
    LOG_ERR("usbd_init failed: %d", err);
    return;
  }

  enableUlpiXcvrDelay();

  err = usbd_enable(usbCtx);
  if (err != 0) {
    LOG_ERR("USB: Failed to enable stack (%d)", err);
    return;
  }

  LOG_INF("USB: High-Speed Composite Initialized (CDC-ACM Console + Vendor Bulk + MS OS 2.0)");
}

bool USBManager::isHostConfigured() {
  return atomic_get(&vendorState.enabled) != 0 && vendorState.classData != nullptr;
}

USBManager::USBStats USBManager::getStats() {
  USBStats stats{};
  stats.hostConfigured = isHostConfigured();
  stats.vendorIf = vendorDesc.if0.bInterfaceNumber;
  if (vendorState.classData != nullptr) {
    stats.epStreamIn = getStreamInEp(vendorState.classData);
    stats.epCtrlOut = getCtrlOutEp(vendorState.classData);
    stats.epCtrlIn = getCtrlInEp(vendorState.classData);
  }
  stats.streamTxOk = vendorState.streamTxOk;
  stats.streamTxErr = vendorState.streamTxErr;
  stats.ctrlRxPackets = vendorState.ctrlRxPackets;
  stats.ctrlTxPackets = vendorState.ctrlTxPackets;
  stats.ctrlTxErr = vendorState.ctrlTxErr;
  stats.ctrlCrcErrors = static_cast<uint32_t>(vendorState.ctrlAccum.getCrcErrors());
  stats.ctrlResyncs = static_cast<uint32_t>(vendorState.ctrlAccum.getResyncCount());
  return stats;
}

int USBManager::submitStreamPacket(const uint8_t* data, size_t len) {
  if (!isHostConfigured() || data == nullptr || len == 0 || len > streamPoolBufSize) {
    ++vendorState.streamTxErr;
    return -EINVAL;
  }

  struct net_buf* buf = net_buf_alloc(&iqStreamPool, K_NO_WAIT);
  if (buf == nullptr) {
    ++vendorState.streamTxErr;
    return -ENOMEM;
  }

  struct udc_buf_info* bi = udc_get_buf_info(buf);
  bi->ep = getStreamInEp(vendorState.classData);

  net_buf_add_mem(buf, data, len);

  const uint16_t mps = (usbd_bus_speed(usbCtx) == USBD_SPEED_HS) ? hsBulkMps : fsBulkMps;
  if ((len % mps) == 0U) {
    udc_ep_buf_set_zlp(buf);
  }

  int err = usbd_ep_enqueue(vendorState.classData, buf);
  if (err != 0) {
    net_buf_unref(buf);
    ++vendorState.streamTxErr;
  } else {
    ++vendorState.streamTxOk;
  }
  return err;
}

bool USBManager::receiveControlPacket(ControlPacketHeader& hdrOut,
                                      uint8_t* payloadOut,
                                      size_t maxPayloadLen,
                                      k_timeout_t timeout) {
  if (k_sem_take(&vendorState.ctrlRxSem, timeout) != 0) {
    return false;
  }

  bool gotPacket = false;
  k_mutex_lock(&vendorState.ctrlSlotMutex, K_FOREVER);
  if (vendorState.ctrlReqPending) {
    hdrOut = vendorState.pendingHdr;
    if (hdrOut.payloadLen <= maxPayloadLen && payloadOut != nullptr) {
      if (hdrOut.payloadLen > 0) {
        std::memcpy(payloadOut, vendorState.pendingPayload, hdrOut.payloadLen);
      }
      gotPacket = true;
    }
    vendorState.ctrlReqPending = false;
  }
  k_mutex_unlock(&vendorState.ctrlSlotMutex);
  return gotPacket;
}

int USBManager::sendControlPacket(const ControlPacketHeader& hdr, const uint8_t* payload) {
  if (!isHostConfigured()) {
    return -ENOTCONN;
  }

  size_t totalLen = sizeof(ControlPacketHeader) + static_cast<size_t>(hdr.payloadLen);
  if (totalLen > ctrlInPoolBufSize) {
    return -EMSGSIZE;
  }

  struct net_buf* buf = net_buf_alloc(&ctrlInPool, K_MSEC(50));
  if (buf == nullptr) {
    ++vendorState.ctrlTxErr;
    return -ENOMEM;
  }

  struct udc_buf_info* bi = udc_get_buf_info(buf);
  bi->ep = getCtrlInEp(vendorState.classData);

  net_buf_add_mem(buf, &hdr, sizeof(ControlPacketHeader));
  if (hdr.payloadLen > 0 && payload != nullptr) {
    net_buf_add_mem(buf, payload, hdr.payloadLen);
  }

  const uint16_t mps = (usbd_bus_speed(usbCtx) == USBD_SPEED_HS) ? hsBulkMps : fsBulkMps;
  if ((totalLen % mps) == 0U) {
    udc_ep_buf_set_zlp(buf);
  }

  int err = usbd_ep_enqueue(vendorState.classData, buf);
  if (err != 0) {
    net_buf_unref(buf);
    ++vendorState.ctrlTxErr;
  } else {
    ++vendorState.ctrlTxPackets;
  }
  return err;
}

} // namespace nexrx
