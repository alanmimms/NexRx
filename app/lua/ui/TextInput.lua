--[[
  ui/TextInput.lua - Single-line focusable text input widget

  Architectural guarantees:
  - Owns focus, caret navigation, selection, scrolling, and key/text dispatch.
  - Invokes inline callbacks (onSubmit, onChange, onEscape, onFocus, onBlur)
  declared at widget creation time.
  - Supports optional filterPattern and maxLength constraints without parent
  input-filtering logic.
]]

local setbox = require("SetBox")
local state = require("ui.State")
local Widget = require("ui.Widget")

local TextInput = Widget.mkType("TextInput", Widget)

local DEFAULT_PREF_W_PX = 120
local DEFAULT_PREF_H_PX = 22
local DEFAULT_PADDING_X_PX = 5
local DEFAULT_FONT_SIZE_PX = 11
local DEFAULT_BORDER_WIDTH_PX = 1.0
local DEFAULT_CORNER_RADIUS_PX = 2
local CARET_WIDTH_PX = 1.2
local CARET_MARGIN_Y_PX = 3
local CARET_BLINK_PERIOD_SEC = 1.0
local CARET_BLINK_ON_SEC = 0.55

local DEFAULT_BG_COLOR = { 0.09, 0.13, 0.22, 0.90 }
local DEFAULT_FOCUSED_BG_COLOR = { 0.12, 0.18, 0.32, 0.95 }
local DEFAULT_DISABLED_BG_COLOR = { 0.07, 0.09, 0.15, 0.70 }
local DEFAULT_BORDER_COLOR = { 0.25, 0.35, 0.50, 0.80 }
local DEFAULT_FOCUSED_BORDER_COLOR = { 0.30, 0.70, 1.00, 0.95 }
local DEFAULT_TEXT_COLOR = { 1.00, 1.00, 1.00, 0.95 }
local DEFAULT_PLACEHOLDER_COLOR = { 0.50, 0.55, 0.65, 0.70 }
local DEFAULT_SELECTION_COLOR = { 0.22, 0.50, 0.85, 0.45 }
local DEFAULT_CARET_COLOR = { 0.85, 0.95, 1.00, 0.95 }

local KEY_ALIASES = {
  ["256"] = "ESCAPE",
  ["257"] = "ENTER",
  ["335"] = "ENTER",
  ["RETURN"] = "ENTER",
  ["KP_ENTER"] = "ENTER",
  ["258"] = "TAB",
  ["259"] = "BACKSPACE",
  ["261"] = "DELETE",
  ["262"] = "RIGHT",
  ["263"] = "LEFT",
  ["268"] = "HOME",
  ["269"] = "END",
  ["65"] = "A",
  ["67"] = "C",
  ["86"] = "V",
  ["88"] = "X",
}

local function normalizeKey(rawKey)
  if rawKey == nil then
    return nil
  end
  local upper = tostring(rawKey):upper()
  return KEY_ALIASES[upper] or upper
end

local function isCtrlDown(event)
  if event.ctrl or event.control or event.super or event.cmd then
    return true
  end
  if type(event.mods) == "table" then
    return event.mods.ctrl == true or event.mods.control == true or event.mods.super == true
  end
  return false
end

local function isShiftDown(event)
  if event.shift then
    return true
  end
  if type(event.mods) == "table" then
    return event.mods.shift == true
  end
  return false
end

local function resolveColor(colorProp, fallback)
  if type(colorProp) == "table" then
    return colorProp
  elseif type(colorProp) == "string" and state.hexToRgb then
    local r, g, b = state.hexToRgb(colorProp)
    return { r, g, b, 0.95 }
  end
  return fallback
end

local function nowSeconds()
  if System and System.getTime then
    return System.getTime()
  end
  return os.clock()
end

local function measureTextWidth(text, fontSize)
  if not text or #text == 0 then
    return 0
  end
  if System and System.measureText then
    return System.measureText(text, fontSize) or (#text * fontSize * 0.55)
  end
  return #text * fontSize * 0.55
end

local function charCount(str)
--  local count = utf8.len(str)
  return count or #str
end

local function subChars(str, startChar, endChar)
  local total = charCount(str)
  local s = math.max(1, startChar)
  local e = math.min(total, endChar)
  if e < s then
    return ""
  end
  local startByte = utf8.offset(str, s)
  local nextByte = utf8.offset(str, e + 1)
  if not startByte then
    return ""
  end
  local endByte = nextByte and (nextByte - 1) or #str
  return str:sub(startByte, endByte)
end

local function applyWidgetTag(widget, tagName, enabled)
  if widget.setTag then
    widget:setTag(tagName, enabled)
    return
  end
  if enabled and widget.addTag then
    widget:addTag(tagName)
    return
  elseif not enabled and widget.removeTag then
    widget:removeTag(tagName)
    return
  end
  widget.tags = widget.tags or {}
  for i = #widget.tags, 1, -1 do
    if widget.tags[i] == tagName then
      table.remove(widget.tags, i)
    end
  end
  if enabled then
    widget.tags[#widget.tags + 1] = tagName
  end
end

setbox.rule {
  id = "text-input-defaults",
  tags = { "widget.TextInput" },
  priority = -1000,
  apply = {
    prefW = DEFAULT_PREF_W_PX,
    prefH = DEFAULT_PREF_H_PX,
    paddingX = DEFAULT_PADDING_X_PX,
    fontSize = DEFAULT_FONT_SIZE_PX,
    borderWidth = DEFAULT_BORDER_WIDTH_PX,
    cornerRadius = DEFAULT_CORNER_RADIUS_PX,
    background = DEFAULT_BG_COLOR,
    focusedBackground = DEFAULT_FOCUSED_BG_COLOR,
    disabledBackground = DEFAULT_DISABLED_BG_COLOR,
    border = DEFAULT_BORDER_COLOR,
    focusedBorder = DEFAULT_FOCUSED_BORDER_COLOR,
    textColor = DEFAULT_TEXT_COLOR,
    placeholderColor = DEFAULT_PLACEHOLDER_COLOR,
    selectionColor = DEFAULT_SELECTION_COLOR,
    caretColor = DEFAULT_CARET_COLOR,
    disabled = false,
  }
}

function TextInput:init(def)
  Widget.init(self, def)

  self.text = tostring(self.props.text or self.props.value or "")
  local len = charCount(self.text)
  self.caretPos = len
  self.selAnchor = len
  self.scrollX = 0
  self.focused = false
  self.isSelecting = false
  self.blinkResetTime = nowSeconds()
end

function TextInput:getCallback(name)
  return (self.props and self.props[name]) or self[name]
end

function TextInput:calcMetrics()
  if (self.props.prefW or 0) <= 0 then
    self.props.prefW = DEFAULT_PREF_W_PX
  end
  if (self.props.prefH or 0) <= 0 then
    self.props.prefH = DEFAULT_PREF_H_PX
  end
end

function TextInput:getText()
  return self.text
end

function TextInput:setText(newText, silent)
  local nextStr = tostring(newText or "")
  if nextStr == self.text then
    return
  end
  self.text = nextStr
  local len = charCount(self.text)
  self.caretPos = len
  self.selAnchor = len
  self.scrollX = 0
  self.blinkResetTime = nowSeconds()

  if not silent then
    local onChange = self:getCallback("onChange")
    if onChange then
      onChange(self.text, self)
    end
  end
end

function TextInput:isFocused()
  if state.getFocus then
    return state.getFocus() == self or self.focused
  end
  return self.focused
end

function TextInput:focus()
  if self.props.disabled then
    return
  end
  local wasFocused = self:isFocused()
  self.focused = true
  self.blinkResetTime = nowSeconds()
  applyWidgetTag(self, "focused", true)

  if state.setFocus and state.getFocus and state.getFocus() ~= self then
    state.setFocus(self)
  end

  if not wasFocused then
    local onFocus = self:getCallback("onFocus")
    if onFocus then
      onFocus(self)
    end
  end
end

function TextInput:blur()
  local wasFocused = self:isFocused()
  self.focused = false
  self.isSelecting = false
  self.selAnchor = self.caretPos
  applyWidgetTag(self, "focused", false)

  if state.getFocus and state.getFocus() == self and state.setFocus then
    state.setFocus(nil)
  end

  if wasFocused then
    local onBlur = self:getCallback("onBlur")
    if onBlur then
      onBlur(self)
    end
  end
end

function TextInput:hasSelection()
  return self.selAnchor ~= self.caretPos
end

function TextInput:getSelectionRange()
  if self.selAnchor <= self.caretPos then
    return self.selAnchor, self.caretPos
  end
  return self.caretPos, self.selAnchor
end

function TextInput:getSelectedText()
  if not self:hasSelection() then
    return ""
  end
  local startIdx, endIdx = self:getSelectionRange()
  return subChars(self.text, startIdx + 1, endIdx)
end

function TextInput:selectAll()
  self.selAnchor = 0
  self.caretPos = charCount(self.text)
  self.blinkResetTime = nowSeconds()
end

function TextInput:moveCaret(nextPos, extendSelection)
  local len = charCount(self.text)
  local clamped = math.max(0, math.min(len, nextPos))
  self.caretPos = clamped
  if not extendSelection then
    self.selAnchor = clamped
  end
  self.blinkResetTime = nowSeconds()
  self:ensureCaretVisible()
end

function TextInput:filterIncomingText(rawText)
  if not rawText or #rawText == 0 then
    return ""
  end
  local pattern = self.props.filterPattern
  if not pattern or #pattern == 0 then
    return rawText
  end

  local kept = {}
  for _, codepoint in utf8.codes(rawText) do
    local ch = utf8.char(codepoint)
    if ch:match(pattern) then
      kept[#kept + 1] = ch
    end
  end
  return table.concat(kept)
end

function TextInput:replaceSelection(replacement)
  local filtered = self:filterIncomingText(replacement)
  local startIdx, endIdx = self:getSelectionRange()
  local prefix = subChars(self.text, 1, startIdx)
  local suffix = subChars(self.text, endIdx + 1, charCount(self.text))

  local maxLen = self.props.maxLength
  if maxLen and maxLen > 0 then
    local remaining = math.max(0, maxLen - charCount(prefix) - charCount(suffix))
    if charCount(filtered) > remaining then
      filtered = subChars(filtered, 1, remaining)
    end
  end

  local nextText = prefix .. filtered .. suffix
  local nextCaret = charCount(prefix) + charCount(filtered)
  local changed = (nextText ~= self.text)

  self.text = nextText
  self.caretPos = nextCaret
  self.selAnchor = nextCaret
  self.blinkResetTime = nowSeconds()
  self:ensureCaretVisible()

  if changed then
    local onChange = self:getCallback("onChange")
    if onChange then
      onChange(self.text, self)
    end
  end
end

function TextInput:deleteBackward()
  if self:hasSelection() then
    self:replaceSelection("")
    return
  end
  if self.caretPos <= 0 then
    return
  end
  self.selAnchor = self.caretPos - 1
  self:replaceSelection("")
end

function TextInput:deleteForward()
  if self:hasSelection() then
    self:replaceSelection("")
    return
  end
  if self.caretPos >= charCount(self.text) then
    return
  end
  self.selAnchor = self.caretPos + 1
  self:replaceSelection("")
end

function TextInput:ensureCaretVisible()
  local w = self.props.w or self.props.prefW or DEFAULT_PREF_W_PX
  local padX = self.props.paddingX or DEFAULT_PADDING_X_PX
  local fontSize = self.props.fontSize or DEFAULT_FONT_SIZE_PX
  local innerW = math.max(4, w - padX * 2)

  local beforeCaret = subChars(self.text, 1, self.caretPos)
  local caretX = measureTextWidth(beforeCaret, fontSize)
  local totalW = measureTextWidth(self.text, fontSize)

  if caretX - self.scrollX > innerW - 2 then
    self.scrollX = caretX - innerW + 2
  elseif caretX - self.scrollX < 0 then
    self.scrollX = math.max(0, caretX)
  end

  local maxScroll = math.max(0, totalW - innerW + 2)
  if self.scrollX > maxScroll then
    self.scrollX = maxScroll
  end
end

function TextInput:charIndexAtLocalX(localX)
  local padX = self.props.paddingX or DEFAULT_PADDING_X_PX
  local fontSize = self.props.fontSize or DEFAULT_FONT_SIZE_PX
  local targetX = math.max(0, (localX - padX) + self.scrollX)

  local len = charCount(self.text)
  local prevW = 0
  for i = 1, len do
    local prefix = subChars(self.text, 1, i)
    local curW = measureTextWidth(prefix, fontSize)
    local mid = (prevW + curW) * 0.5
    if targetX < mid then
      return i - 1
    end
    prevW = curW
  end
  return len
end

function TextInput:drawSelf()
  local w = self.props.w or 0
  local h = self.props.h or 0
  if w <= 0 or h <= 0 then
    return
  end

  if state.getFocus then
    local globalFocused = (state.getFocus() == self)
    if globalFocused ~= self.focused then
      self.focused = globalFocused
      applyWidgetTag(self, "focused", globalFocused)
    end
  end

  local focused = self:isFocused()
  local disabled = self.props.disabled == true
  local radius = self.props.cornerRadius or DEFAULT_CORNER_RADIUS_PX
  local borderW = self.props.borderWidth or DEFAULT_BORDER_WIDTH_PX

  local bgColor = resolveColor(self.props.background, DEFAULT_BG_COLOR)
  if disabled then
    bgColor = resolveColor(self.props.disabledBackground, DEFAULT_DISABLED_BG_COLOR)
  elseif focused then
    bgColor = resolveColor(self.props.focusedBackground, DEFAULT_FOCUSED_BG_COLOR)
  end

  local borderColor = focused
    and resolveColor(self.props.focusedBorder, DEFAULT_FOCUSED_BORDER_COLOR)
    or resolveColor(self.props.border, DEFAULT_BORDER_COLOR)

  if System.drawRoundedRect and radius > 0 then
    System.drawRoundedRect(0, 0, w, h, radius, bgColor)
  else
    System.drawRect(0, 0, w, h, bgColor)
  end

  if System.drawRoundedRectLines and radius > 0 then
    System.drawRoundedRectLines(0, 0, w, h, radius, borderW, borderColor)
  else
    System.drawRectLines(0, 0, w, h, borderW, borderColor)
  end

  local padX = self.props.paddingX or DEFAULT_PADDING_X_PX
  local fontSize = self.props.fontSize or DEFAULT_FONT_SIZE_PX
  local innerW = math.max(1, w - padX * 2)
  local textY = math.floor((h - fontSize) * 0.5)

  local hasScissor = System.pushScissor and System.popScissor
  if hasScissor then
    System.pushScissor(padX, 1, innerW, math.max(1, h - 2))
  end

  local textX = padX - self.scrollX

  if focused and self:hasSelection() then
    local selStart, selEnd = self:getSelectionRange()
    local startPx = measureTextWidth(subChars(self.text, 1, selStart), fontSize)
    local endPx = measureTextWidth(subChars(self.text, 1, selEnd), fontSize)
    local selColor = resolveColor(self.props.selectionColor, DEFAULT_SELECTION_COLOR)
    System.drawRect(textX + startPx, CARET_MARGIN_Y_PX, math.max(2, endPx - startPx), h - CARET_MARGIN_Y_PX * 2, selColor)
  end

  if #self.text > 0 then
    local textCol = resolveColor(self.props.textColor, DEFAULT_TEXT_COLOR)
    System.drawText(self.text, textX, textY, fontSize, textCol)
  elseif not focused and self.props.placeholder and #self.props.placeholder > 0 then
    local placeholderCol = resolveColor(self.props.placeholderColor, DEFAULT_PLACEHOLDER_COLOR)
    System.drawText(self.props.placeholder, padX, textY, fontSize, placeholderCol)
  end

  if focused and not disabled then
    local elapsed = (nowSeconds() - self.blinkResetTime) % CARET_BLINK_PERIOD_SEC
    if elapsed <= CARET_BLINK_ON_SEC then
      local caretOffsetPx = measureTextWidth(subChars(self.text, 1, self.caretPos), fontSize)
      local caretColor = resolveColor(self.props.caretColor, DEFAULT_CARET_COLOR)
      System.drawRect(
        textX + caretOffsetPx,
        CARET_MARGIN_Y_PX,
        CARET_WIDTH_PX,
        math.max(4, h - CARET_MARGIN_Y_PX * 2),
        caretColor
      )
    end
  end

  if hasScissor then
    System.popScissor()
  end
end

function TextInput:onEvent(event)
  if self.props.disabled then
    return false
  end

  if event.type == "mouseButton" and event.button == "LEFT" then
    if event.isDown then
      self:focus()
      local pos = self:charIndexAtLocalX(event.x or 0)
      self:moveCaret(pos, isShiftDown(event))
      self.isSelecting = true
      if state.setActive then
        state.setActive(self.id)
      end
      return true
    elseif self.isSelecting then
      self.isSelecting = false
      if state.setActive and state.getActive and state.getActive() == self.id then
        state.setActive(nil)
      end
      return true
    end
  elseif event.type == "mouseMotion" and self.isSelecting then
    local pos = self:charIndexAtLocalX(event.x or 0)
    self:moveCaret(pos, true)
    return true
  end

  if not self:isFocused() then
    return false
  end

  if event.type == "textInput" then
    if event.text and #event.text > 0 then
      self:replaceSelection(event.text)
    end
    return true
  elseif event.type == "key" and event.isDown then
    local key = normalizeKey(event.key)
    local ctrl = isCtrlDown(event)
    local shift = isShiftDown(event)

    if ctrl then
      if key == "A" then
        self:selectAll()
        return true
      elseif key == "C" then
        if self:hasSelection() and System and System.setClipboardText then
          System.setClipboardText(self:getSelectedText())
        end
        return true
      elseif key == "X" then
        if self:hasSelection() then
          if System and System.setClipboardText then
            System.setClipboardText(self:getSelectedText())
          end
          self:replaceSelection("")
        end
        return true
      elseif key == "V" then
        if System and System.getClipboardText then
          local pasted = System.getClipboardText()
          if pasted and #pasted > 0 then
            self:replaceSelection(pasted)
          end
        end
        return true
      end
    end

    if key == "BACKSPACE" then
      self:deleteBackward()
      return true
    elseif key == "DELETE" then
      self:deleteForward()
      return true
    elseif key == "LEFT" then
      if self:hasSelection() and not shift then
        local startIdx = self:getSelectionRange()
        self:moveCaret(startIdx, false)
      else
        self:moveCaret(self.caretPos - 1, shift)
      end
      return true
    elseif key == "RIGHT" then
      if self:hasSelection() and not shift then
        local _, endIdx = self:getSelectionRange()
        self:moveCaret(endIdx, false)
      else
        self:moveCaret(self.caretPos + 1, shift)
      end
      return true
    elseif key == "HOME" then
      self:moveCaret(0, shift)
      return true
    elseif key == "END" then
      self:moveCaret(charCount(self.text), shift)
      return true
    elseif key == "ENTER" then
      local onSubmit = self:getCallback("onSubmit")
      if onSubmit then
        onSubmit(self.text, self)
      end
      return true
    elseif key == "ESCAPE" then
      local onEscape = self:getCallback("onEscape")
      if onEscape then
        onEscape(self)
      else
        self:blur()
      end
      return true
    end
  end

  return false
end

return TextInput
