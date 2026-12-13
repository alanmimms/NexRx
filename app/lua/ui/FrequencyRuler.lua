--[[
  FrequencyRuler.lua - Vertical frequency ruler for The River

  Golden Reference for Lua UI architecture:
  - Interactive sub-controls are real child widgets with inline callbacks.
  - No manual coordinate hit-testing in onEvent() or contains().
  - drawSelf() and onEvent() handle only ruler-native rendering and gestures.
]]

local setbox = require("SetBox")
local state = require("ui.State")
local Widget = require("ui.Widget")
local Panel = require("ui.Panel")
local Popover = require("ui.Popover")
local Button = require("ui.Button")
local TextInput = require("ui.TextInput")
local Label = require("ui.Label")
local Divider = require("ui.Divider")
local Model = require("Model")
local Bands = require("Bands")

local FrequencyRuler = Widget.mkType("FrequencyRuler", Widget)

local DEFAULT_SAMPLE_RATE_HZ = 96e3
local USABLE_PASSBAND_RATIO = 75.0 / 96.0
local LOW_RATE_THRESHOLD_HZ = 100e3
local MIN_HF_FREQ_HZ = 1.8e6
local MAX_HF_FREQ_HZ = 30.0e6
local MIN_ZOOM_SPAN_HZ = 10e3
local ZOOM_MATCH_TOLERANCE_HZ = 5e3
local WHEEL_ZOOM_IN_FACTOR = 0.85
local WHEEL_ZOOM_OUT_FACTOR = 1.15
local DRAG_STEP_THRESHOLD_PX = 20
local TARGET_TICK_SPACING_PX = 36
local MIN_TICK_COUNT = 4
local POPOVER_WIDTH_PX = 162

local BAND_LIST = Bands.getList()
local TICK_STEPS_HZ = { 1e3, 2e3, 5e3, 10e3, 25e3, 50e3, 100e3, 200e3 }

local LOW_RATE_ZOOM_PRESETS = {
  { label = "75k", span = 75e3 },
  { label = "50k", span = 50e3 },
  { label = "25k", span = 25e3 },
  { label = "10k", span = 10e3 },
  { label = "5k", span = 5e3 },
}

local HIGH_RATE_ZOOM_PRESETS = {
  { label = "300k", span = 300e3 },
  { label = "100k", span = 100e3 },
  { label = "50k", span = 50e3 },
  { label = "25k", span = 25e3 },
  { label = "10k", span = 10e3 },
}

local function getUsablePassband()
  local span = (_G.sampleRate or DEFAULT_SAMPLE_RATE_HZ) * USABLE_PASSBAND_RATIO
  return span, span * 0.5
end

local function selectTickStep(rawStepHz)
  for i = 1, #TICK_STEPS_HZ do
    if rawStepHz <= TICK_STEPS_HZ[i] then
      return TICK_STEPS_HZ[i]
    end
  end
  return TICK_STEPS_HZ[#TICK_STEPS_HZ]
end

setbox.rule {
  id = "frequency-ruler-defaults",
  tags = { "widget.FrequencyRuler" },
  priority = -1000,
  apply = {
    prefW = 60,
    prefH = 300,
    rulerH = 22,
    background = "#0c101c",
    border = "#1e293b",
    tickColor = "#94a3b8",
    textColor = "#cbd5e1",
    cwColor = { 0.15, 0.45, 0.85, 0.18 },
    dataColor = { 0.85, 0.65, 0.15, 0.18 },
    voiceColor = { 0.15, 0.75, 0.35, 0.18 },
  }
}

function FrequencyRuler:init(def)
  Widget.init(self, def)

  self.isDragging = false
  self.dragStartY = 0
  self.dragStartCenter = 0
  self.lastDragY = 0
  self.dragAccumPx = 0

  local sampleRate = _G.sampleRate or DEFAULT_SAMPLE_RATE_HZ
  self.zoomPresets = (sampleRate <= LOW_RATE_THRESHOLD_HZ)
    and LOW_RATE_ZOOM_PRESETS
    or HIGH_RATE_ZOOM_PRESETS

  self.bandButtons = {}
  self.zoomButtons = {}

  self:buildControls()
end

function FrequencyRuler:buildControls()
  local curBand = (Model.rx.selectedBand and Model.rx.selectedBand:get()) or "20m"

  self.bandPill = self:add(Button {
      id = "band-pill",
      tags = { "ruler.bandPill" },
      text = string.format("%s v", curBand),
      prefH = 18,
      margin = { left = 4, right = 4, top = 2 },
      onClick = function()
        self:toggleMenu()
      end,
  })

  self.contextPopover = self:add(Popover {
      id = "ruler-context-popover",
      tags = { "ruler.popover" },
      prefW = POPOVER_WIDTH_PX,
      placement = "left-start",
      offsetX = -4,
      offsetY = 4,
      visible = false,
      dismissOnOutsideClick = true,
      layout = "layoutVFlow",
      padding = 8,
      gap = 6,
      onDismiss = function()
        self:closeMenu()
      end,
  })

  self:buildPopoverHeader(self.contextPopover)
  self:buildManualTuneSection(self.contextPopover)
  self:buildBandGridSection(self.contextPopover)
  self:buildZoomSection(self.contextPopover)
  self:buildQuickActionsSection(self.contextPopover)
end

function FrequencyRuler:buildPopoverHeader(popover)
  local header = popover:add(Panel {
      layout = "layoutHFlow",
      gap = 4,
  })

  header:add(Label {
      text = "Set Center Frequency",
      tags = { "ruler.popoverTitle" },
      flexW = 1,
  })

  header:add(Button {
      text = "x",
      tags = { "ruler.closeBtn" },
      prefW = 16,
      prefH = 16,
      onClick = function()
        self:closeMenu()
      end,
  })

  popover:add(Divider {})
end

function FrequencyRuler:buildManualTuneSection(popover)
  popover:add(Label {
      text = "New Passband Center:",
      tags = { "ruler.sectionLabel" },
  })

  local inputRow = popover:add(Panel {
      layout = "layoutHFlow",
      gap = 4,
  })

  self.tuneInput = inputRow:add(TextInput {
      id = "direct-tune-input",
      tags = { "ruler.tuneInput" },
      placeholder = "e.g. 15M, 14750k",
      filterPattern = "[%w%.]",
      prefW = 104,
      prefH = 20,
      flexW = 1,
      onSubmit = function(text)
        self:commitDirectTune(text)
      end,
      onEscape = function()
        self:closeMenu()
      end,
  })

  inputRow:add(Button {
      text = "Set",
      tags = { "ruler.primaryBtn" },
      prefW = 38,
      prefH = 20,
      onClick = function()
        self:commitDirectTune(self.tuneInput:getText())
      end,
  })
end

function FrequencyRuler:buildBandGridSection(popover)
  popover:add(Divider {})
  popover:add(Label {
      text = "Select Band:",
      tags = { "ruler.sectionLabel" },
  })

  local grid = popover:add(Panel {
      layout = "layoutGrid",
      columns = 3,
      gap = 3,
  })

  for i = 1, #BAND_LIST do
    local bandName = BAND_LIST[i]
    local btn = grid:add(Button {
        text = bandName,
        tags = { "ruler.bandBtn" },
        prefW = 46,
        prefH = 18,
        onClick = function()
          if Model.rx.selectedBand then
            Model.rx.selectedBand:set(bandName)
          end
          self:closeMenu()
          if self.onSelectBand then
            self:onSelectBand(bandName)
          end
        end,
    })
    self.bandButtons[bandName] = btn
  end
end

function FrequencyRuler:buildZoomSection(popover)
  popover:add(Divider {})
  popover:add(Label {
      text = "Zoom Passband:",
      tags = { "ruler.sectionLabel" },
  })

  local row = popover:add(Panel {
      layout = "layoutHFlow",
      gap = 2,
  })

  for i = 1, #self.zoomPresets do
    local preset = self.zoomPresets[i]
    local btn = row:add(Button {
        text = preset.label,
        tags = { "ruler.zoomBtn" },
        prefW = 27,
        prefH = 17,
        onClick = function()
          self:closeMenu()
          if self.onZoomPreset then
            self:onZoomPreset(preset.span)
          end
        end,
    })
    self.zoomButtons[i] = { button = btn, span = preset.span }
  end
end

function FrequencyRuler:buildQuickActionsSection(popover)
  popover:add(Button {
      text = "Center 75k on VFO",
      tags = { "ruler.actionBtn" },
      prefH = 20,
      flexW = 1,
      onClick = function()
        self:closeMenu()
        if self.onCenterVFO then
          self:onCenterVFO()
        end
      end,
  })
end

function FrequencyRuler:openMenu()
  self:syncMenuState()
  self.contextPopover:setVisible(true)
  self.bandPill:setTag("active", true)
  self.tuneInput:focus()
end

function FrequencyRuler:closeMenu()
  self.contextPopover:setVisible(false)
  self.bandPill:setTag("active", false)
  self.tuneInput:setText("")
  self.tuneInput:blur()
end

function FrequencyRuler:toggleMenu()
  if self.contextPopover:isVisible() then
    self:closeMenu()
  else
    self:openMenu()
  end
end

function FrequencyRuler:syncMenuState()
  local curBand = (Model.rx.selectedBand and Model.rx.selectedBand:get()) or "20m"
  self.bandPill:setText(curBand)

  for bandName, btn in pairs(self.bandButtons) do
    btn:setTag("selected", bandName == curBand)
  end

  local fMin = self.props.freqMin or 14.0e6
  local fMax = self.props.freqMax or 14.35e6
  local span = math.max(1000, fMax - fMin)

  for i = 1, #self.zoomButtons do
    local entry = self.zoomButtons[i]
    entry.button:setTag("selected", math.abs(span - entry.span) < ZOOM_MATCH_TOLERANCE_HZ)
  end
end

function FrequencyRuler:parseFrequency(str)
  if not str or #str == 0 then return nil end
  local s = str:gsub("^%s+", ""):gsub("%s+$", "")
  if #s == 0 then return nil end

  local lower = s:lower()
  if lower:match("m$") or lower:match("mhz$") then
    local val = tonumber(lower:gsub("[^%d%.]", ""))
    return (val and val > 0) and (val * 1e6) or nil
  elseif lower:match("k$") or lower:match("khz$") then
    local val = tonumber(lower:gsub("[^%d%.]", ""))
    return (val and val > 0) and (val * 1e3) or nil
  elseif lower:match("hz$") then
    local val = tonumber(lower:gsub("[^%d%.]", ""))
    return (val and val > 0) and val or nil
  end

  local dotCount = 0
  for _ in s:gmatch("%.") do dotCount = dotCount + 1 end
  if dotCount > 1 then
    local val = tonumber(s:gsub("[^%d]", ""))
    return (val and val > 0) and val or nil
  end

  local val = tonumber(s:gsub("[^%d%.]", ""))
  if not val or val <= 0 then return nil end

  if val < 100.0 then
    return val * 1e6
  elseif val < 100000.0 then
    return val * 1e3
  else
    return val
  end
end

function FrequencyRuler:commitDirectTune(rawText)
  local f = self:parseFrequency(rawText)
  if f then
    local _, halfBand = getUsablePassband()
    f = math.max(MIN_HF_FREQ_HZ + halfBand, math.min(MAX_HF_FREQ_HZ - halfBand, f))
    if self.onSetCenterFrequency then
      self:onSetCenterFrequency(f)
    elseif self.onManualTune then
      self:onManualTune(f)
    end
  end
  self:closeMenu()
end

function FrequencyRuler:drawSelf()
  local w = self.props.w or 0
  local h = self.props.h or 0
  if w <= 0 or h <= 0 then return end

  local curBand = (Model.rx.selectedBand and Model.rx.selectedBand:get()) or "20m"
  self.bandPill:setText(string.format("%s", curBand))

  local fMin = self.props.freqMin or 14.0e6
  local fMax = self.props.freqMax or 14.35e6
  if fMax <= fMin then fMax = fMin + 1000 end
  local span = fMax - fMin

  local bgR, bgG, bgB = state.hexToRgb(self.props.background or "#0c101c")
  System.drawRect(0, 0, w, h, { bgR, bgG, bgB, 0.95 })
  System.drawRectLines(0, 0, w, h, 1, { 0.15, 0.2, 0.3, 0.8 })

  local rulerH = self.props.rulerH or 22
  local canvasH = math.max(10, h - rulerH)

  -- 1. Band-plan mode shading
  if _G.bands and _G.bands.getSegmentsForSpan then
    local segments = _G.bands.getSegmentsForSpan(fMin, fMax)
    for i = 1, #(segments or {}) do
      local seg = segments[i]
      local s0 = math.max(fMin, seg.startFreq)
      local s1 = math.min(fMax, seg.endFreq)
      if s1 > s0 then
        local yBottom = rulerH + canvasH - ((s0 - fMin) / span * canvasH)
        local yTop = rulerH + canvasH - ((s1 - fMin) / span * canvasH)
        local segH = math.max(1, yBottom - yTop)

        local color = self.props.voiceColor
        local modeUpper = (seg.mode or ""):upper()
        if modeUpper:find("CW") then
          color = self.props.cwColor
        elseif modeUpper:find("DATA") or modeUpper:find("RTTY") or modeUpper:find("FT8") then
          color = self.props.dataColor
        end
        System.drawRect(0, yTop, w - 8, segH, color)
      end
    end
  end

  -- 2. Frequency ticks and labels
  local idealTickCount = math.max(MIN_TICK_COUNT, math.floor(canvasH / TARGET_TICK_SPACING_PX))
  local step = selectTickStep(span / idealTickCount)
  local cur = math.ceil(fMin / step) * step

  while cur <= fMax do
    local norm = (cur - fMin) / span
    local y = rulerH + canvasH - (norm * canvasH)
    if y >= rulerH then
      System.drawLine(0, y, 6, y, 1.5, { 0.6, 0.65, 0.75, 0.9 })
      System.drawText(string.format("%.3f", cur / 1.0e6), 9, y - 6, 12, { 0.8, 0.85, 0.9, 0.9 })
    end
    cur = cur + step
  end
end

function FrequencyRuler:stepHardwareCenter(dir)
  local span = self.props.freqMax - self.props.freqMin
  local hwCenter = (Model.spectrumCenterFreq and Model.spectrumCenterFreq:peek())
    or ((self.props.freqMin + self.props.freqMax) * 0.5)
  local _, halfBand = getUsablePassband()
  local stepHz = halfBand

  local rem = hwCenter % stepHz
  local onGrid = rem < 1.0 or (stepHz - rem) < 1.0
  local newHwCenter
  if dir > 0 then
    newHwCenter = onGrid
      and (math.floor(hwCenter / stepHz + 0.5) * stepHz + stepHz)
      or (math.ceil(hwCenter / stepHz) * stepHz)
  else
    newHwCenter = onGrid
      and (math.floor(hwCenter / stepHz + 0.5) * stepHz - stepHz)
      or (math.floor(hwCenter / stepHz) * stepHz)
  end

  newHwCenter = math.max(MIN_HF_FREQ_HZ + halfBand, math.min(MAX_HF_FREQ_HZ - halfBand, newHwCenter))
  local shift = newHwCenter - hwCenter
  if math.abs(shift) <= 0.5 then return end

  if Model.spectrumCenterFreq then
    Model.spectrumCenterFreq:set(newHwCenter)
  end

  local bandMin = newHwCenter - halfBand
  local bandMax = newHwCenter + halfBand
  local fMin = math.max(bandMin, math.min(bandMax - span, self.props.freqMin + shift))
  local fMax = fMin + span
  if fMin < MIN_HF_FREQ_HZ then
    fMin = MIN_HF_FREQ_HZ
    fMax = math.min(MAX_HF_FREQ_HZ, fMin + span)
  end
  if fMax > MAX_HF_FREQ_HZ then
    fMax = MAX_HF_FREQ_HZ
    fMin = math.max(MIN_HF_FREQ_HZ, fMax - span)
  end

  self.props.freqMin = fMin
  self.props.freqMax = fMax
  if self.onFrequencyChange then
    self:onFrequencyChange(self.props.freqMin, self.props.freqMax, true)
  end
end

function FrequencyRuler:handleWheelZoom(event)
  local river = self.parent and self.parent:findByName("id-river-view")
  if river and river.handleWheelZoom then
    return river:handleWheelZoom(event)
  end

  local usableSpan, halfBand = getUsablePassband()
  local factor = (event.delta > 0) and WHEEL_ZOOM_IN_FACTOR or WHEEL_ZOOM_OUT_FACTOR
  local center = (self.props.freqMin + self.props.freqMax) * 0.5
  local curSpan = self.props.freqMax - self.props.freqMin
  local newSpan = math.max(MIN_ZOOM_SPAN_HZ, math.min(usableSpan, curSpan * factor))

  local hwCenter = (Model.spectrumCenterFreq and Model.spectrumCenterFreq:peek()) or 14.074e6
  local bandMin = hwCenter - halfBand
  local bandMax = hwCenter + halfBand

  local fMin = center - newSpan * 0.5
  local fMax = center + newSpan * 0.5
  if fMin < bandMin then
    fMin = bandMin
    fMax = bandMin + newSpan
  end
  if fMax > bandMax then
    fMax = bandMax
    fMin = bandMax - newSpan
  end
  if fMin < bandMin then fMin = bandMin end

  self.props.freqMin = fMin
  self.props.freqMax = fMax
  if self.onFrequencyChange then
    self:onFrequencyChange(self.props.freqMin, self.props.freqMax, true)
  end
  return true
end

-- Only ruler-native gestures live here; all sub-control clicks/keys are handled by child widgets.
function FrequencyRuler:onEvent(event)
  if event.type == "mouseButton" then
    if (event.button == "RIGHT" or event.button == "MIDDLE" or event.button == 1) and event.isDown then
      self:openMenu()
      return true
    elseif event.button == "LEFT" then
      if event.isDown then
        self.isDragging = true
        self.dragStartY = event.gy or event.y or 0
        self.lastDragY = self.dragStartY
        self.dragStartCenter = (self.props.freqMin + self.props.freqMax) * 0.5
        self.dragAccumPx = 0
        state.setActive(self.id)
        return true
      elseif self.isDragging then
        self.isDragging = false
        self.dragAccumPx = 0
        state.setActive(nil)
        if self.onFrequencyChange then
          self:onFrequencyChange(self.props.freqMin, self.props.freqMax, true)
        end
        return true
      end
    end
  elseif event.type == "mouseMotion" and self.isDragging then
    local curY = event.gy or event.y or 0
    local stepY = curY - (self.lastDragY or curY)
    self.lastDragY = curY

    if (stepY < 0 and self.dragAccumPx > 0) or (stepY > 0 and self.dragAccumPx < 0) then
      self.dragAccumPx = 0
    end
    self.dragAccumPx = self.dragAccumPx + stepY

    if math.abs(self.dragAccumPx) >= DRAG_STEP_THRESHOLD_PX then
      local dir = (self.dragAccumPx < 0) and 1 or -1
      self.dragAccumPx = 0
      self:stepHardwareCenter(dir)
    end
    return true
  elseif event.type == "mouseWheel" then
    return self:handleWheelZoom(event)
  end

  return false
end

return FrequencyRuler
