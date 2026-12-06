#include "TwinConn.hpp"
#include <cbor.h>
#include <cstdio>
#include <iostream>
#include <cmath>

namespace nexrx {

TwinConn::~TwinConn() {
  shutdown();
}

bool TwinConn::initialize(const TwinConfig& cfg) {
  if (connected) {
    return true;
  }
  config = cfg;
  frameBuffer.reserve(cfg.frameBufferSize);
  startTime = std::chrono::steady_clock::now();

  std::string usbError;
  bool wantUSB = (cfg.host == "usb" || cfg.host == "auto");
  if (wantUSB) {
    usbHandle = USBDeviceHandle::open(USBDeviceHandle::vendorId, USBDeviceHandle::productId, &usbError);
    if (usbHandle) {
      auto usbCtrl = std::make_unique<USBControlClient>(usbHandle);
      auto usbStream = std::make_unique<USBStreamClient>(usbHandle, cfg.receiveBufferSize);
      if (usbCtrl->connect() && usbStream->connect()) {
        {
          std::lock_guard<std::mutex> lock(callbackMutex);
          if (rawPacketCallback) {
            usbStream->setRawPacketCallback(rawPacketCallback);
          }
        }
        usbStreamPtr = usbStream.get();
        control = std::move(usbCtrl);
        stream = std::move(usbStream);
        connected = true;
        {
          std::lock_guard<std::mutex> lock(diagMutex);
          diagMode = "USB";
          diagEndpoint = usbHandle->deviceLabel();
          diagLastError.clear();
        }
        std::cout << "[TwinConn] Connected to NexRx Hardware via " << control->name() << std::endl;
        return true;
      }
      usbError = "USB bulk endpoint setup/queue failed";
      usbStream->disconnect();
      usbCtrl->disconnect();
    }
    usbHandle.reset();
    if (cfg.host == "usb") {
      std::lock_guard<std::mutex> lock(diagMutex);
      diagMode = "OFFLINE";
      diagEndpoint.clear();
      diagLastError = usbError.empty() ? "USB device open failed" : usbError;
      return false;
    }
  }

  TCPControlClientConfig controlConfig;
  controlConfig.host = (cfg.host == "auto") ? "127.0.0.1" : cfg.host;
  controlConfig.port = cfg.controlPort;
  control = std::make_unique<TCPControlClient>(controlConfig);
  if (!control->connect()) {
    control.reset();
    std::lock_guard<std::mutex> lock(diagMutex);
    diagMode = "OFFLINE";
    diagEndpoint.clear();
    if (!usbError.empty()) {
      diagLastError = usbError + " | Twin TCP " + controlConfig.host + ":" + std::to_string(cfg.controlPort) + " offline";
    } else {
      diagLastError = "TCP " + controlConfig.host + ":" + std::to_string(cfg.controlPort) + " connection refused";
    }
    return false;
  }

  UDPStreamClientConfig streamConfig;
  streamConfig.port = cfg.streamPort;
  streamConfig.receiveBufferSize = cfg.receiveBufferSize;
  stream = std::make_unique<UDPStreamClient>(streamConfig);
  if (!stream->connect()) {
    control->disconnect();
    control.reset();
    stream.reset();
    std::lock_guard<std::mutex> lock(diagMutex);
    diagMode = "OFFLINE";
    diagEndpoint.clear();
    diagLastError = "UDP stream port bind failed on " + std::to_string(cfg.streamPort);
    return false;
  }

  connected = true;
  {
    std::lock_guard<std::mutex> lock(diagMutex);
    diagMode = "TWIN";
    diagEndpoint = controlConfig.host + ":" + std::to_string(cfg.controlPort);
    diagLastError.clear();
  }
  std::cout << "[TwinConn] Connected to Digital Twin at " << controlConfig.host
            << ":" << cfg.controlPort << std::endl;
  return true;
}

void TwinConn::shutdown() {
  stopReceiving();
  if (control && connected) {
    uint8_t buf[64];
    CborEncoder enc, arr;
    cbor_encoder_init(&enc, buf, sizeof(buf), 0);
    cbor_encoder_create_array(&enc, &arr, 1);
    cbor_encode_uint(&arr, Control::CMD_GBYE);
    cbor_encoder_close_container(&enc, &arr);
    sendCBORRequest(Control::CMD_GBYE, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, "shutdown");
    control->disconnect();
  }
  if (stream) {
    stream->disconnect();
  }
  usbStreamPtr = nullptr;
  control.reset();
  stream.reset();
  if (usbHandle) {
    usbHandle->close();
    usbHandle.reset();
  }
  connected = false;
  {
    std::lock_guard<std::mutex> lock(diagMutex);
    diagMode = "OFFLINE";
    diagEndpoint.clear();
  }
}

bool TwinConn::startReceiving() {
  if (!connected) {
    return false;
  }
  if (receiving) {
    return true;
  }
  stopRequested = false;
  receiving = true;
  receiveThread = std::thread(&TwinConn::receiveLoop, this);
  return true;
}

void TwinConn::stopReceiving() {
  if (!receiving) {
    return;
  }
  stopRequested = true;
  if (receiveThread.joinable()) {
    receiveThread.join();
  }
  receiving = false;
}

size_t TwinConn::pollFrames(size_t maxFrames) {
  if (!connected || !stream) {
    return 0;
  }
  frameBuffer.clear();
  size_t count = 0;
  while (count < maxFrames) {
    auto res = stream->read(std::chrono::milliseconds(0));
    if (!res.ok()) {
      break;
    }
    
    IQFrame frame = res.value;
    lastSequenceReceived = frame.sequence;
    lastFrameReceived = frame;
    lastSampleI.store(frame.sample.i, std::memory_order_relaxed);
    lastSampleQ.store(frame.sample.q, std::memory_order_relaxed);
    if (frame.sample.i != 0 || frame.sample.q != 0) {
      ++nonZeroFrameCount;
    }
    ++framesReceivedCount;
    ++count;
    frameBuffer.push_back(frame);
  }

  if (count > 0) {
    std::lock_guard<std::mutex> lock(callbackMutex);
    if (frameCallback) {
      for (const auto& frame : frameBuffer) {
        frameCallback(frame);
      }
    }
    if (batchCallback) {
      batchCallback(frameBuffer);
    }
  }
  return count;
}

void TwinConn::receiveLoop() {
  while (!stopRequested) {
    if (pollFrames(2048) == 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }
}

void TwinConn::pollStateAsync() {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 1);
  cbor_encode_uint(&arr, Control::CMD_GET_STATE);
  cbor_encoder_close_container(&enc, &arr);

  ++statePollCount;
  auto resp = sendCBORRequest(Control::CMD_GET_STATE, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)});
  if (!resp.empty()) {
    ++statePollOkCount;
    std::lock_guard<std::mutex> lock(stateMutex);
    cachedStateCBOR = resp;
  }
}

void TwinConn::recordCommandLog(uint32_t cmdId, bool ok, float rttMs, const char* detail) {
  if (cmdId == Control::CMD_GET_STATE) {
    return;
  }

  CommandLogEntry entry{};
  auto elapsed = std::chrono::steady_clock::now() - startTime;
  entry.timeMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  entry.opcode[0] = static_cast<char>((cmdId >> 24) & 0xFFu);
  entry.opcode[1] = static_cast<char>((cmdId >> 16) & 0xFFu);
  entry.opcode[2] = static_cast<char>((cmdId >> 8) & 0xFFu);
  entry.opcode[3] = static_cast<char>(cmdId & 0xFFu);
  entry.opcode[4] = '\0';
  entry.ok = ok;
  entry.rttMs = rttMs;
  if (detail != nullptr) {
    entry.detail = detail;
  }

  std::cout << "[RPC] " << entry.opcode << " -> " << (ok ? "OK" : "FAIL")
            << " (" << rttMs << " ms)"
            << (entry.detail.empty() ? "" : (" [" + entry.detail + "]")) << std::endl;

  std::lock_guard<std::mutex> lock(diagMutex);
  commandLog.push_back(std::move(entry));
  while (commandLog.size() > 40u) {
    commandLog.pop_front();
  }
}

std::vector<uint8_t> TwinConn::processResponse(const std::vector<uint8_t>& data, uint32_t cmdId) {
  (void)cmdId;
  if (data.empty()) {
    return {};
  }
  CborParser parser;
  CborValue it, array;
  if (cbor_parser_init(data.data(), data.size(), 0, &parser, &it) != CborNoError) {
    return {};
  }
  cbor_value_enter_container(&it, &array);
  int64_t status = -1;
  cbor_value_get_int64(&array, &status);
  if (status != 0) {
    return {};
  }
  return data;
}

std::vector<uint8_t> TwinConn::sendCBORRequest(uint32_t cmdId,
                                               const std::vector<uint8_t>& request,
                                               const char* detail) {
  std::lock_guard<std::mutex> lock(controlMutex);
  if (!control || !control->isConnected()) {
    if (cmdId != Control::CMD_GET_STATE) {
      ++ctrlTxCount;
      ++ctrlErrCount;
      recordCommandLog(cmdId, false, 0.0f, "not connected");
    }
    return {};
  }

  const auto t0 = std::chrono::steady_clock::now();
  auto res = control->sendRequest(request, std::chrono::milliseconds(500));
  const float rttMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();

  std::vector<uint8_t> out;
  if (res.ok()) {
    out = processResponse(res.value, cmdId);
  }

  const bool ok = !out.empty();
  if (cmdId != Control::CMD_GET_STATE) {
    ++ctrlTxCount;
    if (ok) {
      ++ctrlOkCount;
    } else {
      ++ctrlErrCount;
    }
    recordCommandLog(cmdId, ok, rttMs, detail);
  }
  return out;
}

bool TwinConn::setVFO(double freqHz, double offsetHz) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 3);
  cbor_encode_uint(&arr, Control::CMD_SET_VFO);
  cbor_encode_double(&arr, freqHz);
  cbor_encode_double(&arr, offsetHz);
  cbor_encoder_close_container(&enc, &arr);
  char detail[64];
  std::snprintf(detail, sizeof(detail), "f=%.0f off=%.0f", freqHz, offsetHz);
  return !sendCBORRequest(Control::CMD_SET_VFO, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setAtten(int dbValue) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_ATTEN);
  cbor_encode_int(&arr, dbValue);
  cbor_encoder_close_container(&enc, &arr);
  char detail[32];
  std::snprintf(detail, sizeof(detail), "%ddB", dbValue);
  return !sendCBORRequest(Control::CMD_SET_ATTEN, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setPGAGain(int code) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_PGA_GAIN);
  cbor_encode_int(&arr, code);
  cbor_encoder_close_container(&enc, &arr);
  char detail[32];
  std::snprintf(detail, sizeof(detail), "%ddB", code);
  return !sendCBORRequest(Control::CMD_SET_PGA_GAIN, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setAGCMode(int mode) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_AGC_MODE);
  cbor_encode_int(&arr, mode);
  cbor_encoder_close_container(&enc, &arr);
  char detail[32];
  std::snprintf(detail, sizeof(detail), "mode=%d", mode);
  return !sendCBORRequest(Control::CMD_SET_AGC_MODE, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setISGFreq(double freqHz) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_ISG_FREQ);
  cbor_encode_double(&arr, freqHz);
  cbor_encoder_close_container(&enc, &arr);
  char detail[48];
  std::snprintf(detail, sizeof(detail), "%.0f Hz", freqHz);
  return !sendCBORRequest(Control::CMD_SET_ISG_FREQ, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setISGEnable(bool enabled) {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_ISG_ENABLE);
  cbor_encode_boolean(&arr, enabled);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_SET_ISG_ENABLE, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, enabled ? "ON" : "OFF").empty();
}

bool TwinConn::setHpfBypass(bool bypass) {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_HPF_BYPASS);
  cbor_encode_boolean(&arr, bypass);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_SET_HPF_BYPASS, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, bypass ? "BYPASS" : "ACTIVE").empty();
}

bool TwinConn::setBpfIndex(int index) {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_BPF_SELECT);
  cbor_encode_uint(&arr, (uint64_t)index);
  cbor_encoder_close_container(&enc, &arr);
  char detail[24];
  std::snprintf(detail, sizeof(detail), "BPF%d", index);
  return !sendCBORRequest(Control::CMD_SET_BPF_SELECT, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setOSDSelect(int sel) {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_OSD_SELECT);
  cbor_encode_int(&arr, sel);
  cbor_encoder_close_container(&enc, &arr);
  const char* detail = (sel == Control::OSD_SELECT_OSD0) ? "osd0" : ((sel == Control::OSD_SELECT_OSD1) ? "osd1" : "both");
  return !sendCBORRequest(Control::CMD_SET_OSD_SELECT, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

void TwinConn::setRawPacketCallback(USBStreamClient::RawPacketCallback callback) {
  {
    std::lock_guard<std::mutex> lock(callbackMutex);
    rawPacketCallback = std::move(callback);
  }
  if (usbStreamPtr != nullptr) {
    usbStreamPtr->setRawPacketCallback(rawPacketCallback);
  }
}

bool TwinConn::setRawStream(bool enabled) {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_RAW_STREAM);
  cbor_encode_boolean(&arr, enabled);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_SET_RAW_STREAM, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, enabled ? "ON" : "OFF").empty();
}

bool TwinConn::setTrMode(int mode) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_SET_TR_MODE);
  cbor_encode_int(&arr, mode);
  cbor_encoder_close_container(&enc, &arr);
  char detail[24];
  std::snprintf(detail, sizeof(detail), "tr=%d", mode);
  return !sendCBORRequest(Control::CMD_SET_TR_MODE, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, detail).empty();
}

bool TwinConn::setOSDOffsetKHz(double khz) {
  (void)khz;
  return true;
}

bool TwinConn::setQsdOffsetKHz(double khz) {
  return setOSDOffsetKHz(khz);
}

bool TwinConn::sendCalibrationStimulus(double freqHz, uint64_t durationMs) {
  uint8_t buf[128];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 3);
  cbor_encode_uint(&arr, Control::CMD_CAL_STIM);
  cbor_encode_double(&arr, freqHz);
  cbor_encode_uint(&arr, durationMs);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_CAL_STIM, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}).empty();
}

bool TwinConn::startStream() {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 1);
  cbor_encode_uint(&arr, Control::CMD_START_STREAM);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_START_STREAM, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, "start").empty();
}

bool TwinConn::stopStream() {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 1);
  cbor_encode_uint(&arr, Control::CMD_STOP_STREAM);
  cbor_encoder_close_container(&enc, &arr);
  return !sendCBORRequest(Control::CMD_STOP_STREAM, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, "stop").empty();
}

uint64_t TwinConn::getTimestamp() {
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 1);
  cbor_encode_uint(&arr, Control::CMD_GET_TIMESTAMP);
  cbor_encoder_close_container(&enc, &arr);
  auto res = sendCBORRequest(Control::CMD_GET_TIMESTAMP, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)});
  if (res.empty()) {
    return 0;
  }
  return 0; // TODO: Implement CBOR decode
}

TwinConn::VersionInfo TwinConn::checkFirmwareVersion() {
  VersionInfo info;
  uint8_t buf[64];
  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf, sizeof(buf), 0);
  cbor_encoder_create_array(&enc, &arr, 1);
  cbor_encode_uint(&arr, Control::CMD_GET_VERSION);
  cbor_encoder_close_container(&enc, &arr);

  auto res = sendCBORRequest(Control::CMD_GET_VERSION, {buf, buf + cbor_encoder_get_buffer_size(&enc, buf)}, "probe");
  if (res.empty()) {
    return info;
  }

  CborParser parser;
  CborValue it;
  if (cbor_parser_init(res.data(), res.size(), 0, &parser, &it) != CborNoError) {
    return info;
  }

  if (cbor_value_is_array(&it)) {
    CborValue val;
    cbor_value_enter_container(&it, &val);

    int64_t status = -1;
    if (cbor_value_is_integer(&val)) {
      cbor_value_get_int64(&val, &status);
      cbor_value_advance(&val);
    }
    if (status != 0) {
      return info;
    }

    uint64_t magic = 0, major = 0, minor = 0, patch = 0, hwState = 0;
    if (cbor_value_is_integer(&val)) { cbor_value_get_uint64(&val, &magic); cbor_value_advance(&val); }
    if (cbor_value_is_integer(&val)) { cbor_value_get_uint64(&val, &major); cbor_value_advance(&val); }
    if (cbor_value_is_integer(&val)) { cbor_value_get_uint64(&val, &minor); cbor_value_advance(&val); }
    if (cbor_value_is_integer(&val)) { cbor_value_get_uint64(&val, &patch); cbor_value_advance(&val); }
    if (cbor_value_is_integer(&val)) { cbor_value_get_uint64(&val, &hwState); cbor_value_advance(&val); }

    info.magic = static_cast<uint32_t>(magic);
    info.major = static_cast<uint16_t>(major);
    info.minor = static_cast<uint16_t>(minor);
    info.patch = static_cast<uint16_t>(patch);
    info.hwState = static_cast<uint32_t>(hwState);
    info.valid = true;
    info.compatible = (info.magic == Control::FW_PROTOCOL_MAGIC && info.major == Control::FW_VERSION_MAJOR);
  }

  return info;
}

bool TwinConn::loadCPLDBitstream(const std::vector<uint8_t>& bitstream) {
  if (bitstream.empty()) {
    return false;
  }
  std::vector<uint8_t> buf;
  buf.resize(bitstream.size() + 64);

  CborEncoder enc, arr;
  cbor_encoder_init(&enc, buf.data(), buf.size(), 0);
  cbor_encoder_create_array(&enc, &arr, 2);
  cbor_encode_uint(&arr, Control::CMD_LOAD_CPLD);
  cbor_encode_byte_string(&arr, bitstream.data(), bitstream.size());
  cbor_encoder_close_container(&enc, &arr);

  size_t encodedLen = cbor_encoder_get_buffer_size(&enc, buf.data());
  auto res = sendCBORRequest(Control::CMD_LOAD_CPLD, {buf.data(), buf.data() + encodedLen});
  if (res.empty()) {
    return false;
  }

  CborParser parser;
  CborValue it;
  if (cbor_parser_init(res.data(), res.size(), 0, &parser, &it) != CborNoError) {
    return false;
  }

  if (cbor_value_is_array(&it)) {
    CborValue val;
    cbor_value_enter_container(&it, &val);
    int64_t status = -1;
    if (cbor_value_is_integer(&val)) {
      cbor_value_get_int64(&val, &status);
    }
    return (status == 0);
  }

  return false;
}

std::vector<uint8_t> TwinConn::getState() {
  std::lock_guard<std::mutex> lock(stateMutex);
  return cachedStateCBOR;
}

uint64_t TwinConn::getPacketsReceived() const {
  return stream ? stream->packetsReceived() : 0;
}

uint64_t TwinConn::getBufferOverruns() const {
  return stream ? stream->bufferOverruns() : 0;
}

uint64_t TwinConn::getFramesDropped() const {
  return stream ? stream->framesDropped() : 0;
}

TwinConn::Diagnostics TwinConn::getDiagnostics() const {
  Diagnostics d;
  {
    std::lock_guard<std::mutex> lock(diagMutex);
    d.mode = diagMode;
    d.endpoint = diagEndpoint;
    d.lastError = diagLastError;
  }
  d.connected = connected;
  d.ctrlTx = ctrlTxCount.load();
  d.ctrlOk = ctrlOkCount.load();
  d.ctrlErr = ctrlErrCount.load();
  d.statePolls = statePollCount.load();
  d.statePollOk = statePollOkCount.load();
  d.nonZeroFrames = nonZeroFrameCount.load();
  d.lastI = lastSampleI.load(std::memory_order_relaxed);
  d.lastQ = lastSampleQ.load(std::memory_order_relaxed);
  return d;
}

std::vector<TwinConn::CommandLogEntry> TwinConn::getCommandLog() const {
  std::lock_guard<std::mutex> lock(diagMutex);
  return {commandLog.begin(), commandLog.end()};
}

} // namespace nexrx
