/**
 * @file main.cpp
 * @brief NexRx Application Entry Point
 */

#include "DSPEngine.hpp"
#include "GUIEngine.hpp"
#include "TwinConn.hpp"
#include <cbor.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>

std::atomic<bool> gRunning{true};

void signalHandler(int signum) {
  if (signum == SIGINT) {
    std::cout << "\n[Main] SIGINT received, shutting down..." << std::endl;
    gRunning.store(false);
  }
}

static void printDecodedState(const std::vector<uint8_t>& stateCBOR, uint32_t* dmaHalvesOut = nullptr, uint32_t* usbTxOkOut = nullptr) {
  if (stateCBOR.empty()) {
    std::cout << "  <empty GSTA response>" << std::endl;
    return;
  }

  CborParser parser;
  CborValue it;
  if (cbor_parser_init(stateCBOR.data(), stateCBOR.size(), 0, &parser, &it) != CborNoError) {
    std::cout << "  <invalid CBOR>" << std::endl;
    return;
  }
  CborValue mapIt;
  if (cbor_value_is_array(&it)) {
    CborValue arr;
    cbor_value_enter_container(&it, &arr);
    cbor_value_advance(&arr);
    if (!cbor_value_is_map(&arr)) {
      return;
    }
    cbor_value_enter_container(&arr, &mapIt);
  } else if (cbor_value_is_map(&it)) {
    cbor_value_enter_container(&it, &mapIt);
  } else {
    return;
  }

  while (!cbor_value_at_end(&mapIt)) {
    char key[64];
    size_t len = sizeof(key) - 1;
    if (cbor_value_get_type(&mapIt) != CborTextStringType) {
      cbor_value_advance(&mapIt);
      continue;
    }
    if (cbor_value_copy_text_string(&mapIt, key, &len, &mapIt) != CborNoError) {
      break;
    }
    key[len] = '\0';
    if (cbor_value_at_end(&mapIt)) {
      break;
    }

    std::cout << "  " << std::setw(12) << std::left << key << ": ";
    if (cbor_value_is_double(&mapIt)) {
      double v = 0.0;
      cbor_value_get_double(&mapIt, &v);
      std::cout << std::fixed << std::setprecision(1) << v;
    } else if (cbor_value_is_unsigned_integer(&mapIt)) {
      uint64_t v = 0;
      cbor_value_get_uint64(&mapIt, &v);
      if (std::strcmp(key, "si5351Reg0") == 0 || std::strcmp(key, "si5351Reg3") == 0 ||
          std::strcmp(key, "si5351Mask") == 0 || std::strcmp(key, "adcReady") == 0 ||
          std::strcmp(key, "adcAsiSts") == 0 ||
          std::strcmp(key, "rawWord0") == 0 || std::strcmp(key, "rawWord1") == 0) {
        std::cout << "0x" << std::hex << std::uppercase << v << std::dec;
      } else {
        std::cout << v;
      }
      if (std::strcmp(key, "dmaHalves") == 0 && dmaHalvesOut != nullptr) {
        *dmaHalvesOut = static_cast<uint32_t>(v);
      } else if (std::strcmp(key, "usbTxOk") == 0 && usbTxOkOut != nullptr) {
        *usbTxOkOut = static_cast<uint32_t>(v);
      }
    } else if (cbor_value_is_integer(&mapIt)) {
      int64_t v = 0;
      cbor_value_get_int64(&mapIt, &v);
      std::cout << v;
    } else if (cbor_value_is_boolean(&mapIt)) {
      bool v = false;
      cbor_value_get_boolean(&mapIt, &v);
      std::cout << (v ? "true" : "false");
    }
    std::cout << std::endl;
    cbor_value_advance(&mapIt);
  }
}

static int runProbe(const std::string& host) {
  nexrx::TwinConn conn;
  nexrx::TwinConfig cfg;
  cfg.host = host;

  std::cout << "=== NexRx USB/Twin Hardware Probe (host=" << host << ") ===" << std::endl;
  if (!conn.initialize(cfg)) {
    const auto d = conn.getDiagnostics();
    std::cerr << "[FAIL] Connection failed (" << d.mode << "): " << d.lastError << std::endl;
    return 1;
  }

  const auto diag0 = conn.getDiagnostics();
  std::cout << "[OK] Connected via " << diag0.mode << ": " << diag0.endpoint << std::endl;

  auto ver = conn.checkFirmwareVersion();
  if (!ver.valid) {
    std::cerr << "[FAIL] CMD_GET_VERSION (GVER) timed out or returned invalid payload" << std::endl;
    conn.shutdown();
    return 1;
  }
  std::cout << "[OK] GVER: v" << ver.major << "." << ver.minor << "." << ver.patch
            << " state=" << ver.hwState << " compatible=" << (ver.compatible ? "yes" : "no")
            << std::endl;

  uint32_t preDma = 0;
  uint32_t preUsbTx = 0;
  conn.pollStateAsync();
  std::cout << "--- Pre-Stream Hardware State (GSTA) ---" << std::endl;
  printDecodedState(conn.getState(), &preDma, &preUsbTx);

  std::cout << "--- Control Write Test ---" << std::endl;
  bool ctrlOk = conn.setAGCMode(3) &&
                conn.setPGAGain(12) &&
                conn.setAtten(0) &&
                conn.setVFO(14.2e6, 12000.0);
  std::cout << (ctrlOk ? "[OK]" : "[WARN]") << " Basic RF setup commands sent" << std::endl;

  std::atomic<uint64_t> cbFrames{0};
  std::atomic<uint64_t> cbNonZero{0};
  int32_t minI = 0x7FFFFFFF;
  int32_t maxI = -0x7FFFFFFF;
  int32_t minQ = 0x7FFFFFFF;
  int32_t maxQ = -0x7FFFFFFF;
  double sumSq = 0.0;

  conn.setFrameCallback([&](const nexrx::IQFrame& f) {
    ++cbFrames;
    if (f.sample.i != 0 || f.sample.q != 0) {
      ++cbNonZero;
    }
    if (f.sample.i < minI) minI = f.sample.i;
    if (f.sample.i > maxI) maxI = f.sample.i;
    if (f.sample.q < minQ) minQ = f.sample.q;
    if (f.sample.q > maxQ) maxQ = f.sample.q;
    const double fi = static_cast<double>(f.sample.i) / 8388608.0;
    const double fq = static_cast<double>(f.sample.q) / 8388608.0;
    sumSq += (fi * fi) + (fq * fq);
  });

  if (!conn.startReceiving() || !conn.startStream()) {
    std::cerr << "[FAIL] Failed to start IQ stream" << std::endl;
    conn.shutdown();
    return 1;
  }

  std::cout << "--- Capturing 2.0 s of IQ Stream ---" << std::endl;
  std::this_thread::sleep_for(std::chrono::seconds(2));

  uint32_t postDma = 0;
  uint32_t postUsbTx = 0;
  conn.pollStateAsync();
  conn.stopStream();
  conn.stopReceiving();

  const uint64_t pkts = conn.getPacketsReceived();
  const uint64_t totalFrames = cbFrames.load();
  const uint64_t nonZero = cbNonZero.load();
  const double rms = (totalFrames > 0) ? std::sqrt(sumSq / static_cast<double>(totalFrames)) : 0.0;
  const double rmsDBFS = (rms > 1e-12) ? (20.0 * std::log10(rms)) : -140.0;

  std::cout << "  Packets RX   : " << pkts << " (" << (pkts / 2.0) << " pkt/s)" << std::endl;
  std::cout << "  Frames RX    : " << totalFrames << " (" << (totalFrames / 2000.0) << " ksps)" << std::endl;
  std::cout << "  Non-Zero     : " << nonZero << " / " << totalFrames << std::endl;
  std::cout << "  Drops/Overrn : " << conn.getFramesDropped() << " / " << conn.getBufferOverruns() << std::endl;
  if (totalFrames > 0) {
    std::cout << "  I Range      : [" << minI << ", " << maxI << "]" << std::endl;
    std::cout << "  Q Range      : [" << minQ << ", " << maxQ << "]" << std::endl;
    std::cout << "  Signal RMS   : " << std::fixed << std::setprecision(1) << rmsDBFS << " dBFS" << std::endl;
  }

  std::cout << "--- Post-Stream Hardware State (GSTA) ---" << std::endl;
  printDecodedState(conn.getState(), &postDma, &postUsbTx);
  std::cout << "  DMA Halves Delta : " << (postDma - preDma) << std::endl;
  std::cout << "  FW USB TX Delta  : " << (postUsbTx - preUsbTx) << std::endl;

  conn.shutdown();
  bool pass = ver.valid && (pkts > 0) && (totalFrames > 0);
  std::cout << (pass ? "=== PROBE PASSED ===" : "=== PROBE FAILED ===") << std::endl;
  return pass ? 0 : 1;
}

int main(int argc, char* argv[]) {
  std::signal(SIGINT, signalHandler);

  bool probeMode = false;
  bool demoMode = false;
  std::string host = "auto";

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--probe") == 0) {
      probeMode = true;
    } else if (std::strcmp(argv[i], "--demo") == 0) {
      demoMode = true;
    } else if (std::strcmp(argv[i], "--host") == 0 && (i + 1) < argc) {
      host = argv[++i];
    }
  }

  if (probeMode) {
    return runProbe(host);
  }

  DSPEngine dsp;
  GUIEngine gui(dsp);
  gui.setDemoMode(demoMode);
  gui.setConnectHost(host);

  if (!gui.init("NexRx SDR")) {
    std::cerr << "Failed to initialize GUI engine" << std::endl;
    return 1;
  }

  std::cout << "Starting NexRx (host=" << host << ", demo=" << (demoMode ? "on" : "off") << ")..." << std::endl;
  gui.run();

  return 0;
}
