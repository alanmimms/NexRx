/**
 * @file GUIEngine.hpp
 * @brief SDL/OpenGL/Lua GUI Management
 */

#pragma once

#include <raylib.h>
#define SOL_ALL_SAFETIES_ON 1
#include <sol/sol.hpp>
#include <string>
#include <map>
#include <queue>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>

#include "AudioEngine.hpp"
#include "RawIQRecorder.hpp"
#include "RiverRenderer.hpp"
#include "TwinConn.hpp"
#include "DSPEngine.hpp"

class GUIEngine {
public:
  GUIEngine(DSPEngine& dsp);
  ~GUIEngine();

  bool init(const std::string& title, bool vsyncEnabled = true);
  void run();
  void shutdown();

  void setDemoMode(bool enabled) { demoMode = enabled; }
  void setConnectHost(const std::string& host) { connectHost = host; }
  bool isDemoMode() const { return demoMode; }
  const std::string& getConnectHost() const { return connectHost; }

  // Getters for Lua Bridge
  DSPEngine& getDSP() { return dsp; }
  AudioEngine& getAudio() { return audio; }
  RiverRenderer& getRiver() { return river; }
  RiverRenderer& getWaterfall() { return river; }
  nexrx::TwinConn& getTwinConn() { return twinHost; }

  struct StreamMetrics {
    float ingestKsps = 0.0f;
    float pktsPerSec = 0.0f;
    float dspKsps = 0.0f;
    float audioGenRate = 0.0f;
    float audioPlayRate = 0.0f;
    float audioFillPct = 0.0f;
    uint64_t audioUnderruns = 0;
  };

  StreamMetrics getStreamMetrics() const {
    std::lock_guard<std::mutex> lock(metricsMutex);
    return latestMetrics;
  }
  const nexrx::TwinConn::VersionInfo& getConnectedVersion() const { return connectedVersion; }
  
  bool connectTwin(const std::string& host, int cp, int sp);
  bool reconnectTwin();
  void disconnectTwin();
  bool isTwinConnected() const { return twinConnected.load(); }
  sol::object getTwinState(sol::this_state s);
  
  void postTwinCommand(const std::string& name, std::function<void()> cmd);
  double getLastVFOHz() const { return lastVFOHz; }
  void setLastVFOHz(double f) { lastVFOHz = f; }

  bool startRawDump(double durationSec, const char* metadataText);
  void stopRawDump();
  nexrx::RawIQRecorder::Status getRawDumpStatus() const { return rawRecorder.getStatus(); }

private:
  void update(float dt);
  void render();
  
  void startCommandThread();
  void stopCommandThread();

  DSPEngine& dsp;
  
  sol::state lua;
  sol::table uiModule;
  
  AudioEngine audio;
  nexrx::RawIQRecorder rawRecorder;
  RiverRenderer river;
  nexrx::TwinConn twinHost;
  
  int windowWidth, windowHeight;
  bool running = false;
  bool demoMode = false;
  std::string connectHost = "auto";
  int lastControlPort = 5000;
  int lastStreamPort = 5001;
  double lastVFOHz = 14.2e6;
  std::chrono::steady_clock::time_point lastStatePollTime;
  std::atomic<bool> twinConnected{false};

  mutable std::mutex metricsMutex;
  StreamMetrics latestMetrics{};

  bool firmwareIncompatible = false;
  nexrx::TwinConn::VersionInfo connectedVersion;
  void renderIncompatibleFirmwareModal();

  // Coalescing Command Queue
  std::map<std::string, std::function<void()>> pendingCommands;
  std::mutex cmdMutex;
  std::thread commandThread;
  std::atomic<bool> commandThreadRunning{false};

  // Periodic 1-second diagnostics
  float statTimer = 0.0f;
  uint64_t lastStatPkts = 0;
  uint64_t lastStatFrames = 0;
  uint64_t lastStatNetDropped = 0;
  uint64_t lastStatOverruns = 0;
  uint64_t lastStatDSPFrames = 0;
  uint64_t lastStatAudioWritten = 0;
  uint64_t lastStatAudioRead = 0;
  uint64_t lastStatAudioDrops = 0;
  uint64_t lastStatAudioUnderruns = 0;
  uint64_t lastStatAudioStretch = 0;
};
