--[[
  ui/Popover.lua - Anchored floating overlay container

  Architectural guarantees:
  - Declared inline as a child of its anchor widget to preserve locality of behavior.
  - Computes anchor-relative placement and viewport clamping automatically.
  - Translates pointer coordinates into popover-local space for child widgets.
  - Handles Escape and outside-click dismissal with an inline onDismiss callback.
  - Supports root-level overlay pass (unclipped by parent GPU scissor rects) with
  an automatic in-tree fallback.
]]

local setbox = require("SetBox")
local state = require("ui.State")
local Widget = require("ui.Widget")
local Panel = require("ui.Panel")

local Popover = Widget.mkType("Popover", Panel or Widget)

local DEFAULT_PREF_W_PX = 180
local DEFAULT_PADDING_PX = 8
local DEFAULT_GAP_PX = 6
local DEFAULT_CORNER_RADIUS_PX = 5
local DEFAULT_BORDER_WIDTH_PX = 1.2
local VIEWPORT_MARGIN_PX = 6
local SHADOW_OFFSET_Y_PX = 3
local SHADOW_SPREAD_PX = 2

local DEFAULT_BG_COLOR = { 0.07, 0.10, 0.18, 0.98 }
local DEFAULT_BORDER_COLOR = { 0.28, 0.42, 0.65, 0.95 }
local DEFAULT_SHADOW_COLOR = { 0.0, 0.0, 0.0, 0.45 }

local function resolveColor(colorProp, fallback)
  if type(colorProp) == "table" then
    return colorProp
  elseif type(colorProp) == "string" and state.hexToRgb then
    local r, g, b = state.hexToRgb(colorProp)
    return { r, g, b, 0.98 }
  end
  return fallback
end

local function isEscapeKey(event)
  if event.type ~= "key" or not event.isDown then
    return false
  end
  return event.key == "ESCAPE" or event.key == "256" or event.key == 256
end

setbox.rule {
  id = "popover-defaults",
  tags = { "widget.Popover" },
  priority = -1000,
  apply = {
    prefW = DEFAULT_PREF_W_PX,
    padding = DEFAULT_PADDING_PX,
    gap = DEFAULT_GAP_PX,
    cornerRadius = DEFAULT_CORNER_RADIUS_PX,
    borderWidth = DEFAULT_BORDER_WIDTH_PX,
    background = DEFAULT_BG_COLOR,
    border = DEFAULT_BORDER_COLOR,
    shadowColor = DEFAULT_SHADOW_COLOR,
    placement = "bottom-start",
    offsetX = 0,
    offsetY = 4,
    clampToViewport = true,
    dismissOnOutsideClick = true,
    dismissOnEscape = true,
    consumeOutsideClick = true,
  }
}

function Popover:init(def)
  local baseClass = Panel or Widget
  baseClass.init(self, def)

  if self.props.visible == nil then
    self.props.visible = false
  end
  if not self.props.layout then
    self.props.layout = "layoutVFlow"
  end

  self.screenX = 0
  self.screenY = 0
  self.deferredToOverlay = false
end

function Popover:isVisible()
  return self.props.visible == true
end

function Popover:setVisible(visible)
  local nextVisible = (visible == true)
  if self.props.visible == nextVisible then
    return
  end

  self.props.visible = nextVisible
  if nextVisible then
    self:updateLayoutAndPlacement()
    if state.registerOverlay then
      state.registerOverlay(self)
      self.deferredToOverlay = true
    end
  else
    if state.unregisterOverlay then
      state.unregisterOverlay(self)
    end
    self.deferredToOverlay = false
  end
end

function Popover:dismiss()
  if not self:isVisible() then
    return
  end
  self:setVisible(false)
  if self.props.onDismiss then
    self.props.onDismiss(self)
  end
end

function Popover:getAnchor()
  return self.props.anchor or self.parent
end

function Popover:computeScreenOrigin(widget)
  local gx = 0
  local gy = 0
  local cur = widget
  while cur do
    gx = gx + (cur.props and cur.props.x or 0)
    gy = gy + (cur.props and cur.props.y or 0)
    cur = cur.parent
  end
  return gx, gy
end

function Popover:getViewportSize()
  if _G.screenWidth and _G.screenHeight then
    return _G.screenWidth, _G.screenHeight
  end
  if System and System.getScreenWidth and System.getScreenHeight then
    return System.getScreenWidth(), System.getScreenHeight()
  end
  local root = self.parent
  while root and root.parent do
    root = root.parent
  end
  if root and root.props and (root.props.w or 0) > 0 and (root.props.h or 0) > 0 then
    return root.props.w, root.props.h
  end
  return nil, nil
end

function Popover:calcMetrics()
  if Panel and Panel.calcMetrics then
    Panel.calcMetrics(self)
  end

  local pad = self.props.padding or DEFAULT_PADDING_PX
  local gap = self.props.gap or DEFAULT_GAP_PX
  local children = self.children or {}

  local contentW = 0
  local contentH = 0
  local visibleCount = 0

  for i = 1, #children do
    local child = children[i]
    if not child.props or child.props.visible ~= false then
      if child.calcMetrics then
        child:calcMetrics()
      end
      local cw = (child.props and (child.props.w or child.props.prefW)) or 0
      local ch = (child.props and (child.props.h or child.props.prefH)) or 0
      if cw > contentW then
        contentW = cw
      end
      contentH = contentH + ch
      visibleCount = visibleCount + 1
    end
  end

  if visibleCount > 1 then
    contentH = contentH + gap * (visibleCount - 1)
  end

  local targetW = self.props.prefW or (contentW + pad * 2)
  local targetH = self.props.prefH or (contentH + pad * 2)

  if self.props.minW then targetW = math.max(self.props.minW, targetW) end
  if self.props.maxW then targetW = math.min(self.props.maxW, targetW) end
  if self.props.minH then targetH = math.max(self.props.minH, targetH) end
  if self.props.maxH then targetH = math.min(self.props.maxH, targetH) end

  self.props.w = targetW
  self.props.h = targetH
end

function Popover:layoutChildren()
  if Panel and Panel.layoutChildren then
    Panel.layoutChildren(self)
    return
  end

  local pad = self.props.padding or DEFAULT_PADDING_PX
  local gap = self.props.gap or DEFAULT_GAP_PX
  local innerW = math.max(0, (self.props.w or 0) - pad * 2)
  local cursorY = pad
  local children = self.children or {}

  for i = 1, #children do
    local child = children[i]
    if not child.props or child.props.visible ~= false then
      local cw = child.props.prefW or innerW
      if (child.props.flexW or 0) > 0 or cw > innerW then
        cw = innerW
      end
      local ch = child.props.prefH or 20
      child.props.x = pad
      child.props.y = cursorY
      child.props.w = cw
      child.props.h = ch
      if child.layoutChildren then
        child:layoutChildren()
      end
      cursorY = cursorY + ch + gap
    end
  end
end

function Popover:computePlacement()
  local anchor = self:getAnchor()
  local anchorW = (anchor and anchor.props and anchor.props.w) or 0
  local anchorH = (anchor and anchor.props and anchor.props.h) or 0
  local popW = self.props.w or DEFAULT_PREF_W_PX
  local popH = self.props.h or 100

  local placement = self.props.placement or "bottom-start"
  local offsetX = self.props.offsetX or 0
  local offsetY = self.props.offsetY or 0

  local side, align = placement:match("^([a-z]+)%-([a-z]+)$")
  if not side then
    side = placement
    align = "center"
  end

  local x = 0
  local y = 0

  if side == "left" then
    x = -popW + offsetX
    if align == "start" then
      y = offsetY
    elseif align == "end" then
      y = anchorH - popH + offsetY
    else
      y = math.floor((anchorH - popH) * 0.5) + offsetY
    end
  elseif side == "right" then
    x = anchorW + offsetX
    if align == "start" then
      y = offsetY
    elseif align == "end" then
      y = anchorH - popH + offsetY
    else
      y = math.floor((anchorH - popH) * 0.5) + offsetY
    end
  elseif side == "top" then
    y = -popH + offsetY
    if align == "start" then
      x = offsetX
    elseif align == "end" then
      x = anchorW - popW + offsetX
    else
      x = math.floor((anchorW - popW) * 0.5) + offsetX
    end
  else
    y = anchorH + offsetY
    if align == "start" then
      x = offsetX
    elseif align == "end" then
      x = anchorW - popW + offsetX
    else
      x = math.floor((anchorW - popW) * 0.5) + offsetX
    end
  end

  local anchorGX, anchorGY = self:computeScreenOrigin(anchor)
  local screenX = anchorGX + x
  local screenY = anchorGY + y

  if self.props.clampToViewport ~= false then
    local vpW, vpH = self:getViewportSize()
    if vpW and vpH then
      local maxX = math.max(VIEWPORT_MARGIN_PX, vpW - popW - VIEWPORT_MARGIN_PX)
      local maxY = math.max(VIEWPORT_MARGIN_PX, vpH - popH - VIEWPORT_MARGIN_PX)
      screenX = math.max(VIEWPORT_MARGIN_PX, math.min(maxX, screenX))
      screenY = math.max(VIEWPORT_MARGIN_PX, math.min(maxY, screenY))
      x = screenX - anchorGX
      y = screenY - anchorGY
    end
  end

  self.props.x = x
  self.props.y = y
  self.screenX = screenX
  self.screenY = screenY
end

function Popover:updateLayoutAndPlacement()
  self:calcMetrics()
  self:layoutChildren()
  self:computePlacement()
end

function Popover:contains(x, y)
  if not self:isVisible() then
    return false
  end
  local w = self.props.w or 0
  local h = self.props.h or 0
  return x >= 0 and x < w and y >= 0 and y < h
end

function Popover:containsGlobal(gx, gy)
  if not self:isVisible() then
    return false
  end
  local w = self.props.w or 0
  local h = self.props.h or 0
  return gx >= self.screenX and gx < (self.screenX + w)
    and gy >= self.screenY and gy < (self.screenY + h)
end

function Popover:renderCardAndChildren()
  local w = self.props.w or 0
  local h = self.props.h or 0
  if w <= 0 or h <= 0 then
    return
  end

  local radius = self.props.cornerRadius or DEFAULT_CORNER_RADIUS_PX
  local borderW = self.props.borderWidth or DEFAULT_BORDER_WIDTH_PX
  local bgColor = resolveColor(self.props.background, DEFAULT_BG_COLOR)
  local borderColor = resolveColor(self.props.border, DEFAULT_BORDER_COLOR)
  local shadowColor = resolveColor(self.props.shadowColor, DEFAULT_SHADOW_COLOR)

  if System.drawRoundedRect then
    System.drawRoundedRect(
      -SHADOW_SPREAD_PX,
      SHADOW_OFFSET_Y_PX,
      w + SHADOW_SPREAD_PX * 2,
      h + SHADOW_SPREAD_PX,
      radius + 1,
      shadowColor
    )
    System.drawRoundedRect(0, 0, w, h, radius, bgColor)
  else
    System.drawRect(0, 0, w, h, bgColor)
  end

  if System.drawRoundedRectLines then
    System.drawRoundedRectLines(0, 0, w, h, radius, borderW, borderColor)
  elseif System.drawRectLines then
    System.drawRectLines(0, 0, w, h, borderW, borderColor)
  end

  local children = self.children or {}
  for i = 1, #children do
    local child = children[i]
    if not child.props or child.props.visible ~= false then
      if child.draw then
        child:draw()
      end
    end
  end
end

-- Called by the root window overlay pass after normal tree scissor stacks have popped.
function Popover:drawOverlay()
  if not self:isVisible() then
    return
  end
  self:updateLayoutAndPlacement()

  if System.pushTransform then
    System.pushTransform(self.screenX, self.screenY)
    self:renderCardAndChildren()
    System.popTransform()
  else
    self:renderCardAndChildren()
  end
end

-- Normal tree draw pass: defers to drawOverlay() when supported, otherwise draws inline.
function Popover:draw()
  if not self:isVisible() then
    return
  end
  if self.deferredToOverlay and state.registerOverlay then
    return
  end

  self:updateLayoutAndPlacement()

  local hasScissorEscape = System.suspendScissor and System.resumeScissor
  if hasScissorEscape then
    System.suspendScissor()
  end

  if System.pushTransform then
    System.pushTransform(self.props.x or 0, self.props.y or 0)
    self:renderCardAndChildren()
    System.popTransform()
  else
    self:renderCardAndChildren()
  end

  if hasScissorEscape then
    System.resumeScissor()
  end
end

function Popover:dispatchToChildren(lx, ly, event)
  local prevX = event.x
  local prevY = event.y
  local children = self.children or {}

  for i = #children, 1, -1 do
    local child = children[i]
    if not child.props or child.props.visible ~= false then
      local cx = child.props.x or 0
      local cy = child.props.y or 0
      local cw = child.props.w or 0
      local ch = child.props.h or 0
      local relX = lx - cx
      local relY = ly - cy

      local isActiveChild = (state.getActive and state.getActive() == child.id)
      local isFocusedChild = (state.getFocus and state.getFocus() == child)
      local isSpatialEvent = (event.type == "mouseButton" or event.type == "mouseMotion" or event.type == "mouseWheel")
      local hit = (relX >= 0 and relX < cw and relY >= 0 and relY < ch)

      if not isSpatialEvent or hit or isActiveChild or isFocusedChild then
        event.x = relX
        event.y = relY
        local handled = child.onEvent and child:onEvent(event)
        event.x = prevX
        event.y = prevY
        if handled then
          return true
        end
      end
    end
  end

  return false
end

function Popover:onEvent(event)
  if not self:isVisible() then
    return false
  end

  if self.props.dismissOnEscape ~= false and isEscapeKey(event) then
    self:dismiss()
    return true
  end

  local isSpatial = (event.type == "mouseButton" or event.type == "mouseMotion" or event.type == "mouseWheel")
  if not isSpatial then
    return self:dispatchToChildren(0, 0, event)
  end

  local lx, ly
  if event.gx ~= nil and event.gy ~= nil then
    lx = event.gx - self.screenX
    ly = event.gy - self.screenY
  else
    lx = (event.x or 0) - (self.props.x or 0)
    ly = (event.y or 0) - (self.props.y or 0)
  end

  if self:contains(lx, ly) then
    if self:dispatchToChildren(lx, ly, event) then
      return true
    end
    if event.type == "mouseButton" or event.type == "mouseWheel" then
      return true
    end
    return false
  end

  if event.type == "mouseButton" and event.isDown and self.props.dismissOnOutsideClick ~= false then
    self:dismiss()
    return self.props.consumeOutsideClick ~= false
  end

  return false
end

return Popover
