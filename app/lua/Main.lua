--[[
   NexRx Application - Main Lua Entry Point
]]

io.stdout:setvbuf("no")
print("[Main] Script loading...")

-- Core systems
require("SetBox")
local R = require("Reactive")

-- UI Framework
local Widget = require("ui.Widget")
local Color = require("ui.Color")
local Stick = require("ui.Stick")
local Layout = require("ui.Layout")

-- Original App UI Modules
local uiState = require("ui.State")
local Hardware = require("Hardware")
local Model = require("Model")
local AppController = require("AppController")
local events = require("Events")
local animate = require("Animate")
local keys = require("Keycodes")
local Modes = require("Modes")
_G.bands = require("Bands")
_G.calibration = require("Calibration")

-- Widget Classes
local Panel = require("ui.Panel")
local SMeter = require("ui.SMeter")
local ActiveTags = require("ui.ActiveTags")
local SignalBox = require("ui.SignalBox")
local Button = require("ui.Button")
local Slider = require("ui.Slider")
local FrequencyDisplay = require("ui.FrequencyDisplay")
local Label = require("ui.Label")
local Waterfall = require("ui.Waterfall")
local Spectrum = require("ui.Spectrum")
local RiverView = require("ui.RiverView")
local FrequencyRuler = require("ui.FrequencyRuler")
local LiveTrace = require("ui.LiveTrace")
local GutterLeft = require("ui.GutterLeft")

_G.lowestFreq = 100.0e3
_G.highestFreq = 30.0e6
_G.sampleRate = 96.0e3
local usableSpan = _G.sampleRate * (300.0 / 384.0)
local halfBand = usableSpan * 0.5
_G.lastSpectrumData = {}
local frameCount = 0
local fps = 0
local rxTree = nil
local riverViewRef = nil
local freqRulerRef = nil
local spectrumTimer = 0.0
local spectrumInterval = 1.0 / 30.0 -- 30 Hz spectrum slice rate (33.333 ms)
local diagOpen = false
local testToneOn = false
local osdSelectMode = 0
local lastSyncedFwOsdSel = nil
local lastDiagSnapshot = nil
local lastFwStateSnapshot = nil
local lastCmdLogSnapshot = nil
local lastDumpStatus = nil
local dumpWasActive = false
local dumpDoneDisplayTimer = 0.0

local function refreshDiagSnapshots(forceState)
  if not hw then return end
  if hw.getDiagnostics then
    lastDiagSnapshot = hw.getDiagnostics()
  end
  if hw.getCommandLog then
    lastCmdLogSnapshot = hw.getCommandLog()
  end
  if (diagOpen or forceState) and Hardware.isHardwareEnabled() and hw.getState then
    lastFwStateSnapshot = hw.getState()
  elseif not Hardware.isHardwareEnabled() then
    lastFwStateSnapshot = nil
  end
end

local function fmtHex(val, width)
  if val == nil then return "nil" end
  return string.format("0x%0" .. tostring(width or 2) .. "X", math.floor(val))
end

local function drawOverlays(width, height)
  local diag = lastDiagSnapshot or (hw and hw.getDiagnostics and hw.getDiagnostics()) or nil
  local isConn = Hardware.isHardwareEnabled() and diag and diag.connected

  if not isConn and not _G.demoMode then
    local bx = 72
    local by = 48
    local bw = math.min(width - 210, 760)
    local bh = 44
    if bw > 240 then
      System.drawRect(bx, by, bw, bh, {0.22, 0.05, 0.05, 0.88})
      System.drawRectLines(bx, by, bw, bh, 1.0, {0.92, 0.32, 0.32, 0.95})
      local errMsg = (diag and diag.lastError and #diag.lastError > 0) and diag.lastError or "No USB or Twin device connected"
      System.drawText("OFFLINE: " .. errMsg, bx + 10, by + 6, 13, {1.0, 0.85, 0.85, 1.0})
      System.drawText("Click OFFLINE (top-left) to reconnect | F12 or Diag for telemetry | --demo for synthetic signals", bx + 10, by + 24, 11, {0.9, 0.72, 0.72, 0.92})
    end
  end

  if not diagOpen then return end

  local pw = math.min(560, math.max(320, width - 80))
  local ph = math.min(height - 64, 620)
  local px = math.max(12, width - pw - 16)
  local py = 48

  System.drawRect(px, py, pw, ph, {0.04, 0.07, 0.13, 0.94})
  System.drawRectLines(px, py, pw, ph, 1.5, {0.28, 0.48, 0.75, 0.95})

  local x0 = px + 12
  local y = py + 10
  local lineH = 15

  System.drawText("Hardware & Link Diagnostics (F12 / Diag to close)", x0, y, 13, {0.65, 0.85, 1.0, 1.0})
  y = y + 20

  -- Link & Host Stream Section
  System.drawText("HOST LINK & STREAM", x0, y, 11, {0.98, 0.82, 0.35, 0.98})
  y = y + lineH
  if diag then
    local fwVerStr = diag.fwValid and string.format("v%d.%d.%d state=%s", diag.fwMajor or 0, diag.fwMinor or 0, diag.fwPatch or 0, tostring(diag.fwState)) or "none"
    System.drawText(string.format("Mode: %s (%s)  Conn: %s  FW: %s",
      tostring(diag.mode or "?"), tostring(diag.endpoint or "-"), tostring(diag.connected), fwVerStr),
      x0, y, 11, {0.9, 0.95, 1.0, 0.95})
    y = y + lineH

    if diag.lastError and #diag.lastError > 0 then
      System.drawText("Error: " .. tostring(diag.lastError), x0, y, 11, {1.0, 0.55, 0.55, 1.0})
      y = y + lineH
    end

    System.drawText(string.format("Stream: %u pkts (%.0f/s)  %u frames (%.1f kSps)  Drop:%u  Ovr:%u",
      diag.pkts or 0, diag.pktsPerSec or 0, diag.frames or 0, diag.ingestKsps or 0,
      diag.drops or 0, diag.overruns or 0),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    System.drawText(string.format("IQ/DSP: NonZero=%u  LastIQ=(%d, %d)  DSP=%.1fkSps  RMS=%.4f  MaxRaw=%.4f",
      diag.nonZeroFrames or 0, diag.lastI or 0, diag.lastQ or 0,
      diag.dspKsps or 0, diag.signalRms or 0, diag.maxRaw or 0),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    System.drawText(string.format("Audio: Gen=%.0fHz  Play=%.0fHz  Fill=%.0f%%  Underruns=%u",
      diag.audioGenRate or 0, diag.audioPlayRate or 0, diag.audioFillPct or 0, diag.audioUnderruns or 0),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    local afAgcStr = string.format("%s(%+.1fdB)",
      (diag.audioAGCEnabled ~= false) and "On" or "Off",
      diag.audioAGCGainDB or 0)
    System.drawText(string.format("Out: MaxAudio=%.4f  Vol=%.2f  Muted=%s  AF_AGC=%s  Tone(F11)=%s  Dev=%s",
      diag.maxAudio or 0, diag.audioVol or 0, tostring(diag.audioMuted), afAgcStr,
      tostring(testToneOn), tostring(diag.audioDevice or "?")),
      x0, y, 10, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    System.drawText(string.format("Ctrl RPC: Tx=%u Ok=%u Err=%u  StatePolls=%u/%u",
      diag.ctrlTx or 0, diag.ctrlOk or 0, diag.ctrlErr or 0, diag.statePollOk or 0, diag.statePolls or 0),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH + 4
  else
    System.drawText("Host diagnostics unavailable", x0, y, 11, {0.8, 0.6, 0.6, 0.9})
    y = y + lineH + 4
  end

  -- Firmware State Section
  System.drawText("FIRMWARE HARDWARE (GSTA)", x0, y, 11, {0.98, 0.82, 0.35, 0.98})
  y = y + lineH
  local st = lastFwStateSnapshot
  if st then
    local oeCol = (st.si5351OE == true) and {0.4, 1.0, 0.55, 1.0} or {1.0, 0.55, 0.45, 1.0}
    System.drawText(string.format("Si5351: OE=%s  Mask=%s  Reg0=%s  Reg3=%s  TCXO=%s",
      tostring(st.si5351OE), fmtHex(st.si5351Mask, 2), fmtHex(st.si5351Reg0, 2),
      fmtHex(st.si5351Reg3, 2), tostring(st.tcxoCount)),
      x0, y, 11, oeCol)
    y = y + lineH

    local agcVal = (st.agc ~= nil) and math.floor(st.agc + 0.5) or 3
    local agcLabel = (agcVal == 0 and "Fast(0)") or (agcVal == 1 and "Med(1)")
                     or (agcVal == 2 and "Slow(2)") or ("Off(" .. tostring(agcVal) .. ")")
    System.drawText(string.format("ADC5140: Ready=%s  ASI=%s  PGA=%sdB  Att=%sdB  AGC=%s  Peak=%s",
      fmtHex(st.adcReady, 2), fmtHex(st.adcAsiSts, 4), tostring(st.pga), tostring(st.atten),
      agcLabel, tostring(st.adcPeak)),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    local osdSelLabel = (st.osdSel == 1) and "OSD0" or ((st.osdSel == 2) and "OSD1" or "Both")
    System.drawText(string.format("Capture: Stream=%s  Raw=%s  Sel=%s  DMA=%s  USB=%s/%s  Ovr=%s",
      tostring(st.streaming), tostring(st.rawStream), osdSelLabel, tostring(st.dmaHalves),
      tostring(st.usbTxOk), tostring(st.usbTxErr), tostring(st.overruns)),
      x0, y, 11, {0.82, 0.9, 0.98, 0.95})
    y = y + lineH

    System.drawText(string.format("TDM Raw: W0=%s  W1=%s  BPF=%s  HPF_Byp=%s",
      fmtHex(st.rawWord0, 8), fmtHex(st.rawWord1, 8),
      tostring(st.bpfIndex), tostring(st.hpfBypass)),
      x0, y, 11, {0.75, 0.85, 0.95, 0.9})
    y = y + lineH

    local phaseLabel = (st.fourPhase == true) and "4ph" or "8ph"
    System.drawText(string.format("Tuners: VFO=%s Hz  Phase=%s  ISG=%s (%s Hz)",
      tostring(st.vfo), phaseLabel, tostring(st.isgEn), tostring(st.isgFreq)),
      x0, y, 11, {0.75, 0.85, 0.95, 0.9})
    y = y + lineH
    if st.clkErrPpm ~= nil then
      System.drawText(string.format("OSD DSP: ClkErr=%+.2f ppm  Phase=%+.1f deg  Coh=%.2f",
        st.clkErrPpm or 0.0, st.osdPhaseDeg or 0.0, st.osdCoherence or 0.0),
        x0, y, 11, {0.68, 0.92, 0.85, 0.95})
      y = y + lineH
    end
    if lastDumpStatus and lastDumpStatus.state ~= "idle" then
      System.drawText(string.format("Raw Dump: %s  %s  %u frames  Drop=%u  Ovr=%u/%u",
        tostring(lastDumpStatus.state), tostring(lastDumpStatus.filePath or ""),
        lastDumpStatus.framesWritten or 0, lastDumpStatus.droppedPkts or 0,
        lastDumpStatus.queueOverruns or 0, lastDumpStatus.fwOverruns or 0),
        x0, y, 11, {0.95, 0.85, 0.65, 0.95})
      y = y + lineH
    end
    y = y + 4
  else
    System.drawText(isConn and "Waiting for GSTA response (or older fw fields missing)" or "Disconnected — connect USB or Twin to poll GSTA",
      x0, y, 11, {0.75, 0.78, 0.85, 0.85})
    y = y + lineH + 4
  end

  -- Recent RPC Command Log
  System.drawText("RECENT RPC COMMAND LOG", x0, y, 11, {0.98, 0.82, 0.35, 0.98})
  y = y + lineH
  local cmdLog = lastCmdLogSnapshot
  if cmdLog and #cmdLog > 0 then
    local maxRows = math.max(1, math.floor((py + ph - y - 10) / lineH))
    local startIdx = math.max(1, #cmdLog - maxRows + 1)
    for i = #cmdLog, startIdx, -1 do
      local entry = cmdLog[i]
      local col = entry.ok and {0.72, 0.96, 0.78, 0.95} or {1.0, 0.55, 0.55, 0.98}
      local line = string.format("T+%.1fs %-4s %-3s %4.1fms %s",
        (entry.timeMs or 0) / 1000.0, tostring(entry.opcode or ""),
        entry.ok and "OK" or "ERR", entry.rttMs or 0, tostring(entry.detail or ""))
      if #line > 74 then line = string.sub(line, 1, 71) .. "..." end
      System.drawText(line, x0, y, 10, col)
      y = y + lineH
    end
  else
    System.drawText("No RPC commands logged yet", x0, y, 11, {0.65, 0.72, 0.82, 0.8})
  end
end

-- Data for widgets
_G.freqEntryText = ""; _G.freqEntryCursor = 0

local frameInput = {
   mouseX = 0, mouseY = 0,
   mouseDown = false, mouseClicked = false, mouseReleased = false,
   mouseWheel = 0
}

local function safeCall(fn, ...)
    local ok, err = xpcall(fn, debug.traceback, ...)
    if not ok then
        print("\n[LUA ERROR] " .. tostring(err) .. "\n")
    end
    return ok, err
end

print("[Main] Script loaded.")

-- Export UI module for C++ hooks
local function renderUI_inner(width, height)
  if not rxTree then return end
  rxTree:layout(0, 0, width, height)

  System.drawRect(0, 0, width, height, {0.05, 0.05, 0.1, 1.0})

  uiState.beginFrame(frameInput)
  rxTree:draw()
  drawOverlays(width, height)
  uiState.endFrame()

  frameInput.mouseClicked = false
  frameInput.mouseReleased = false
  frameInput.mouseWheel = 0
end

local function renderUI(w, h) safeCall(renderUI_inner, w, h) end

local function onResize(w, h)
  if rxTree then safeCall(rxTree.onResize, rxTree, w, h) end
end

local currentMods = 0
_G.isShiftDown = function() return (currentMods & 1) ~= 0 end
_G.isCtrlDown = function() return (currentMods & 2) ~= 0 end
_G.isAltDown = function() return (currentMods & 4) ~= 0 end

local function translateMods(mods)
  local t = {}
  if mods then
    if (mods & 1) ~= 0 then table.insert(t, "input.SHIFT") end
    if (mods & 2) ~= 0 then table.insert(t, "input.CTRL") end
    if (mods & 4) ~= 0 then table.insert(t, "input.ALT") end
  end
  return t
end

local function onMouseMove_inner(x, y)
  frameInput.mouseX, frameInput.mouseY = x, y
  if not rxTree then return end

  local eventData = {
    type = "mouseMotion",
    x = x, y = y,
    modifiers = translateMods(currentMods)
  }

  local activeId = uiState.getActive()
  local activeWidget = activeId and rxTree:findByID(activeId)
  local hit = Widget.updateGlobalMouse(rxTree, x, y)
  local target = activeWidget or hit or rxTree
  target:handleEvent(eventData)
end

local function onMouseMove(x, y) safeCall(onMouseMove_inner, x, y) end

local function onMouseEvent_inner(type, x, y, button, isDown, mods)
  currentMods = mods or currentMods
  frameInput.mouseX, frameInput.mouseY = x, y
  if type == "button" then
    frameInput.mouseDown = isDown
    if isDown then 
        frameInput.mouseClicked = true 
    else 
        frameInput.mouseReleased = true 
    end
  elseif type == "wheel" then
    frameInput.mouseWheel = button
  end

  if not rxTree then return end
  
  local eventData = {
    type = (type == "wheel") and "mouseWheel" or (type == "motion" and "mouseMotion" or "mouseButton"),
    isDown = isDown,
    x = x, y = y,
    delta = (type == "wheel") and button or 0,
    modifiers = translateMods(mods)
  }
  
  if type == "button" then
    eventData.button = (button == 0 and "LEFT") or (button == 1 and "RIGHT") or (button == 2 and "MIDDLE") or "RIGHT"
  end

  local activeId = uiState.getActive()
  local activeWidget = activeId and rxTree:findByID(activeId)
  
  local hit = Widget.updateGlobalMouse(rxTree, x, y)
  local target = (type ~= "wheel" and activeWidget) or hit or rxTree
  
  if freqRulerRef and (freqRulerRef.contextMenuOpen or freqRulerRef.bandMenuOpen) and type == "button" and isDown then
    if target ~= freqRulerRef then
      freqRulerRef.contextMenuOpen = false
      freqRulerRef.bandMenuOpen = false
      freqRulerRef.tuneInputActive = false
    end
  end

  local prevFocus = Widget.getFocused()
  local handled = target:handleEvent(eventData)
  if handled and isDown and type == "button" then 
    if Widget.getFocused() == prevFocus then
      target:setFocus() 
    end
  end

  if type == "button" and not isDown then
    uiState.setActive(nil)
  end

  if not handled then
    handled = rxTree:handleEvent(eventData)
  end
  
  if not handled then
    events.dispatch(eventData, hit or rxTree)
  end
end

local function onMouseEvent(type, x, y, button, isDown, mods)
    safeCall(onMouseEvent_inner, type, x, y, button, isDown, mods)
end

local function onTextInput_inner(text)
  if not rxTree then return end
  local eventData = {
    type = "textInput",
    text = text
  }

  local target = Widget.getFocused() or Widget.getHovered() or rxTree
  local handled = false
  if target then
    handled = target:handleEvent(eventData)
  end
  
  if not handled and target ~= rxTree then
    handled = rxTree:handleEvent(eventData)
  end
  
  if not handled then
    events.dispatch(eventData, target)
  end
end

local function onTextInput(text) safeCall(onTextInput_inner, text) end

local function onKeyEvent_inner(key, isDown, mods)
  currentMods = mods or currentMods
  if not rxTree then return end
  local keyName = keys.getName(key) or tostring(key)

  local eventData = {
    type = "key",
    key = keyName,
    isDown = isDown,
    modifiers = translateMods(mods)
  }

  -- If FrequencyRuler popup text input is open, route keys directly to it first
  if freqRulerRef and (freqRulerRef.contextMenuOpen or freqRulerRef.bandMenuOpen) then
    if freqRulerRef:handleEvent(eventData) then
      return
    end
  end

  -- F11 toggles independent audio test tone (440 Hz)
  if isDown and (keyName == "F11" or key == 300) then
    testToneOn = not testToneOn
    if audio and audio.setTestTone then
      audio.setTestTone(testToneOn)
    end
    refreshDiagSnapshots(false)
    return
  end

  -- F12 toggles Diagnostics overlay
  if isDown and (keyName == "F12" or key == 301) then
    diagOpen = not diagOpen
    refreshDiagSnapshots(true)
    if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
    return
  end

  -- DEL key deletes focused SignalBox (skip while editing text inputs)
  local focusedWidget = Widget.getFocused()
  if isDown and (keyName == "DELETE" or key == 261) and not (focusedWidget and focusedWidget.editing) and riverViewRef then
    if riverViewRef:removeFocusedSignalBox() then
      return
    end
  end

  -- Ctrl+Z / Ctrl+Y undo/redo for SignalBox operations
  if isDown and _G.isCtrlDown() and not _G.isAltDown() and riverViewRef then
    if keyName == "Z" then
      if _G.isShiftDown() then
        riverViewRef:redo()
      else
        riverViewRef:undo()
      end
      return
    elseif keyName == "Y" then
      riverViewRef:redo()
      return
    end
  end

  local target = Widget.getFocused() or Widget.getHovered() or rxTree
  local handled = false
  if target then
    handled = target:handleEvent(eventData)
  end
  
  if not handled and target ~= rxTree then
    handled = rxTree:handleEvent(eventData)
  end

  if not handled then
    events.dispatch(eventData, target)
  end
end

local function onKeyEvent(key, isDown, mods) safeCall(onKeyEvent_inner, key, isDown, mods) end

_G.UI = {
  render = renderUI,
  onResize = onResize,
  onMouseMove = onMouseMove,
  onMouseEvent = onMouseEvent,
  onKeyEvent = onKeyEvent,
  onTextInput = onTextInput
}

function init()
   print("[Main] init() starting...")
   
   uiState.setEventsModule(events)
   
   local configFiles = {
      "config/default.lua",
      "config/settings.lua",
      "config/bands.lua",
      "config/colormaps.lua",
      "config/events.lua"
   }
   for _, file in ipairs(configFiles) do 
      setbox.loadFile(file) 
   end

   AppController.init()
   _G.calibration.init()
   _G.bands.init()
   events.init()
   
   local hostTarget = _G.connectHost or "auto"
   if hw.connect(hostTarget, 5000, 5001) then 
      Hardware.enableHardware() 
      Hardware.enableWaterfall()
      AppController.markAllDirty()
   else
      Hardware.disableHardware()
   end
   refreshDiagSnapshots(true)
   
   if audio.isInitialized() then audio.start() end
   local riverEngine = _G.river or _G.waterfall
   if riverEngine and riverEngine.init then
      riverEngine.init(1024, 1800)
      riverEngine.setRange(Model.waterfall.minDB:get(), Model.waterfall.maxDB:get())
      if _G.colormaps and _G.colormaps[Model.waterfall.colormap:get()] then 
         riverEngine.setColormapData(_G.colormaps[Model.waterfall.colormap:get()]) 
      end
   end

   local initialVFO = Model.rx.VFO.activeValue:get() or 14.074e6
   local initialBand = _G.bands and _G.bands.getBand(Model.rx.selectedBand:get() or "20m")
   local initCenter = Model.spectrumCenterFreq:peek() or initialVFO
   local initFMin = initCenter - halfBand
   local initFMax = initCenter + halfBand
   local diagInit = hw and hw.getDiagnostics and hw.getDiagnostics() or nil
   local useTwinStimuli = (_G.demoMode == true) or (diagInit ~= nil and diagInit.mode == "TWIN")
   local autoMode, autoBw, autoLabel, autoCaller
   if useTwinStimuli then
      autoMode, autoBw, autoLabel, autoCaller = RiverView:getAutoSignalDef(initialVFO)
   else
      autoMode = (initialVFO >= 8.0e6) and "USB" or "LSB"
      autoBw = 2800
      autoLabel = autoMode
      autoCaller = nil
   end

   local riverView = RiverView{
      id = "id-river-view",
      tags = {"widget.RiverView"},
      timeSpan = 30.0,
      timeOffset = 0.0,
      freqMin = initFMin,
      freqMax = initFMax,
      useTwinStimuli = useTwinStimuli,
      metrics = { stick = Stick.TLBR, flexW = 1, flexH = 1 },
      signalBoxes = {
         {
            id = "id-primary-box",
            index = 1,
            mode = autoMode or Model.rx.selectedMode:get() or "USB",
            carrierFreq = initialVFO,
            bandwidth = autoBw or 2800,
            label = autoLabel or "CQ",
            caller = autoCaller
         }
      },
      decoderTracks = _G.demoMode and {
         { freq = 14.074e6, mode = "FT8", callsign = "K1JT", text = "CQ K1JT FN20" },
         { freq = 14.075e6, mode = "FT8", callsign = "W3LPL", text = "K1JT W3LPL -08" },
         { freq = 14.025e6, mode = "CW", callsign = "W1AW", text = "CQ CQ DE W1AW K" },
         { freq = 14.225e6, mode = "USB", callsign = "N2AA", text = "59 IN NY 73" }
      } or {}
   }
   riverViewRef = riverView

   local freqRuler = FrequencyRuler{
      id = "id-freq-ruler",
      tags = {"widget.FrequencyRuler"},
      freqMin = initFMin,
      freqMax = initFMax,
      metrics = { stick = Stick.TRB, prefW = 60, flexH = 1 }
   }
   freqRulerRef = freqRuler

   local liveTrace = LiveTrace{
      id = "id-live-trace",
      tags = {"widget.LiveTrace"},
      freqMinNorm = 0.0,
      freqMaxNorm = 1.0,
      metrics = { stick = Stick.TRB, prefW = 90, flexH = 1 }
   }

   local gutterLeft = GutterLeft{
      id = "id-gutter-left",
      tags = {"widget.GutterLeft"},
      freqMin = initFMin,
      freqMax = initFMax,
      boxes = riverView.signalBoxes,
      metrics = { stick = Stick.TLB, prefW = 84, flexH = 1 }
   }

   local function updateFrequencyRange(fMin, fMax, isFinal)
      fMin = math.max(1.8e6, fMin)
      fMax = math.min(30.0e6, fMax)
      riverView.freqMin = fMin
      riverView.freqMax = fMax
      riverView:layout(riverView.props.x or 0, riverView.props.y or 0, riverView.props.w or 800, riverView.props.h or 450)

      freqRuler.props.freqMin = fMin
      freqRuler.props.freqMax = fMax

      gutterLeft.props.freqMin = fMin
      gutterLeft.props.freqMax = fMax

      local fMinNorm, fMaxNorm = riverView:getNormalizedFreqRange()
      liveTrace.props.freqMinNorm = fMinNorm
      liveTrace.props.freqMaxNorm = fMaxNorm
   end

   local isUpdatingBandFromFreq = false
   local lastHwCenter = Model.spectrumCenterFreq:peek() or 14.074e6
   Model.spectrumCenterFreq:watch(function(newCenter)
      local deltaHz = newCenter - lastHwCenter
      lastHwCenter = newCenter
      if math.abs(deltaHz) > 1.0 then
         if Hardware.isHardwareEnabled() then
            Hardware.setVFO(newCenter)
         end
         if _G.river and _G.river.shiftFrequency then
            _G.river.shiftFrequency(deltaHz, _G.sampleRate or 96e3)
         end
         if _G.bands and _G.bands._getBandForFreq then
            local bName = _G.bands._getBandForFreq(newCenter)
            if bName and bName ~= "OOB" and Model.rx.selectedBand:peek() ~= bName then
               isUpdatingBandFromFreq = true
               Model.rx.selectedBand:set(bName)
               isUpdatingBandFromFreq = false
            end
         end

         local hwMin = newCenter - halfBand
         local hwMax = newCenter + halfBand
         if riverView.freqMax > hwMax or riverView.freqMin < hwMin then
            local curSpan = riverView.freqMax - riverView.freqMin
            local fMin = math.max(hwMin, math.min(hwMax - curSpan, riverView.freqMin))
            local fMax = fMin + curSpan
            updateFrequencyRange(fMin, fMax, true)
         elseif riverView and riverView.layout then
            riverView:layout(riverView.props.x or 0, riverView.props.y or 0, riverView.props.w or 800, riverView.props.h or 450)
         end
      end
   end)

   local function syncDSPToActiveSignalBox()
      local curIdx = Model.selectedSignalBoxIndex:get() or 1
      local activeBox = riverView and riverView.signalBoxes and riverView.signalBoxes[curIdx]
      if not activeBox then return end
      local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
      local carrier = activeBox.carrierFreq or curCenter
      local tuneOffsetHz = carrier - curCenter

      if _G.rx and _G.rx.setTuningOffset then
         _G.rx.setTuningOffset(tuneOffsetHz)
      end

      local mode = activeBox.mode or "USB"
      local modeId = 0
      if mode == "USB" then modeId = 0
      elseif mode == "LSB" then modeId = 1
      elseif mode == "AM" then modeId = 2
      elseif mode == "CW" then modeId = 3
      elseif mode == "NFM" or mode == "FM" then modeId = 4
      end
      if _G.rx and _G.rx.setModeId then
         _G.rx.setModeId(modeId)
      end

      local bw = activeBox.bandwidth or 2800
      local center = 0.0
      if mode == "USB" then
         center = bw * 0.5
      elseif mode == "LSB" then
         center = -bw * 0.5
      elseif mode == "CW" then
         center = (Model.rx and Model.rx.CW and Model.rx.CW.pitch and Model.rx.CW.pitch:peek()) or 700.0
      elseif mode == "AM" or mode == "NFM" or mode == "FM" then
         center = 0.0
      end
      if _G.rx and _G.rx.setBandpassCenter then
         _G.rx.setBandpassCenter(center)
      end
      if _G.rx and _G.rx.setBandpassWidth then
         _G.rx.setBandpassWidth(bw)
      end
   end

   riverView.onSignalBoxesChanged = function(self, boxes)
      gutterLeft.activeBoxes = boxes
      syncDSPToActiveSignalBox()
   end

   riverView.onFrequencyChange = function(self, fMin, fMax, isFinal)
      updateFrequencyRange(fMin, fMax, isFinal)
   end

   freqRuler.onFrequencyChange = function(self, fMin, fMax, isFinal)
      updateFrequencyRange(fMin, fMax, isFinal)
   end

   freqRuler.onSelectBand = function(self, bandName)
      local b = _G.bands and _G.bands.getBand(bandName)
      if b then
         local bLower = b.lowerEdge or b.startHz
         local bUpper = b.upperEdge or b.endHz
         local bandSpan = bUpper - bLower
         local centerFreq
         if bandSpan > usableSpan then
            centerFreq = bLower + halfBand
         else
            centerFreq = (bLower + bUpper) * 0.5
         end

         isUpdatingBandFromFreq = true
         Model.rx.selectedBand:set(bandName)
         isUpdatingBandFromFreq = false
         Model.spectrumCenterFreq:set(centerFreq)
         updateFrequencyRange(centerFreq - halfBand, centerFreq + halfBand, true)
         riverView:tuneActiveSignalBox(centerFreq)
      end
   end

   freqRuler.onSetCenterFrequency = function(self, targetFreq)
      local f = math.max(1.8e6 + halfBand, math.min(30.0e6 - halfBand, targetFreq))
      if _G.bands and _G.bands._getBandForFreq then
         local bName = _G.bands._getBandForFreq(f)
         if bName and bName ~= "OOB" then
            isUpdatingBandFromFreq = true
            Model.rx.selectedBand:set(bName)
            isUpdatingBandFromFreq = false
         end
      end
      Model.spectrumCenterFreq:set(f)
      updateFrequencyRange(f - halfBand, f + halfBand, true)
      riverView:tuneActiveSignalBox(f)
   end
   freqRuler.onManualTune = freqRuler.onSetCenterFrequency

   freqRuler.onZoomPreset = function(self, presetHz)
      local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
      local hwMin = curCenter - halfBand
      local hwMax = curCenter + halfBand
      local span = math.max(5e3, math.min(usableSpan, presetHz))
      local curVisCenter = (riverView.freqMin + riverView.freqMax) * 0.5
      local fMin = curVisCenter - span * 0.5
      local fMax = curVisCenter + span * 0.5
      if fMin < hwMin then
         fMin = hwMin
         fMax = fMin + span
      elseif fMax > hwMax then
         fMax = hwMax
         fMin = fMax - span
      end
      updateFrequencyRange(fMin, fMax, true)
   end

   freqRuler.onCenterVFO = function(self)
      local curIdx = Model.selectedSignalBoxIndex:get() or 1
      local activeBox = riverView.signalBoxes and riverView.signalBoxes[curIdx]
      local vfoFreq = activeBox and activeBox.carrierFreq or Model.get("rx.VFO.activeValue")
      if vfoFreq then
         Model.spectrumCenterFreq:set(vfoFreq)
         updateFrequencyRange(vfoFreq - halfBand, vfoFreq + halfBand, true)
      end
   end

   gutterLeft.onCenterFrequency = function(self, targetFreq)
      local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
      local hwMin = curCenter - halfBand
      local hwMax = curCenter + halfBand
      local span = riverView.freqMax - riverView.freqMin
      local newMin = math.max(hwMin, math.min(hwMax - span, targetFreq - span * 0.5))
      local newMax = newMin + span
      updateFrequencyRange(newMin, newMax, true)
   end

   gutterLeft.onTopPileClick = function(self)
      local targetFreq = nil
      local minAbove = math.huge
      for _, box in ipairs(self.topPileBoxes or {}) do
         local f = box.carrierFreq or box.freq or 0
         if f < minAbove then minAbove = f; targetFreq = f end
      end
      for _, a in ipairs(self.topPileAlerts or {}) do
         local f = a.freq or 0
         if f < minAbove then minAbove = f; targetFreq = f end
      end
      if targetFreq then
         self:onCenterFrequency(targetFreq)
      else
         local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
         local hwMax = curCenter + halfBand
         local span = riverView.freqMax - riverView.freqMin
         local newMax = math.min(hwMax, riverView.freqMax + span * 0.5)
         local newMin = newMax - span
         updateFrequencyRange(newMin, newMax, true)
      end
   end

   gutterLeft.onBottomPileClick = function(self)
      local targetFreq = nil
      local maxBelow = -math.huge
      for _, box in ipairs(self.bottomPileBoxes or {}) do
         local f = box.carrierFreq or box.freq or 0
         if f > maxBelow then maxBelow = f; targetFreq = f end
      end
      for _, a in ipairs(self.bottomPileAlerts or {}) do
         local f = a.freq or 0
         if f > maxBelow then maxBelow = f; targetFreq = f end
      end
      if targetFreq then
         self:onCenterFrequency(targetFreq)
      else
         local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
         local hwMin = curCenter - halfBand
         local span = riverView.freqMax - riverView.freqMin
         local newMin = math.max(hwMin, riverView.freqMin - span * 0.5)
         local newMax = newMin + span
         updateFrequencyRange(newMin, newMax, true)
      end
   end

   gutterLeft.onSelectBox = function(self, idx)
      if riverView and riverView.signalBoxes and riverView.signalBoxes[idx] then
         for i, b in ipairs(riverView.signalBoxes) do
            if i ~= idx and b.stopPlayback then b:stopPlayback() end
         end
         local box = riverView.signalBoxes[idx]
         box:setFocus()
         Model.set("rx.VFO.activeValue", box.carrierFreq)
         Model.set("rx.selectedMode", box.mode)
         riverView:layout(riverView.props.x or 0, riverView.props.y or 0, riverView.props.w or 800, riverView.props.h or 450)
      end
   end

   -- Reactive synchronization between VFO, Mode, Band, and The River
   Model.rx.VFO.activeValue:watch(function(freq)
      if riverView and freq then
         local activeIdx = Model.selectedSignalBoxIndex:get() or 1
         if riverView.signalBoxes and riverView.signalBoxes[activeIdx] then
            riverView.signalBoxes[activeIdx].carrierFreq = freq
         end
         if gutterLeft and gutterLeft.activeBoxes and gutterLeft.activeBoxes[activeIdx] then
            gutterLeft.activeBoxes[activeIdx].carrierFreq = freq
         end
      end
      syncDSPToActiveSignalBox()
   end)

   Model.rx.selectedMode:watch(function(mode)
      if riverView and mode then
         local activeIdx = Model.selectedSignalBoxIndex:get() or 1
         if riverView.signalBoxes and riverView.signalBoxes[activeIdx] then
            riverView.signalBoxes[activeIdx].mode = mode
         end
      end
      syncDSPToActiveSignalBox()
   end)

   Model.selectedSignalBoxIndex:watch(function(idx)
      if riverView and riverView.signalBoxes and idx then
         for i, b in ipairs(riverView.signalBoxes) do
            if i ~= idx and b.stopPlayback then
               b:stopPlayback()
            end
         end
         local box = riverView.signalBoxes[idx]
         if box then
            box:setFocus()
            Model.set("rx.VFO.activeValue", box.carrierFreq)
            Model.set("rx.selectedMode", box.mode)
         end
      end
      syncDSPToActiveSignalBox()
   end)

   Model.rx.selectedBand:watch(function(bandName)
      if isUpdatingBandFromFreq then return end
      if _G.bands and bandName then
         local b = _G.bands.getBand(bandName)
         if b and riverView then
            local bLower = b.lowerEdge or b.startHz
            local bUpper = b.upperEdge or b.endHz
            local curCenter = Model.spectrumCenterFreq:peek() or 14.074e6
            if curCenter >= bLower and curCenter <= bUpper then
               return
            end
            local bandSpan = bUpper - bLower
            local centerFreq
            if bandSpan > usableSpan then
               centerFreq = bLower + halfBand
            else
               centerFreq = (bLower + bUpper) * 0.5
            end
            if Model.spectrumCenterFreq:peek() ~= centerFreq then
               Model.spectrumCenterFreq:set(centerFreq)
               updateFrequencyRange(centerFreq - halfBand, centerFreq + halfBand, true)
               riverView:tuneActiveSignalBox(centerFreq)
            end
         end
      end
   end)

   -- Initial synchronization across all River widgets
   updateFrequencyRange(initFMin, initFMax)
   syncDSPToActiveSignalBox()

   -- Keep DSP tuning offset synced whenever baseband center moves
   Model.spectrumCenterFreq:watch(function()
      syncDSPToActiveSignalBox()
   end)

   local topBarCenterObs = {
      get = function() return Model.spectrumCenterFreq:get() end,
      set = function(_, val)
         local f = math.max(100.0e3, math.min(30.0e6, val or 14.074e6))
         local curSpan = (riverView and riverView.freqMax and riverView.freqMin)
            and (riverView.freqMax - riverView.freqMin) or usableSpan
         Model.spectrumCenterFreq:set(f)
         updateFrequencyRange(f - curSpan * 0.5, f + curSpan * 0.5, true)
      end
   }

   local topBarPgaObs = {
      get = function() return Model.rx.RF.gainDB:get() end,
      set = function(_, val)
         local g = math.floor(math.max(0, math.min(42, val or 0)) + 0.5)
         Model.set("rx.RF.gainDB", g)
      end
   }

   local topBarAttenObs = {
      get = function() return Model.rx.RF.attenuationDB:get() end,
      set = function(_, val)
         local a = math.floor((math.max(0, math.min(45, val or 0)) + 1.5) / 3) * 3
         Model.set("rx.RF.attenuationDB", a)
      end
   }

   local topBarConnBtn = Button{
      id = "id-conn-status",
      text = "OFFLINE",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.L, prefW = 72, prefH = 24, margin = { left = 4, right = 3, top = 8 } },
      onClick = function()
         local ok = hw and hw.reconnect and hw.reconnect() or false
         if ok then
            Hardware.enableHardware()
            Hardware.enableWaterfall()
            AppController.markAllDirty()
         else
            Hardware.disableHardware()
         end
         refreshDiagSnapshots(true)
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   local topBarModeButtons = {}
   local topBarKids = {
      topBarConnBtn,
      Widget.Label{ text = "Ctr:", fontSize = 12, metrics = {stick = Stick.L, prefW = 24, margin = {left = 2, right = 2, top = 13}} },
      FrequencyDisplay{ id = "id-center-freq", fontSize = 15, valueObs = topBarCenterObs, metrics = {stick = Stick.L, prefW = 112, prefH = 26, margin = {right = 4, top = 7}} },
   }

   for _, m in ipairs({"USB", "LSB", "CW", "AM", "NFM"}) do
      local modeName = m
      local btn = Button{
         id = "id-topbar-mode-" .. modeName,
         text = modeName,
         fontSize = 12,
         borderRadius = 4,
         metrics = { stick = Stick.L, prefW = 32, prefH = 24, margin = { right = 2, top = 8 } },
         onClick = function()
            local curIdx = Model.selectedSignalBoxIndex:peek() or 1
            local activeBox = riverView and riverView.signalBoxes and riverView.signalBoxes[curIdx]
            if activeBox and activeBox.setMode then
               activeBox:setMode(modeName)
            else
               Model.set("rx.selectedMode", modeName)
            end
            syncDSPToActiveSignalBox()
         end
      }
      topBarModeButtons[modeName] = btn
      table.insert(topBarKids, btn)
   end

   local topBarRfAgcBtn = Button{
      id = "id-rf-agc",
      text = "RF AGC:Off",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.L, prefW = 70, prefH = 24, margin = { left = 2, right = 2, top = 8 } },
      onClick = function()
         local curEn = Model.rx.AGC and Model.rx.AGC.enabled and Model.rx.AGC.enabled:peek() or false
         local curMode = curEn and math.floor((Model.rx.AGC.mode:peek() or 3) + 0.5) or 3
         local nextMode = (curMode + 3) % 4
         Model.set("rx.AGC.mode", nextMode)
         Model.set("rx.AGC.enabled", nextMode ~= 3)
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   local topBarAfAgcBtn = Button{
      id = "id-af-agc",
      text = "AF AGC:On",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.L, prefW = 64, prefH = 24, margin = { right = 4, top = 8 } },
      onClick = function()
         local cur = Model.rx.AGC and Model.rx.AGC.audioEnabled and Model.rx.AGC.audioEnabled:peek()
         if cur == nil then cur = true end
         Model.set("rx.AGC.audioEnabled", not cur)
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   local topBarIsgBtn = Button{
      id = "id-isg-toggle",
      text = "ISG",
      fontSize = 12,
      borderRadius = 4,
      metrics = { stick = Stick.L, prefW = 32, prefH = 24, margin = { left = 2, right = 2, top = 8 } },
      onClick = function()
         local cur = Model.ISG and Model.ISG.enabled:peek() or false
         Model.set("ISG.enabled", not cur)
      end
   }

   local topBarOsdBtn = Button{
      id = "id-osd-select",
      text = "OSD:Both",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.R, prefW = 60, prefH = 24, margin = { right = 4, top = 8 } },
      onClick = function()
         osdSelectMode = (osdSelectMode + 1) % 3
         if Hardware.isHardwareEnabled() and hw and hw.setOSDSelect then
            hw.setOSDSelect(osdSelectMode)
         end
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   local topBarDumpBtn = Button{
      id = "id-raw-dump",
      text = "Dump 10s",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.R, prefW = 74, prefH = 24, margin = { right = 4, top = 8 } },
      onClick = function()
         if not hw or not hw.getRawDumpStatus then
            print("[RawDump] ERROR: hw.getRawDumpStatus unavailable (rebuild C++ app binary)")
            return
         end
         local st = hw.getRawDumpStatus()
         if st and st.active then
            if hw.stopRawDump then hw.stopRawDump() end
         else
            local diag = (hw.getDiagnostics and hw.getDiagnostics()) or lastDiagSnapshot
            if not diag or not diag.connected or diag.mode ~= "USB" then
               print("[RawDump] Ignored click: connected=" .. tostring(diag and diag.connected) .. " mode=" .. tostring(diag and diag.mode))
            elseif hw.startRawDump then
               local fw = lastFwStateSnapshot
               local vfo = (fw and fw.vfo) or (Model.spectrumCenterFreq and Model.spectrumCenterFreq:peek()) or 0
               local osdOff = (Model.OSD and Model.OSD.offsetK and Model.OSD.offsetK:peek()) or 12
               local pga = (fw and fw.pga) or (Model.rx and Model.rx.RF and Model.rx.RF.gainDB and Model.rx.RF.gainDB:peek()) or 0
               local att = (fw and fw.atten) or (Model.rx and Model.rx.RF and Model.rx.RF.attenuationDB and Model.rx.RF.attenuationDB:peek()) or 0
               local bpf = (fw and fw.bpfIndex) or -1
               local hpfByp = (fw and fw.hpfBypass ~= nil) and tostring(fw.hpfBypass) or "unknown"
               local isgEn = (fw and fw.isgEn ~= nil) and tostring(fw.isgEn) or "false"
               local isgFreq = (fw and fw.isgFreq) or 0
               local fourPh = (fw and fw.fourPhase ~= nil) and tostring(fw.fourPhase) or "false"
               local meta = string.format("vfo=%.0f osdOff=%.1fkHz pga=%sdB att=%sdB bpf=%s hpfByp=%s isg=%s(%.0fHz) 4ph=%s osdSel=%d",
                  vfo, osdOff, tostring(pga), tostring(att), tostring(bpf), hpfByp, isgEn, isgFreq, fourPh, osdSelectMode)
               if not hw.startRawDump(10.0, meta) then
                  print("[RawDump] startRawDump returned false")
               end
            end
         end
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   local topBarDiagBtn = Button{
      id = "id-diag-toggle",
      text = "Diag",
      fontSize = 11,
      borderRadius = 4,
      metrics = { stick = Stick.R, prefW = 38, prefH = 24, margin = { right = 4, top = 8 } },
      onClick = function()
         diagOpen = not diagOpen
         refreshDiagSnapshots(true)
         if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
      end
   }

   table.insert(topBarKids, Widget.Label{ text = "PGA:", fontSize = 12, metrics = {stick = Stick.L, prefW = 28, margin = {left = 2, right = 1, top = 13}} })
   table.insert(topBarKids, Slider{ id = "id-rx-gain", valueObs = topBarPgaObs, minVal = 0, maxVal = 42, metrics = { stick = Stick.L, prefW = 54, prefH = 20, margin = {right = 2, top = 10}} })
   table.insert(topBarKids, Label{ id = "id-pga-val", fontSize = 12, metrics = {stick = Stick.L, prefW = 30, margin = {right = 3, top = 13}}, getText = function() return string.format("%ddB", math.floor((Model.rx.RF.gainDB:get() or 0) + 0.5)) end })

   table.insert(topBarKids, Widget.Label{ text = "Att:", fontSize = 12, metrics = {stick = Stick.L, prefW = 24, margin = {right = 1, top = 13}} })
   table.insert(topBarKids, Slider{ id = "id-rx-atten", valueObs = topBarAttenObs, minVal = 0, maxVal = 45, metrics = { stick = Stick.L, prefW = 54, prefH = 20, margin = {right = 2, top = 10}} })
   table.insert(topBarKids, Label{ id = "id-atten-val", fontSize = 12, metrics = {stick = Stick.L, prefW = 30, margin = {right = 3, top = 13}}, getText = function() return string.format("%ddB", math.floor((Model.rx.RF.attenuationDB:get() or 0) + 0.5)) end })

   table.insert(topBarKids, topBarRfAgcBtn)
   table.insert(topBarKids, topBarAfAgcBtn)
   table.insert(topBarKids, topBarIsgBtn)
   table.insert(topBarKids, FrequencyDisplay{ id = "id-isg-freq", fontSize = 15, valueObs = Model.ISG.frequencyHz, metrics = {stick = Stick.L, prefW = 112, prefH = 26, margin = {right = 4, top = 7}} })

   table.insert(topBarKids, Widget.Spacer{ name = "top-bar-spacer", metrics = { stick = Stick.L, flexW = 1 } })
   table.insert(topBarKids, topBarDumpBtn)
   table.insert(topBarKids, topBarOsdBtn)
   table.insert(topBarKids, topBarDiagBtn)
   table.insert(topBarKids, Widget.Label{ text = "Vol:", fontSize = 12, metrics = {stick = Stick.R, prefW = 24, margin = {right = 2, top = 13}} })
   table.insert(topBarKids, Slider{ id = "id-rx-vol", valueObs = Model.rx.volume.DB, minVal = -60, maxVal = 0, metrics = { stick = Stick.R, prefW = 52, prefH = 20, margin = {right = 4, top = 10}} })
   table.insert(topBarKids, Widget.Label{ id = "fpsLabel", text = "0 FPS", fontSize = 12, metrics = {stick = Stick.R, prefW = 44, margin = {right = 4, top = 13}} })

   rxTree = Widget.Window{
      name = "id-root-window",
      kids = {
         Widget.Column{
            name = "rootColumn",
            metrics = { stick = Stick.TLBR, flexW = 1, flexH = 1 },
            kids = {
               Widget.Row{
                  name = "top-bar", metrics = { stick = Stick.TLR, prefH = 40 },
                  backgroundColor = Color("#0b1220"),
                  interactive = false,
                  kids = topBarKids
               },
               Widget.Row{
                  name = "river-workspace", metrics = { stick = Stick.TLBR, flexW = 1, flexH = 1 },
                  kids = {
                     gutterLeft,
                     riverView,
                     liveTrace,
                     freqRuler
                  }
               }
            }
         }
      }
   }

   _G._updateTopBarIndicators = function()
      local curIdx = Model.selectedSignalBoxIndex:peek() or 1
      local activeBox = riverView and riverView.signalBoxes and riverView.signalBoxes[curIdx]
      local curMode = (activeBox and activeBox.mode) or Model.rx.selectedMode:peek() or "USB"
      if curMode == "FM" then curMode = "NFM" end
      for modeName, btn in pairs(topBarModeButtons) do
         local active = (curMode == modeName)
         btn.props.selected = active
         btn.props.background = active and "#facc15" or "#1e293b"
         btn.props.foreground = active and "#0f172a" or "#cbd5e1"
         btn.props.border = active and "#fde047" or "#334155"
      end
      local isgOn = Model.ISG and Model.ISG.enabled:peek() or false
      topBarIsgBtn.props.selected = isgOn
      topBarIsgBtn.props.background = isgOn and "#dc2626" or "#1e293b"
      topBarIsgBtn.props.border = isgOn and "#f87171" or "#334155"
      topBarIsgBtn.props.foreground = "#ffffff"

      local diag = lastDiagSnapshot or (hw and hw.getDiagnostics and hw.getDiagnostics()) or nil
      if riverViewRef then
         riverViewRef.useTwinStimuli = (_G.demoMode == true) or (diag ~= nil and diag.mode == "TWIN")
      end
      if diag and diag.connected then
         if diag.mode == "USB" then
            if (diag.ingestKsps or 0) > 10.0 then
               topBarConnBtn.props.text = string.format("USB %.0fk", diag.ingestKsps)
               topBarConnBtn.props.background = "#15803d"
               topBarConnBtn.props.border = "#4ade80"
            else
               topBarConnBtn.props.text = "USB 0k"
               topBarConnBtn.props.background = "#b45309"
               topBarConnBtn.props.border = "#fbbf24"
            end
         elseif diag.mode == "TWIN" then
            topBarConnBtn.props.text = ((diag.ingestKsps or 0) > 10.0) and string.format("TWIN %.0fk", diag.ingestKsps) or "TWIN"
            topBarConnBtn.props.background = "#1d4ed8"
            topBarConnBtn.props.border = "#60a5fa"
         else
            topBarConnBtn.props.text = tostring(diag.mode or "ONLINE")
            topBarConnBtn.props.background = "#15803d"
            topBarConnBtn.props.border = "#4ade80"
         end
      elseif _G.demoMode then
         topBarConnBtn.props.text = "DEMO"
         topBarConnBtn.props.background = "#6d28d9"
         topBarConnBtn.props.border = "#a78bfa"
      else
         topBarConnBtn.props.text = "OFFLINE"
         topBarConnBtn.props.background = "#991b1b"
         topBarConnBtn.props.border = "#f87171"
      end
      topBarConnBtn.props.foreground = "#ffffff"

      local st = lastFwStateSnapshot
      if st and st.osdSel ~= nil then
         local fwSel = math.floor(st.osdSel)
         if fwSel ~= lastSyncedFwOsdSel then
            lastSyncedFwOsdSel = fwSel
            osdSelectMode = fwSel
         end
      end
      if osdSelectMode == 1 then
         topBarOsdBtn.props.text = "OSD:0"
         topBarOsdBtn.props.background = "#0f766e"
         topBarOsdBtn.props.border = "#2dd4bf"
      elseif osdSelectMode == 2 then
         topBarOsdBtn.props.text = "OSD:1"
         topBarOsdBtn.props.background = "#b45309"
         topBarOsdBtn.props.border = "#fbbf24"
      else
         topBarOsdBtn.props.text = "OSD:Both"
         topBarOsdBtn.props.background = "#1e293b"
         topBarOsdBtn.props.border = "#334155"
      end
      topBarOsdBtn.props.foreground = "#ffffff"

      topBarDiagBtn.props.selected = diagOpen
      topBarDiagBtn.props.background = diagOpen and "#d97706" or "#1e293b"
      topBarDiagBtn.props.border = diagOpen and "#fbbf24" or "#334155"
      topBarDiagBtn.props.foreground = "#ffffff"

      lastDumpStatus = (hw and hw.getRawDumpStatus) and hw.getRawDumpStatus() or nil
      local usbReady = (diag ~= nil and diag.connected and diag.mode == "USB")
      if lastDumpStatus and lastDumpStatus.active then
         local rem = math.max(0.0, (lastDumpStatus.targetSec or 10.0) - (lastDumpStatus.elapsedSec or 0.0))
         topBarDumpBtn.props.text = string.format("Rec %.1fs", rem)
         topBarDumpBtn.props.background = "#dc2626"
         topBarDumpBtn.props.border = "#f87171"
         topBarDumpBtn.props.foreground = "#ffffff"
         topBarDumpBtn.props.selected = true
      elseif dumpDoneDisplayTimer > 0.0 and lastDumpStatus and lastDumpStatus.state == "saved" then
         topBarDumpBtn.props.text = "Saved!"
         topBarDumpBtn.props.background = "#15803d"
         topBarDumpBtn.props.border = "#4ade80"
         topBarDumpBtn.props.foreground = "#ffffff"
         topBarDumpBtn.props.selected = false
      elseif dumpDoneDisplayTimer > 0.0 and lastDumpStatus and lastDumpStatus.state == "error" then
         topBarDumpBtn.props.text = "Dump Err"
         topBarDumpBtn.props.background = "#b45309"
         topBarDumpBtn.props.border = "#fbbf24"
         topBarDumpBtn.props.foreground = "#ffffff"
         topBarDumpBtn.props.selected = false
      elseif usbReady then
         topBarDumpBtn.props.text = "Dump 10s"
         topBarDumpBtn.props.background = "#1e293b"
         topBarDumpBtn.props.border = "#334155"
         topBarDumpBtn.props.foreground = "#ffffff"
         topBarDumpBtn.props.selected = false
      else
         topBarDumpBtn.props.text = "Dump 10s"
         topBarDumpBtn.props.background = "#0f172a"
         topBarDumpBtn.props.border = "#1e293b"
         topBarDumpBtn.props.foreground = "#64748b"
         topBarDumpBtn.props.selected = false
      end

      local rfAgcEn = Model.rx.AGC and Model.rx.AGC.enabled and Model.rx.AGC.enabled:peek() or false
      local rfAgcMode = rfAgcEn and math.floor((Model.rx.AGC.mode:peek() or 3) + 0.5) or 3
      if rfAgcMode == 0 then
         topBarRfAgcBtn.props.text = "RF AGC:Fast"
         topBarRfAgcBtn.props.background = "#b45309"
         topBarRfAgcBtn.props.border = "#fbbf24"
         topBarRfAgcBtn.props.selected = true
      elseif rfAgcMode == 1 then
         topBarRfAgcBtn.props.text = "RF AGC:Med"
         topBarRfAgcBtn.props.background = "#1d4ed8"
         topBarRfAgcBtn.props.border = "#60a5fa"
         topBarRfAgcBtn.props.selected = true
      elseif rfAgcMode == 2 then
         topBarRfAgcBtn.props.text = "RF AGC:Slow"
         topBarRfAgcBtn.props.background = "#0f766e"
         topBarRfAgcBtn.props.border = "#2dd4bf"
         topBarRfAgcBtn.props.selected = true
      else
         topBarRfAgcBtn.props.text = "RF AGC:Off"
         topBarRfAgcBtn.props.background = "#1e293b"
         topBarRfAgcBtn.props.border = "#334155"
         topBarRfAgcBtn.props.selected = false
      end
      topBarRfAgcBtn.props.foreground = "#ffffff"

      local afAgcOn = Model.rx.AGC and Model.rx.AGC.audioEnabled and Model.rx.AGC.audioEnabled:peek()
      if afAgcOn == nil then afAgcOn = true end
      topBarAfAgcBtn.props.selected = afAgcOn
      topBarAfAgcBtn.props.text = afAgcOn and "AF AGC:On" or "AF AGC:Off"
      topBarAfAgcBtn.props.background = afAgcOn and "#15803d" or "#1e293b"
      topBarAfAgcBtn.props.border = afAgcOn and "#4ade80" or "#334155"
      topBarAfAgcBtn.props.foreground = "#ffffff"
   end

   R.watch(function()
      Model.rx.AGC.mode:get()
      Model.rx.AGC.enabled:get()
      Model.rx.AGC.audioEnabled:get()
      if _G._updateTopBarIndicators then _G._updateTopBarIndicators() end
   end)
   _G._updateTopBarIndicators()
   
   local sw, sh = 1280, 720
   if System.getWindowSize then
       local w, h = System.getWindowSize()
       if w and h then sw, sh = w, h end
   end
   rxTree:layout(0, 0, sw, sh)

   print("[Main] init() complete. The River workspace active.")
end

function update(dt)
   _G.frameCount = (_G.frameCount or 0) + 1
   animate.update(dt)
   
   fps = 1.0 / dt
   local fpsLabel = rxTree:findByName("fpsLabel")
   if fpsLabel then
      fpsLabel.props.text = string.format("%.0f FPS", fps)
   end

   AppController.sync()
   if (_G.frameCount % 6) == 0 then
      refreshDiagSnapshots(false)
   end
   local curDump = (hw and hw.getRawDumpStatus) and hw.getRawDumpStatus() or nil
   local curDumpActive = (curDump ~= nil and curDump.active == true)
   if dumpWasActive and not curDumpActive then
      dumpDoneDisplayTimer = 3.0
   end
   dumpWasActive = curDumpActive
   if dumpDoneDisplayTimer > 0.0 then
      dumpDoneDisplayTimer = math.max(0.0, dumpDoneDisplayTimer - (dt or 0.0))
   end
   if _G._updateTopBarIndicators then
      _G._updateTopBarIndicators()
   end

   if riverViewRef and riverViewRef.getNormalizedFreqRange then
      local fMinNorm, fMaxNorm = riverViewRef:getNormalizedFreqRange()
      local liveTrace = rxTree and rxTree:findByName("id-live-trace")
      if liveTrace then
         liveTrace.props.freqMinNorm = fMinNorm
         liveTrace.props.freqMaxNorm = fMaxNorm
      end
   end
   
   if Hardware.isHardwareEnabled() then
      if _G.frameCount % 10 == 0 then AppController.pollState() end
   end

   local riverEngine = _G.river or _G.waterfall
   local stepDt = dt or (1.0 / 60.0)
   if stepDt > 0.2 then stepDt = 0.2 end
   spectrumTimer = spectrumTimer + stepDt

   while spectrumTimer >= spectrumInterval do
      spectrumTimer = spectrumTimer - spectrumInterval
      if curDumpActive then
         -- Pause River updates while raw 8-channel USB dump is active
      elseif Hardware.isHardwareEnabled() then
         local hwSpec = Hardware.getSpectrum()
         if hwSpec and #hwSpec > 0 then 
            _G.lastSpectrumData = hwSpec
            if riverEngine and riverEngine.addRow then
               riverEngine.addRow(_G.lastSpectrumData)
            end
         end
      elseif _G.demoMode then
         local dummy = {}
         local noiseFloor = -105
         for i = 1, 1024 do
            dummy[i] = noiseFloor + 8 * math.sin(i / 60 + _G.frameCount / 25) + 4 * math.random()
         end

         -- Inject simulated spectral peaks matching decoder tracks and active VFO
         local hwCenter = (Model.spectrumCenterFreq and Model.spectrumCenterFreq:peek()) or (riverViewRef and riverViewRef.hwCenterFreq) or 14.074e6
         local hwBw = _G.sampleRate or (riverViewRef and riverViewRef.hwBandwidth) or 96e3
         local hwMin = hwCenter - hwBw / 2

         local function addPeak(freq, strengthDb, widthBins)
            local bin = 1 + math.floor(((freq - hwMin) / hwBw) * 1024)
            for off = -widthBins, widthBins do
               local b = bin + off
               if b >= 1 and b <= 1024 then
                  local attenuation = (off * off) * (18.0 / (widthBins * widthBins))
                  local p = strengthDb - attenuation
                  if p > dummy[b] then dummy[b] = p end
               end
            end
         end

         -- FT8 signals at 14.074 MHz (distinct sharp tones)
         addPeak(14.074e6, -55, 3)
         addPeak(14.074350e6, -60, 2)
         addPeak(14.075e6, -68, 3)

         -- CW signal at 14.025 MHz
         addPeak(14.025e6, -48, 2)

         -- SSB phone signal at 14.200 and 14.225 MHz
         addPeak(14.200e6, -46, 6)
         addPeak(14.225e6, -62, 8)

         -- AM beacon on 14.250 MHz
         addPeak(14.250e6, -50, 8)

         -- WWV 15 MHz AM signal
         addPeak(15.000e6, -45, 10)

         -- Tuned VFO carrier peak
         local vfo = Model.rx.VFO.activeValue:get() or 14.074e6
         addPeak(vfo, -50, 4)

         _G.lastSpectrumData = dummy
         if riverEngine and riverEngine.addRow then
            riverEngine.addRow(_G.lastSpectrumData)
         end
      else
         _G.lastSpectrumData = {}
      end
   end
end
return UI
