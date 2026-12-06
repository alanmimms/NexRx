#include "ControlHandler.hpp"
#include "Control.hpp"
#include "WireProtocol.hpp"
#include <zephyr/logging/log.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>
#include <cmath>
#include <cstring>
#include <errno.h>

#include "TLV320ADC5140.hpp"
#include "Si5351Driver.hpp"
#include "CPLDDriver.hpp"
#include "FrontEndDriver.hpp"
#include "OSDCapture.hpp"
#include "DisplayManager.hpp"
#include "AGCManager.hpp"
#include "USBManager.hpp"

LOG_MODULE_DECLARE(nexrx_main, LOG_LEVEL_INF);

namespace nexrx {

static constexpr double freqBoundary15MHz = 15000000.0;

/* Active receiver & waterfall state */
static double currentViewportMinHz = 14000000.0;
static double currentViewportMaxHz = 14350000.0;
static bool bandFourPhaseMode = false;
static bool currentFourPhaseMode = false;
static uint32_t currentVFOFreqHz = 14074000u;
static uint32_t currentVFOOffsetHz = 12000u;
static double currentISGFreqHz = 14070000.0;
static bool currentISGEnabled = false;
static int32_t currentAGCMode = static_cast<int32_t>(AGCManager::Mode::MANUAL);
static int32_t currentTRMode = 0;

ControlHandler& ControlHandler::instance() {
  static ControlHandler inst;
  return inst;
}

static void updateClockModeHysteresis(double minHz, double maxHz) {
  currentViewportMinHz = minHz;
  currentViewportMaxHz = maxHz;

  if (currentViewportMinHz > freqBoundary15MHz) {
    bandFourPhaseMode = true;
  } else if (currentViewportMaxHz < freqBoundary15MHz) {
    bandFourPhaseMode = false;
  }
}

static int applyActiveClockModeAndTune() {
  bool wantFourPhase = bandFourPhaseMode;
  if (currentISGEnabled && currentISGFreqHz > 0.0) {
    uint32_t isgHz = static_cast<uint32_t>(std::lround(currentISGFreqHz));
    if (!wantFourPhase &&
        Si5351Driver::needsFourPhaseForExactTestFreq(currentVFOFreqHz, currentVFOOffsetHz, isgHz)) {
      wantFourPhase = true;
    }
  }

  if (wantFourPhase != currentFourPhaseMode) {
    currentFourPhaseMode = wantFourPhase;
    CPLDDriver::setClockMode(currentFourPhaseMode);
    OSDCapture::setFourPhaseMode(currentFourPhaseMode);
    LOG_INF("Control: Active clock mode switched to %s (band4ph=%d, isgEn=%d)",
            currentFourPhaseMode ? "4-phase" : "8-phase",
            bandFourPhaseMode ? 1 : 0,
            currentISGEnabled ? 1 : 0);
  }

  int err = Si5351Driver::setVFOFrequency(currentVFOFreqHz, currentVFOOffsetHz, currentFourPhaseMode);
  if (err == 0) {
    OSDCapture::notifyRetune();
  }
  return err;
}

static void sendControlResponse(const ControlPacketHeader& reqHdr,
                                int32_t status,
                                const uint8_t* payload,
                                size_t payloadLen) {
  ControlPacketHeader respHdr = {};
  respHdr.flags = ControlPacketHeader::FLAG_RESPONSE |
                  ((status != 0) ? ControlPacketHeader::FLAG_ERROR : 0u);
  respHdr.seqId = reqHdr.seqId;
  respHdr.opcode = reqHdr.opcode;
  respHdr.status = status;
  respHdr.payloadLen = static_cast<uint32_t>(payloadLen);
  respHdr.finalize(payload);

  int err = USBManager::sendControlPacket(respHdr, payload);
  if (err != 0) {
    LOG_WRN("Control: sendControlPacket failed (%d) for opcode 0x%08X", err, reqHdr.opcode);
  }
}

static void sendSimpleResponse(const ControlPacketHeader& reqHdr, int32_t status, const char* msg) {
  uint8_t outBuf[128];
  zcbor_state_t encState[2];
  zcbor_new_encode_state(encState, 2, outBuf, sizeof(outBuf), 1);
  zcbor_list_start_encode(encState, 2);
  zcbor_int32_put(encState, status);
  zcbor_tstr_encode_ptr(encState, msg, std::strlen(msg));
  zcbor_list_end_encode(encState, 2);
  sendControlResponse(reqHdr, status, outBuf, static_cast<size_t>(encState->payload - outBuf));
}

static void sendVersionResponse(const ControlPacketHeader& reqHdr) {
  uint8_t outBuf[64];
  zcbor_state_t encState[2];
  zcbor_new_encode_state(encState, 2, outBuf, sizeof(outBuf), 1);

  uint32_t hwState = CPLDDriver::isConfigured()
    ? (OSDCapture::isStreaming() ? Control::STATE_STREAMING : Control::STATE_READY)
    : Control::STATE_WAIT_CPLD_IMAGE;

  zcbor_list_start_encode(encState, 6);
  zcbor_int32_put(encState, 0); // Status OK
  zcbor_uint32_put(encState, Control::FW_PROTOCOL_MAGIC);
  zcbor_uint32_put(encState, Control::FW_VERSION_MAJOR);
  zcbor_uint32_put(encState, Control::FW_VERSION_MINOR);
  zcbor_uint32_put(encState, Control::FW_VERSION_PATCH);
  zcbor_uint32_put(encState, hwState);
  zcbor_list_end_encode(encState, 6);

  sendControlResponse(reqHdr, 0, outBuf, static_cast<size_t>(encState->payload - outBuf));
}

static void sendStateResponse(const ControlPacketHeader& reqHdr) {
  uint8_t outBuf[640];
  zcbor_state_t encState[4];
  zcbor_new_encode_state(encState, 4, outBuf, sizeof(outBuf), 1);

  uint64_t tcxoCount = CPLDDriver::getLatchedTCXOCount(0);
  uint8_t siReg0 = 0;
  uint8_t siReg3 = 0;
  Si5351Driver::readRegister(0u, siReg0);
  Si5351Driver::readRegister(3u, siReg3);
  OSDCapture::CaptureStats capStats = OSDCapture::getStats();
  bool siOE = Si5351Driver::isOutputEnabled() && Si5351Driver::isOEPinAsserted();
  uint8_t asiSts0 = 0;
  uint8_t asiSts1 = 0;
  TLV320ADC5140::readStatus(0, &asiSts0);
  TLV320ADC5140::readStatus(1, &asiSts1);
  uint32_t adcAsiSts = (static_cast<uint32_t>(asiSts1) << 8) | asiSts0;

  constexpr size_t stateFieldCount = 30u;
  zcbor_list_start_encode(encState, 2);
  zcbor_int32_put(encState, 0); // Status OK
  zcbor_map_start_encode(encState, stateFieldCount);

  zcbor_tstr_put_lit(encState, "vfo");
  zcbor_float64_put(encState, static_cast<double>(currentVFOFreqHz));

  zcbor_tstr_put_lit(encState, "atten");
  zcbor_int32_put(encState, FrontEndDriver::getAttenuation());

  zcbor_tstr_put_lit(encState, "pga");
  zcbor_uint32_put(encState, static_cast<uint32_t>(TLV320ADC5140::getPGAGain()));

  zcbor_tstr_put_lit(encState, "agc");
  zcbor_int32_put(encState, currentAGCMode);

  uint32_t actualISGHz = Si5351Driver::getActualTestFrequencyHz();
  double reportedISGHz = (actualISGHz > 0u) ? static_cast<double>(actualISGHz) : currentISGFreqHz;
  zcbor_tstr_put_lit(encState, "isgFreq");
  zcbor_float64_put(encState, reportedISGHz);

  zcbor_tstr_put_lit(encState, "isgEn");
  zcbor_bool_put(encState, currentISGEnabled);

  zcbor_tstr_put_lit(encState, "hpfBypass");
  zcbor_bool_put(encState, FrontEndDriver::isHpfBypassed());

  zcbor_tstr_put_lit(encState, "bpfIndex");
  zcbor_int32_put(encState, FrontEndDriver::getBpfIndex());

  zcbor_tstr_put_lit(encState, "tr");
  zcbor_int32_put(encState, currentTRMode);

  zcbor_tstr_put_lit(encState, "fourPhase");
  zcbor_bool_put(encState, currentFourPhaseMode);

  zcbor_tstr_put_lit(encState, "tcxoCount");
  zcbor_uint64_put(encState, tcxoCount);

  zcbor_tstr_put_lit(encState, "streaming");
  zcbor_bool_put(encState, capStats.streaming);

  zcbor_tstr_put_lit(encState, "rawStream");
  zcbor_bool_put(encState, capStats.rawStream);

  zcbor_tstr_put_lit(encState, "si5351OE");
  zcbor_bool_put(encState, siOE);

  zcbor_tstr_put_lit(encState, "si5351Mask");
  zcbor_uint32_put(encState, static_cast<uint32_t>(Si5351Driver::getChannelEnabledMask()));

  zcbor_tstr_put_lit(encState, "si5351Reg0");
  zcbor_uint32_put(encState, static_cast<uint32_t>(siReg0));

  zcbor_tstr_put_lit(encState, "si5351Reg3");
  zcbor_uint32_put(encState, static_cast<uint32_t>(siReg3));

  zcbor_tstr_put_lit(encState, "adcReady");
  zcbor_uint32_put(encState, static_cast<uint32_t>(TLV320ADC5140::getReadyMask()));

  zcbor_tstr_put_lit(encState, "dmaHalves");
  zcbor_uint32_put(encState, capStats.dmaHalfCount);

  zcbor_tstr_put_lit(encState, "usbTxOk");
  zcbor_uint32_put(encState, capStats.usbTxOk);

  zcbor_tstr_put_lit(encState, "usbTxErr");
  zcbor_uint32_put(encState, capStats.usbTxErr);

  zcbor_tstr_put_lit(encState, "overruns");
  zcbor_uint32_put(encState, capStats.overruns);

  zcbor_tstr_put_lit(encState, "adcPeak");
  zcbor_int32_put(encState, capStats.lastPeak);

  zcbor_tstr_put_lit(encState, "rawWord0");
  zcbor_uint32_put(encState, capStats.rawWord0);

  zcbor_tstr_put_lit(encState, "rawWord1");
  zcbor_uint32_put(encState, capStats.rawWord1);

  zcbor_tstr_put_lit(encState, "adcAsiSts");
  zcbor_uint32_put(encState, adcAsiSts);

  zcbor_tstr_put_lit(encState, "osdSel");
  zcbor_uint32_put(encState, static_cast<uint32_t>(capStats.osdSelect));

  zcbor_tstr_put_lit(encState, "clkErrPpm");
  zcbor_float64_put(encState, static_cast<double>(capStats.clockErrPpm));

  zcbor_tstr_put_lit(encState, "osdPhaseDeg");
  zcbor_float64_put(encState, static_cast<double>(capStats.phaseAlignDeg));

  zcbor_tstr_put_lit(encState, "osdCoherence");
  zcbor_float64_put(encState, static_cast<double>(capStats.phaseCoherence));

  zcbor_map_end_encode(encState, stateFieldCount);
  zcbor_list_end_encode(encState, 2);

  sendControlResponse(reqHdr, 0, outBuf, static_cast<size_t>(encState->payload - outBuf));
}

static bool decodeDoubleArg(zcbor_state_t* state, double& outVal) {
  if (zcbor_float_decode(state, &outVal)) {
    return true;
  }
  zcbor_pop_error(state);
  int64_t intVal = 0;
  if (zcbor_int64_decode(state, &intVal)) {
    outVal = static_cast<double>(intVal);
    return true;
  }
  zcbor_pop_error(state);
  return false;
}

void ControlHandler::process() {
  static uint8_t buf[8448]; // Supports full ~7.1 KB CPLD bitstream in single CBOR payload
  ControlPacketHeader reqHdr = {};
  if (!USBManager::receiveControlPacket(reqHdr, buf, sizeof(buf), K_MSEC(50))) {
    return;
  }

  if (reqHdr.payloadLen == 0u) {
    sendSimpleResponse(reqHdr, -EINVAL, "Empty payload");
    return;
  }

  zcbor_state_t state[4];
  zcbor_new_decode_state(state, 4, buf, reqHdr.payloadLen, 1, nullptr, 0);
  if (!zcbor_list_start_decode(state)) {
    sendSimpleResponse(reqHdr, -EINVAL, "Invalid CBOR array");
    return;
  }

  uint32_t cmdID = 0;
  if (!zcbor_uint32_decode(state, &cmdID)) {
    sendSimpleResponse(reqHdr, -EINVAL, "Missing command ID");
    return;
  }

  int32_t respStatus = -EINVAL;
  bool respondSimple = true;

  switch (cmdID) {
    case Control::CMD_GET_VERSION: {
      sendVersionResponse(reqHdr);
      respondSimple = false;
      break;
    }

    case Control::CMD_GET_STATE: {
      sendStateResponse(reqHdr);
      respondSimple = false;
      break;
    }

    case Control::CMD_LOAD_CPLD: {
      struct zcbor_string bitstreamPayload;
      if (zcbor_bstr_decode(state, &bitstreamPayload)) {
        LOG_INF("Control: Received CPLD Bitstream (%u bytes). Programming...",
                static_cast<unsigned int>(bitstreamPayload.len));
        bool ok = CPLDDriver::programBitstream(bitstreamPayload.value, bitstreamPayload.len);
        if (ok) {
          CPLDDriver::setClockMode(currentFourPhaseMode);
          DisplayManager::showStatus("READY");
          respStatus = 0;
        } else {
          DisplayManager::showStatus("CPLD ERR");
          LOG_ERR("Control: CPLD Programming Failed!");
          respStatus = -EIO;
        }
      }
      break;
    }

    case Control::CMD_START_STREAM: {
      OSDCapture::start();
      LOG_INF("Control: Streaming started.");
      respStatus = 0;
      break;
    }

    case Control::CMD_STOP_STREAM: {
      OSDCapture::stop();
      LOG_INF("Control: Streaming stopped.");
      respStatus = 0;
      break;
    }

    case Control::CMD_SET_VFO: {
      double freq = 0.0;
      double offset = 12000.0;
      double spanHz = static_cast<double>(OSDCapture::sampleRateHz);
      if (decodeDoubleArg(state, freq)) {
        decodeDoubleArg(state, offset);
        decodeDoubleArg(state, spanHz);

        currentVFOFreqHz = static_cast<uint32_t>(std::lround(freq));
        currentVFOOffsetHz = (offset >= 0.0) ? static_cast<uint32_t>(std::lround(offset)) : 12000u;

        double minHz = freq - (spanHz / 2.0);
        double maxHz = freq + (spanHz / 2.0);
        updateClockModeHysteresis(minHz, maxHz);

        FrontEndDriver::selectFilterBand(currentVFOFreqHz);
        OSDCapture::setVFOOffsetHz(currentVFOOffsetHz);
        respStatus = applyActiveClockModeAndTune();
      }
      break;
    }

    case Control::CMD_SET_ATTEN: {
      int32_t db = 0;
      if (zcbor_int32_decode(state, &db)) {
        FrontEndDriver::setAttenuation(db);
        respStatus = 0;
      }
      break;
    }

    case Control::CMD_SET_BPF_SELECT: {
      int32_t bpfIndex = 0;
      if (zcbor_int32_decode(state, &bpfIndex)) {
        FrontEndDriver::setBpfIndex(bpfIndex);
        respStatus = 0;
      }
      break;
    }

    case Control::CMD_SET_HPF_BYPASS: {
      bool bypass = false;
      if (zcbor_bool_decode(state, &bypass)) {
        FrontEndDriver::setHpfBypass(bypass);
        respStatus = 0;
      }
      break;
    }

    case Control::CMD_SET_PGA_GAIN: {
      int32_t gainDB = 0;
      if (zcbor_int32_decode(state, &gainDB)) {
        if (gainDB < 0) {
          gainDB = 0;
        } else if (gainDB > TLV320ADC5140::MAX_GAIN_DB) {
          gainDB = TLV320ADC5140::MAX_GAIN_DB;
        }
        bool ok = OSDCapture::setPGAGain(static_cast<uint8_t>(gainDB));
        respStatus = ok ? 0 : -EIO;
      }
      break;
    }

    case Control::CMD_SET_AGC_MODE: {
      int32_t mode = 0;
      if (zcbor_int32_decode(state, &mode)) {
        currentAGCMode = mode;
        AGCManager::setMode(static_cast<AGCManager::Mode>(mode));
        respStatus = 0;
      }
      break;
    }

    case Control::CMD_SET_TR_MODE: {
      int32_t mode = 0;
      if (zcbor_int32_decode(state, &mode)) {
        currentTRMode = mode;
        respStatus = 0;
      }
      break;
    }

    case Control::CMD_SET_ISG_FREQ: {
      double freq = 0.0;
      if (decodeDoubleArg(state, freq) && freq > 0.0) {
        currentISGFreqHz = freq;
        uint32_t isgHz = static_cast<uint32_t>(std::lround(freq));
        if (currentISGEnabled) {
          respStatus = applyActiveClockModeAndTune();
          if (respStatus == 0) {
            respStatus = Si5351Driver::setTestFrequency(isgHz, nullptr, true);
            if (respStatus == 0) {
              OSDCapture::notifyRetune();
            }
          }
        } else {
          respStatus = Si5351Driver::setTestFrequency(isgHz, nullptr, false);
        }
      }
      break;
    }

    case Control::CMD_SET_ISG_ENABLE: {
      bool enabled = false;
      if (zcbor_bool_decode(state, &enabled)) {
        currentISGEnabled = enabled;
        if (enabled) {
          respStatus = applyActiveClockModeAndTune();
          if (respStatus == 0) {
            if (currentISGFreqHz > 0.0) {
              uint32_t isgHz = static_cast<uint32_t>(std::lround(currentISGFreqHz));
              respStatus = Si5351Driver::setTestFrequency(isgHz, nullptr, true);
              if (respStatus == 0) {
                OSDCapture::notifyRetune();
              }
            } else {
              respStatus = Si5351Driver::setTestGeneratorEnabled(true);
            }
          }
        } else {
          respStatus = Si5351Driver::setTestGeneratorEnabled(false);
          int tuneErr = applyActiveClockModeAndTune();
          if (respStatus == 0) {
            respStatus = tuneErr;
          }
        }
      }
      break;
    }

    case Control::CMD_GET_TIMESTAMP: {
      uint8_t outBuf[32];
      zcbor_state_t encState[2];
      zcbor_new_encode_state(encState, 2, outBuf, sizeof(outBuf), 1);
      zcbor_list_start_encode(encState, 2);
      zcbor_int32_put(encState, 0);
      zcbor_uint64_put(encState, k_ticks_to_ns_floor64(k_uptime_ticks()));
      zcbor_list_end_encode(encState, 2);
      sendControlResponse(reqHdr, 0, outBuf, static_cast<size_t>(encState->payload - outBuf));
      respondSimple = false;
      break;
    }

    case Control::CMD_GBYE: {
      OSDCapture::stop();
      respStatus = 0;
      break;
    }

    case Control::CMD_SET_OSD_SELECT: {
      int32_t sel = 0;
      if (zcbor_int32_decode(state, &sel) &&
          sel >= static_cast<int32_t>(Control::OSD_SELECT_BOTH) &&
          sel <= static_cast<int32_t>(Control::OSD_SELECT_OSD1)) {
        OSDCapture::setOSDSelect(static_cast<OSDCapture::OSDSelect>(sel));
        respStatus = 0;
      } else {
        respStatus = -EINVAL;
      }
      break;
    }

    case Control::CMD_SET_RAW_STREAM: {
      bool enabled = false;
      if (zcbor_bool_decode(state, &enabled)) {
        OSDCapture::setRawStreamEnabled(enabled);
        respStatus = 0;
      }
      break;
    }

    default:
      LOG_WRN("Control: Unknown command 0x%08X", cmdID);
      respStatus = -ENOTSUP;
      break;
  }

  zcbor_list_end_decode(state);

  if (cmdID != Control::CMD_GET_STATE) {
    char cmdStr[5] = {
      static_cast<char>((cmdID >> 24) & 0xFFu),
      static_cast<char>((cmdID >> 16) & 0xFFu),
      static_cast<char>((cmdID >> 8) & 0xFFu),
      static_cast<char>(cmdID & 0xFFu),
      '\0'
    };
    LOG_INF("Control: %s seq=%u status=%d",
            cmdStr, reqHdr.seqId, respondSimple ? respStatus : 0);
  }

  if (respondSimple) {
    sendSimpleResponse(reqHdr, respStatus, (respStatus == 0) ? "OK" : "ERR");
  }
}

} // namespace nexrx
