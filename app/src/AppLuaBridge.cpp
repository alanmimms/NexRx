#include "AppLuaBridge.hpp"
#include "GUIEngine.hpp"
#include <raylib.h>
#include <rlgl.h>
#include <vector>
#include <string>
#include <iostream>
#include <cmath>
#include <cbor.h>

Font AppLuaBridge::currentFont = { 0 };

static Color tableToColor(sol::table color) {
  if (color.size() < 3) return BLACK;
  float r = color[1];
  float g = color[2];
  float b = color[3];
  float a = (color.size() >= 4) ? (float)color[4] : 1.0f;
  return Color{
    static_cast<unsigned char>(r * 255),
    static_cast<unsigned char>(g * 255),
    static_cast<unsigned char>(b * 255),
    static_cast<unsigned char>(a * 255)
  };
}

void AppLuaBridge::registerWithLua(sol::state& lua, GUIEngine* engine) {
  // 1. Drawing Primitives (System table)
  sol::table system = lua.create_table();
  system["drawRect"] = &AppLuaBridge::drawRect;
  system["drawRectLines"] = &AppLuaBridge::drawRectLines;
  system["drawRoundedRect"] = &AppLuaBridge::drawRoundedRect;
  system["drawCircle"] = &AppLuaBridge::drawCircle;
  system["drawCircleOutline"] = &AppLuaBridge::drawCircleOutline;
  system["drawLine"] = &AppLuaBridge::drawLine;
  system["drawText"] = &AppLuaBridge::drawText;
  system["measureText"] = &AppLuaBridge::measureText;
  system["traceLog"] = &AppLuaBridge::traceLog;
  
  // Window info
  system["getWindowSize"] = [engine]() { return std::make_tuple(GetScreenWidth(), GetScreenHeight()); };
  
  lua["System"] = system;

  lua.set("drawRect", [](float x, float y, float w, float h, float r, float g, float b, float a) {
    DrawRectangleRec({x, y, w, h}, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawCircle", [](float x, float y, float radius, float r, float g, float b, float a) {
    DrawCircle((int)x, (int)y, radius, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawCircleOutline", [](float x, float y, float radius, float r, float g, float b, float a, float t) {
    DrawCircleLines((int)x, (int)y, radius, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawRectOutline", [](float x, float y, float w, float h, float r, float g, float b, float a, float t) {
    DrawRectangleLinesEx({x, y, w, h}, t, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawLine", [](float x1, float y1, float x2, float y2, float r, float g, float b, float a, float t) {
    DrawLineEx({x1, y1}, {x2, y2}, t, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawRoundedRect", [](float x, float y, float w, float h, float radius, float r, float g, float b, float a) {
    DrawRectangleRounded({x, y, w, h}, radius / (h/2.0f), 8, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("drawText", [](float x, float y, const char* text, float r, float g, float b, float a, sol::object fontSize) {
    int fs = 20;
    if (fontSize.is<int>()) fs = fontSize.as<int>();
    else if (fontSize.is<float>()) fs = (int)fontSize.as<float>();
    
    if (currentFont.texture.id == 0) DrawText(text, (int)x, (int)y, fs, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
    else DrawTextEx(currentFont, text, {x, y}, (float)fs, 1.0f, Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), (unsigned char)(a*255) });
  });
  lua.set("measureText", [](const char* text, sol::object fontSize) {
    int fs = 20;
    if (fontSize.is<int>()) fs = fontSize.as<int>();
    else if (fontSize.is<float>()) fs = (int)fontSize.as<float>();

    if (currentFont.texture.id == 0) return (float)MeasureText(text, fs);
    return MeasureTextEx(currentFont, text, (float)fs, 1.0f).x;
  });
  lua.set("getLineHeight", []() { return 20.0f; });
  lua.set("getWindowSize", []() { return std::make_tuple(GetScreenWidth(), GetScreenHeight()); });
  lua.set("getMousePos", []() { Vector2 m = GetMousePosition(); return std::make_tuple(m.x, m.y); });
  lua.set("isMouseDown", [](int b) { return IsMouseButtonDown(b); });
  lua.set("isKeyDown", [](int k) { return IsKeyDown(k); });
  lua.set("isMouseClicked", [](int b) { return IsMouseButtonPressed(b); });
  lua.set("isMouseReleased", [](int b) { return IsMouseButtonReleased(b); });
  lua.set("getMouseWheel", []() { return GetMouseWheelMove(); });
  lua.set("setClearColor", [](float r, float g, float b) { ClearBackground(Color{ (unsigned char)(r*255), (unsigned char)(g*255), (unsigned char)(b*255), 255 }); });

  // 2. Hardware Bindings (hw table)
  sol::table hwTable = lua.create_table();
  hwTable["connect"] = [engine](std::string h, int cp, int sp) {
    return engine->connectTwin(h, cp, sp);
  };
  hwTable["disconnect"] = [engine]() { engine->disconnectTwin(); };
  hwTable["isConnected"] = [engine]() { return engine->isTwinConnected(); };
  hwTable["getSpectrum"] = [engine](sol::this_state s) {
    engine->getDSP().computeSpectrum();
    std::vector<float> data = engine->getDSP().getSpectrumData();
    sol::state_view lView(s);
    sol::table res = lView.create_table();
    for (int i = 0; i < static_cast<int>(data.size()); ++i) {
      res[i + 1] = data[i];
    }
    return res;
  };
  hwTable["getState"] = [engine](sol::this_state s) -> sol::object {
    return engine->getTwinState(s);
  };
  hwTable["reconnect"] = [engine]() {
    return engine->reconnectTwin();
  };
  hwTable["getDiagnostics"] = [engine](sol::this_state s) {
    sol::state_view lView(s);
    sol::table res = lView.create_table();
    const auto d = engine->getTwinConn().getDiagnostics();
    const auto m = engine->getStreamMetrics();
    const auto& v = engine->getConnectedVersion();

    res["mode"] = d.mode;
    res["endpoint"] = d.endpoint;
    res["lastError"] = d.lastError;
    res["connected"] = d.connected;
    res["ctrlTx"] = d.ctrlTx;
    res["ctrlOk"] = d.ctrlOk;
    res["ctrlErr"] = d.ctrlErr;
    res["statePolls"] = d.statePolls;
    res["statePollOk"] = d.statePollOk;
    res["nonZeroFrames"] = d.nonZeroFrames;
    res["lastI"] = d.lastI;
    res["lastQ"] = d.lastQ;

    res["pkts"] = engine->getTwinConn().getPacketsReceived();
    res["frames"] = engine->getTwinConn().getFramesReceived();
    res["drops"] = engine->getTwinConn().getFramesDropped();
    res["overruns"] = engine->getTwinConn().getBufferOverruns();
    res["ingestKsps"] = m.ingestKsps;
    res["pktsPerSec"] = m.pktsPerSec;
    res["dspKsps"] = m.dspKsps;
    res["audioGenRate"] = m.audioGenRate;
    res["audioPlayRate"] = m.audioPlayRate;
    res["audioFillPct"] = m.audioFillPct;
    res["audioUnderruns"] = m.audioUnderruns;
    res["signalRms"] = engine->getDSP().getDiagnostics().signalRms.load();
    res["maxRaw"] = engine->getDSP().getDiagnostics().maxRaw.load();
    res["maxAudio"] = engine->getDSP().getDiagnostics().maxAudio.load();
    res["audioVol"] = engine->getAudio().getVolume();
    res["audioMuted"] = engine->getAudio().isMuted();
    res["audioDevice"] = engine->getAudio().getDeviceName();
    res["audioAGCEnabled"] = engine->getDSP().getDemod().isAGCEnabled();
    res["audioAGCGainDB"] = engine->getDSP().getDemod().getAGCGainDB();
    res["fwValid"] = v.valid;
    res["fwMajor"] = v.major;
    res["fwMinor"] = v.minor;
    res["fwPatch"] = v.patch;
    res["fwState"] = v.hwState;
    return res;
  };
  hwTable["getCommandLog"] = [engine](sol::this_state s) {
    sol::state_view lView(s);
    sol::table list = lView.create_table();
    const auto log = engine->getTwinConn().getCommandLog();
    for (int i = 0; i < static_cast<int>(log.size()); ++i) {
      sol::table row = lView.create_table();
      row["timeMs"] = log[i].timeMs;
      row["opcode"] = std::string(log[i].opcode);
      row["ok"] = log[i].ok;
      row["rttMs"] = log[i].rttMs;
      row["detail"] = log[i].detail;
      list[i + 1] = row;
    }
    return list;
  };

  // Setters
  hwTable["setVFO"] = [engine](double f, double k) { engine->postTwinCommand("VFO", [engine, f, k]() { engine->getTwinConn().setVFO(f, k); }); };
  hwTable["setAttenuation"] = [engine](int db) { engine->postTwinCommand("ATTEN", [engine, db]() { engine->getTwinConn().setAtten(db); }); };
  hwTable["setAGCMode"] = [engine](int m) { engine->postTwinCommand("AGC", [engine, m]() { engine->getTwinConn().setAGCMode(m); }); };
  hwTable["setAGCEnabled"] = [engine](bool en) { engine->postTwinCommand("AGC", [engine, en]() { engine->getTwinConn().setAGCMode(en ? 1 : 3); }); };
  hwTable["setISGFreq"] = [engine](double f) { engine->postTwinCommand("ISG_FREQ", [engine, f]() { engine->getTwinConn().setISGFreq(f); }); };
  hwTable["setISGEnable"] = [engine](bool en) { engine->postTwinCommand("ISG_EN", [engine, en]() { engine->getTwinConn().setISGEnable(en); }); };
  hwTable["setHpfBypass"] = [engine](bool bypass) { engine->postTwinCommand("HPF_BYPASS", [engine, bypass]() { engine->getTwinConn().setHpfBypass(bypass); }); };
  hwTable["setBpfIndex"] = [engine](int idx) { engine->postTwinCommand("BPF_SELECT", [engine, idx]() { engine->getTwinConn().setBpfIndex(idx); }); };
  hwTable["setOSDSelect"] = [engine](int sel) { engine->postTwinCommand("OSD_SEL", [engine, sel]() { engine->getTwinConn().setOSDSelect(sel); }); };
  hwTable["startRawDump"] = [engine](sol::optional<double> durSec, sol::optional<std::string> meta) {
    return engine->startRawDump(durSec.value_or(10.0), meta ? meta->c_str() : "");
  };
  hwTable["stopRawDump"] = [engine]() { engine->stopRawDump(); };
  hwTable["getRawDumpStatus"] = [engine](sol::this_state s) {
    const auto st = engine->getRawDumpStatus();
    sol::state_view lView(s);
    sol::table res = lView.create_table();
    const char* stateStr = "idle";
    if (st.state == nexrx::RawIQRecorder::State::recording) stateStr = "recording";
    else if (st.state == nexrx::RawIQRecorder::State::saved) stateStr = "saved";
    else if (st.state == nexrx::RawIQRecorder::State::error) stateStr = "error";
    res["state"] = stateStr;
    res["active"] = st.active;
    res["elapsedSec"] = st.elapsedSec;
    res["targetSec"] = st.targetSec;
    res["framesWritten"] = st.framesWritten;
    res["targetFrames"] = st.targetFrames;
    res["droppedPkts"] = st.droppedPackets;
    res["queueOverruns"] = st.queueOverruns;
    res["fwOverruns"] = st.fwOverrunDelta;
    res["filePath"] = std::string(st.filePath);
    res["error"] = std::string(st.errorMsg);
    return res;
  };

  hwTable["setRFGain"] = [engine](double db) {
    engine->postTwinCommand("RF_GAIN", [engine, db]() {
      int gainDB = static_cast<int>(std::lround(db));
      if (gainDB < 0) {
        gainDB = 0;
      } else if (gainDB > 42) {
        gainDB = 42;
      }
      engine->getTwinConn().setPGAGain(gainDB);
    });
  };
  hwTable["setPGAGain"] = hwTable["setRFGain"];
  auto setOSDOffsetFn = [engine](double k) {
    engine->getDSP().setOSDOffset(k);
    engine->postTwinCommand("VFO", [engine, k]() { engine->getTwinConn().setVFO(engine->getLastVFOHz(), k * 1000.0); });
  };
  hwTable["setOSDOffset"] = setOSDOffsetFn;
  hwTable["setQSDOffset"] = setOSDOffsetFn;
  hwTable["setCalibration"] = [engine](int ch, double gainDB, double phaseDeg, sol::optional<double> alignR, sol::optional<double> alignI) {
    engine->getDSP().setCalibration(ch, static_cast<float>(gainDB), static_cast<float>(phaseDeg),
                                    static_cast<float>(alignR.value_or(1.0)),
                                    static_cast<float>(alignI.value_or(0.0)));
  };
  hwTable["setRFAttenuation"] = hwTable["setAttenuation"];

  lua["hw"] = hwTable;

  // 3. RX Control (rx table)
  sol::table rxTable = lua.create_table();
  rxTable["setModeId"] = [engine](int id) { engine->getDSP().setModeId(id); };
  rxTable["getModeId"] = [engine]() { return engine->getDSP().getModeId(); };
  rxTable["getSignalRms"] = [engine]() { return engine->getDSP().getDiagnostics().signalRms.load(); };
  rxTable["setBfoOffset"] = [engine](float hz) { engine->getDSP().getDemod().setBfoOffset(hz); };
  rxTable["setBandpassEnabled"] = [engine](bool en) { engine->getDSP().getFilter().setBandpassEnabled(en); };
  rxTable["setBandpassCenter"] = [engine](float hz) {
    engine->getDSP().getFilter().setBandpassCenter(hz);
    engine->getDSP().getFilter().recompute();
  };
  rxTable["setBandpassWidth"] = [engine](float hz) {
    engine->getDSP().getFilter().setBandpassWidth(hz);
    engine->getDSP().getFilter().recompute();
  };
  rxTable["setTuningOffset"] = [engine](double hz) { engine->getDSP().setTuningOffset(hz); };
  rxTable["setAudioAGCEnabled"] = [engine](bool en) { engine->getDSP().getDemod().setAGCEnabled(en); };
  rxTable["isAudioAGCEnabled"] = [engine]() { return engine->getDSP().getDemod().isAGCEnabled(); };
  rxTable["getAudioAGCGainDB"] = [engine]() { return engine->getDSP().getDemod().getAGCGainDB(); };
  rxTable["setMute"] = [engine](bool en) { engine->getAudio().setMuted(en); };
  rxTable["setVFO"] = [engine](double f) {
    engine->setLastVFOHz(f);
    engine->getDSP().setVfo(f);
    engine->postTwinCommand("VFO", [engine, f]() { engine->getTwinConn().setVFO(f, engine->getDSP().getOSDOffset() * 1000.0); });
  };
  rxTable["getStats"] = [engine](sol::this_state s) {
    auto& d = engine->getDSP().getDiagnostics();
    sol::state_view lView(s);
    sol::table t = lView.create_table();
    t["rms"] = d.signalRms.load();
    t["maxAudio"] = d.maxAudio.load();
    return t;
  };
  lua["rx"] = rxTable;

  // 4. River / Spectral Renderer (river table, aliased to waterfall)
  sol::table riverTable = lua.create_table();
  riverTable["init"] = [engine](int b, int r) { return engine->getRiver().init(b, r); };
  riverTable["setRange"] = [engine](float minVal, float maxVal) { engine->getRiver().setRange(minVal, maxVal); };
  riverTable["getRange"] = [engine]() { return std::make_tuple(engine->getRiver().getMinDB(), engine->getRiver().getMaxDB()); };
  riverTable["addRow"] = [engine](sol::object obj) {
    if (!obj.is<sol::table>()) return;
    sol::table t = obj.as<sol::table>();
    std::vector<float> data;
    data.reserve(t.size());
    for (int i = 1; i <= static_cast<int>(t.size()); ++i) {
      sol::object item = t[i];
      data.push_back(item.is<float>() ? item.as<float>() : -100.0f);
    }
    engine->getRiver().addRow(data.data(), static_cast<int>(data.size()));
  };
  riverTable["renderRiver"] = [engine](float x, float y, float w, float h,
                                       sol::optional<float> timeSpan, sol::optional<float> timeOffset,
                                       sol::optional<float> freqMinNorm, sol::optional<float> freqMaxNorm) {
    rlDrawRenderBatchActive();
    engine->getRiver().renderRiver(x, y, w, h,
                                   timeSpan.value_or(1.0f),
                                   timeOffset.value_or(0.0f),
                                   freqMinNorm.value_or(0.0f),
                                   freqMaxNorm.value_or(1.0f));
  };
  riverTable["renderLiveTrace"] = [engine](sol::object obj, float x, float y, float w, float h,
                                           sol::optional<float> freqMinNorm, sol::optional<float> freqMaxNorm) {
    if (!obj.is<sol::table>()) return;
    sol::table t = obj.as<sol::table>();
    std::vector<float> data;
    data.reserve(t.size());
    for (int i = 1; i <= static_cast<int>(t.size()); ++i) {
      sol::object item = t[i];
      data.push_back(item.is<float>() ? item.as<float>() : -100.0f);
    }
    rlDrawRenderBatchActive();
    engine->getRiver().renderLiveTrace(data.data(), static_cast<int>(data.size()), x, y, w, h,
                                       freqMinNorm.value_or(0.0f), freqMaxNorm.value_or(1.0f));
  };
  riverTable["renderSpectrum"] = [engine](sol::object obj, float x, float y, float w, float h) {
    if (!obj.is<sol::table>()) return;
    sol::table t = obj.as<sol::table>();
    std::vector<float> data;
    data.reserve(t.size());
    for (int i = 1; i <= static_cast<int>(t.size()); ++i) {
      sol::object item = t[i];
      data.push_back(item.is<float>() ? item.as<float>() : -100.0f);
    }
    rlDrawRenderBatchActive();
    engine->getRiver().renderSpectrum(data.data(), static_cast<int>(data.size()), x, y, w, h);
  };
  riverTable["render"] = [engine](float x, float y, float w, float h, float zoom, float center) {
    rlDrawRenderBatchActive();
    engine->getRiver().render(x, y, w, h, zoom, center);
  };
  riverTable["setColormapData"] = [engine](sol::object obj) {
    if (!obj.is<sol::table>()) return;
    sol::table t = obj.as<sol::table>();
    std::vector<std::tuple<float, uint8_t, uint8_t, uint8_t>> grad;
    for (int i = 1; i <= static_cast<int>(t.size()); ++i) {
      sol::table s = t[i];
      grad.push_back({s[1].get_or(0.0f), static_cast<uint8_t>(s[2].get_or(0)), static_cast<uint8_t>(s[3].get_or(0)), static_cast<uint8_t>(s[4].get_or(0))});
    }
    engine->getRiver().setColormapData(grad);
  };
  riverTable["shiftFrequency"] = [engine](float deltaHz, sol::optional<float> sampleRate) {
    engine->getRiver().shiftFrequency(deltaHz, sampleRate.value_or(static_cast<float>(DSPEngine::inputSampleRate)));
  };
  lua["river"] = riverTable;
  lua["waterfall"] = riverTable;

  // 5. Audio Control (audio table)
  sol::table audioTable = lua.create_table();
  audioTable["isInitialized"] = [engine]() { return true; };
  audioTable["start"] = [engine]() { return engine->getAudio().start(); };
  audioTable["stop"] = [engine]() { engine->getAudio().stop(); };
  audioTable["setVolume"] = [engine](float db) {
    float linear = (db <= -60.0f) ? 0.0f : std::pow(10.0f, db / 20.0f);
    engine->getAudio().setVolume(linear);
  };
  audioTable["setMuted"] = [engine](bool muted) {
    engine->getAudio().setMuted(muted);
  };
  audioTable["setTestTone"] = [engine](bool en) {
    engine->getAudio().setTestTone(en);
  };
  audioTable["seekPlayback"] = [engine](float offsetSec) {
    engine->getDSP().seekPlayback(offsetSec);
  };
  audioTable["stopPlayback"] = [engine]() {
    engine->getDSP().stopPlayback();
  };
  audioTable["isPlaybackActive"] = [engine]() {
    return engine->getDSP().isPlaybackActive();
  };
  audioTable["getPlaybackOffset"] = [engine]() {
    return engine->getDSP().getPlaybackOffsetSec();
  };
  lua["audio"] = audioTable;

  // 6. Common functions
  lua["LOG_ALL"] = 0; lua["LOG_TRACE"] = 1; lua["LOG_DEBUG"] = 2; lua["LOG_INFO"] = 3;
  lua["LOG_WARNING"] = 4; lua["LOG_ERROR"] = 5; lua["LOG_FATAL"] = 6; lua["LOG_NONE"] = 7;

  lua.set_function("print", [](sol::variadic_args args, sol::this_state L) {
    sol::state_view sv(L);
    std::string s = "";
    for (auto arg : args) {
      if (!s.empty()) s += " ";
      s += sv["tostring"](arg).template get<std::string>();
    }
    std::cout << "[LUA] " << s << std::endl;
  });
}

void AppLuaBridge::setFont(Font font) { currentFont = font; }

void AppLuaBridge::drawRect(float x, float y, float w, float h, sol::table color) {
  DrawRectangleRec({x, y, w, h}, tableToColor(color));
}

void AppLuaBridge::drawRectLines(float x, float y, float w, float h, float thickness, sol::table color) {
  DrawRectangleLinesEx({x, y, w, h}, thickness, tableToColor(color));
}

void AppLuaBridge::drawRoundedRect(float x, float y, float w, float h, float radius, sol::table color) {
  DrawRectangleRounded({x, y, w, h}, radius / (h / 2.0f), 8, tableToColor(color));
}

void AppLuaBridge::drawCircle(float x, float y, float radius, sol::table color) {
  DrawCircle(static_cast<int>(x), static_cast<int>(y), radius, tableToColor(color));
}

void AppLuaBridge::drawCircleOutline(float x, float y, float radius, float thickness, sol::table color) {
  DrawCircleLines(static_cast<int>(x), static_cast<int>(y), radius, tableToColor(color));
}

void AppLuaBridge::drawLine(float x1, float y1, float x2, float y2, float thickness, sol::table color) {
  DrawLineEx({x1, y1}, {x2, y2}, thickness, tableToColor(color));
}

void AppLuaBridge::drawText(const char* text, float x, float y, int fontSize, sol::table color) {
  if (currentFont.texture.id == 0) DrawText(text, static_cast<int>(x), static_cast<int>(y), fontSize, tableToColor(color));
  else DrawTextEx(currentFont, text, {x, y}, static_cast<float>(fontSize), 1.0f, tableToColor(color));
}

float AppLuaBridge::measureText(const char* text, int fontSize) {
  if (currentFont.texture.id == 0) return static_cast<float>(MeasureText(text, fontSize));
  return MeasureTextEx(currentFont, text, static_cast<float>(fontSize), 1.0f).x;
}

void AppLuaBridge::traceLog(int logLevel, sol::variadic_args args, sol::this_state L) {
  if (args.size() < 2) return;
  sol::state_view sv(L);
  sol::function format = sv["string"]["format"];
  std::string formatted;
  try {
    if (args.size() == 2) formatted = sv["tostring"](args[1]).template get<std::string>();
    else {
      std::vector<sol::object> formatArgs;
      for (int i = 1; i < static_cast<int>(args.size()); ++i) formatArgs.push_back(args[i]);
      formatted = format(sol::as_args(formatArgs));
    }
    TraceLog(logLevel, "%s", formatted.c_str());
  } catch (...) { TraceLog(LOG_ERROR, "bridge.traceLog format error"); }
}
