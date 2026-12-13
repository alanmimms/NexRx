--[[
  ui/Divider.lua - Horizontal and vertical visual separator widget

  Architectural guarantees:
  - Infers orientation automatically from parent layout (layoutHFlow -> vertical,
  layoutVFlow/layoutGrid -> horizontal) unless explicitly specified.
  - Integrates with container flex sizing (flexW / flexH) so parents never hardcode
  separator coordinates or line lengths.
  - Non-interactive (contains() always returns false) so it never intercepts
  pointer hit-testing.
]]

local setbox = require("SetBox")
local state = require("ui.State")
local Widget = require("ui.Widget")

local Divider = Widget.mkType("Divider", Widget)

local DEFAULT_THICKNESS_PX = 1.0
local DEFAULT_CROSS_LENGTH_PX = 16
local DEFAULT_INSET_PX = 0
local DEFAULT_DASH_LENGTH_PX = 4
local DEFAULT_DASH_GAP_PX = 3
local DEFAULT_DIVIDER_COLOR = { 0.20, 0.30, 0.45, 0.70 }

local function resolveColor(colorProp, alphaOverride, fallback)
  local rgba = fallback
  if type(colorProp) == "table" then
    rgba = {
      colorProp[1] or fallback[1],
      colorProp[2] or fallback[2],
      colorProp[3] or fallback[3],
      colorProp[4] or fallback[4],
    }
  elseif type(colorProp) == "string" and state.hexToRgb then
    local r, g, b = state.hexToRgb(colorProp)
    rgba = { r, g, b, fallback[4] }
  end

  if alphaOverride ~= nil then
    rgba = { rgba[1], rgba[2], rgba[3], alphaOverride }
  end
  return rgba
end

setbox.rule {
  id = "divider-defaults",
  tags = { "widget.Divider" },
  priority = -1000,
  apply = {
    orientation = "auto",
    style = "solid",
    thickness = DEFAULT_THICKNESS_PX,
    inset = DEFAULT_INSET_PX,
    dashLength = DEFAULT_DASH_LENGTH_PX,
    dashGap = DEFAULT_DASH_GAP_PX,
    color = DEFAULT_DIVIDER_COLOR,
    align = "center",
  }
}

function Divider:init(def)
  Widget.init(self, def)
  self:applyDefaultFlex()
end

function Divider:resolveOrientation()
  local explicit = self.props.orientation
  if explicit == "horizontal" or explicit == "vertical" then
    return explicit
  end

  local parentLayout = self.parent and self.parent.props and self.parent.props.layout
  if parentLayout == "layoutHFlow" then
    return "vertical"
  end
  return "horizontal"
end

function Divider:applyDefaultFlex()
  local orientation = self:resolveOrientation()
  if orientation == "vertical" then
    if self.props.flexH == nil and self.props.prefH == nil then
      self.props.flexH = 1
    end
  else
    if self.props.flexW == nil and self.props.prefW == nil then
      self.props.flexW = 1
    end
  end
end

function Divider:calcMetrics()
  self:applyDefaultFlex()

  local orientation = self:resolveOrientation()
  local thickness = math.max(1, self.props.thickness or DEFAULT_THICKNESS_PX)
  local padBefore = self.props.marginBefore or 0
  local padAfter = self.props.marginAfter or 0
  local spanThickness = thickness + padBefore + padAfter

  if orientation == "vertical" then
    if (self.props.prefW or 0) <= 0 then
      self.props.prefW = spanThickness
    end
    if (self.props.prefH or 0) <= 0 then
      self.props.prefH = self.props.length or DEFAULT_CROSS_LENGTH_PX
    end
  else
    if (self.props.prefW or 0) <= 0 then
      self.props.prefW = self.props.length or DEFAULT_CROSS_LENGTH_PX
    end
    if (self.props.prefH or 0) <= 0 then
      self.props.prefH = spanThickness
    end
  end
end

-- Separators are purely visual and must never capture pointer hits.
function Divider:contains(x, y)
  return false
end

function Divider:drawSolidSegment(x0, y0, x1, y1, thickness, color)
  if System.drawLine then
    System.drawLine(x0, y0, x1, y1, thickness, color)
  elseif System.drawRect then
    local rx = math.min(x0, x1)
    local ry = math.min(y0, y1)
    local rw = math.max(thickness, math.abs(x1 - x0))
    local rh = math.max(thickness, math.abs(y1 - y0))
    System.drawRect(rx, ry, rw, rh, color)
  end
end

function Divider:drawSelf()
  local w = self.props.w or 0
  local h = self.props.h or 0
  if w <= 0 or h <= 0 then
    return
  end

  local orientation = self:resolveOrientation()
  local thickness = math.max(0.5, self.props.thickness or DEFAULT_THICKNESS_PX)
  local baseInset = self.props.inset or DEFAULT_INSET_PX
  local insetStart = self.props.insetStart or baseInset
  local insetEnd = self.props.insetEnd or baseInset
  local color = resolveColor(self.props.color, self.props.alpha, DEFAULT_DIVIDER_COLOR)
  local isDashed = (self.props.style == "dashed")
  local dashLen = math.max(1, self.props.dashLength or DEFAULT_DASH_LENGTH_PX)
  local dashGap = math.max(1, self.props.dashGap or DEFAULT_DASH_GAP_PX)
  local align = self.props.align or "center"

  if orientation == "vertical" then
    local y0 = insetStart
    local y1 = h - insetEnd
    if y1 <= y0 then
      return
    end

    local x = w * 0.5
    if align == "start" then
      x = thickness * 0.5
    elseif align == "end" then
      x = w - thickness * 0.5
    end

    if not isDashed then
      self:drawSolidSegment(x, y0, x, y1, thickness, color)
    else
      local cursor = y0
      local stride = dashLen + dashGap
      while cursor < y1 do
        local segEnd = math.min(y1, cursor + dashLen)
        self:drawSolidSegment(x, cursor, x, segEnd, thickness, color)
        cursor = cursor + stride
      end
    end
  else
    local x0 = insetStart
    local x1 = w - insetEnd
    if x1 <= x0 then
      return
    end

    local y = h * 0.5
    if align == "start" then
      y = thickness * 0.5
    elseif align == "end" then
      y = h - thickness * 0.5
    end

    if not isDashed then
      self:drawSolidSegment(x0, y, x1, y, thickness, color)
    else
      local cursor = x0
      local stride = dashLen + dashGap
      while cursor < x1 do
        local segEnd = math.min(x1, cursor + dashLen)
        self:drawSolidSegment(cursor, y, segEnd, y, thickness, color)
        cursor = cursor + stride
      end
    end
  end
end

return Divider
