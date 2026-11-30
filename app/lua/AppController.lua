--[[
    AppController.lua - Coordination & Business Logic for NexRx
    
    The Controller manages state mutations, coordinates between Model
    properties, and synchronizes changes to Hardware.
]]

local R = require("Reactive")
local Model = require("Model")
local Hardware = require("Hardware")
local bands = require("Bands")
local smeter = require("ui.SMeter")

local AppController = {}

-- =============================================================================
-- Internal State
-- =============================================================================

local dirty = {
    VFO = false,
    filters = false,
    AGC = false,
    RF = false,
    OSD = false,
    QSD = false,
    ISG = false,
    volume = false
}

-- =============================================================================
-- BPF Selection Logic
-- =============================================================================

local BpfCal = {
    ranges = {
        { start = 1.8e6,  stop = 3.4e6,  index = 1 },
        { start = 3.2e6,  stop = 7.5e6,  index = 2 },
        { start = 7.3e6,  stop = 14.5e6, index = 3 },
        { start = 14.3e6, stop = 30.0e6, index = 4 }
    }
}
AppController.BpfCal = BpfCal

function BpfCal.calculate(freqHz)
    if not freqHz or freqHz < 1.8e6 then
        return 1
    end
    -- Simple selection with preference for lower index on overlaps
    for _, r in ipairs(BpfCal.ranges) do
        if freqHz >= r.start and freqHz <= r.stop then
            return r.index
        end
    end
    return 4
end

function AppController.markAllDirty()
    dirty.VFO = true
    dirty.filters = true
    dirty.AGC = true
    dirty.RF = true
    dirty.OSD = true
    dirty.QSD = true
    dirty.ISG = true
    dirty.volume = true
end

-- =============================================================================
-- Reactive Logic (Property Coordination)
-- =============================================================================

-- =============================================================================
-- Event Handlers (Registered with Events system)
-- =============================================================================

local events = require("Events")

function AppController.registerHandlers()
    -- VFO Control (Wheel/Arrows)
    events.registerHandler("vfo_control", function(event, widget, props)
        local prop = props.property or "rx.VFO.activeValue"
        local step = props.step or 100
        local current = 0
        
        if prop == "rx.VFO.activeValue" then
            local box = Model.getSelectedSignalBox()
            current = box and box.frequency or 14.074e6
        else
            current = setbox.getNumber(prop)
        end
        
        local delta = 0
        if event.type == "mouseWheel" then
            delta = event.delta * step
        elseif event.type == "key" then
            if event.key == "RIGHT" or event.key == "UP" then delta = step
            elseif event.key == "LEFT" or event.key == "DOWN" then delta = -step end
        end
        
        if delta ~= 0 then
            Model.set(prop, current + delta)
            return true
        end
        return false
    end)

    -- Frequency Entry
    events.registerHandler("freq_entry_start", function(event, widget)
        _G.freqEntryText = ""
        _G.freqEntryCursor = 0
        events.addModeTag("state.FreqEntryMode")
        return true
    end)

    events.registerHandler("freq_entry_text", function(event, widget)
        if not event.text then return false end
        _G.freqEntryText = _G.freqEntryText .. event.text
        _G.freqEntryCursor = #_G.freqEntryText
        return true
    end)

    events.registerHandler("freq_entry_confirm", function(event, widget)
        local val = tonumber(_G.freqEntryText)
        if val then
            -- Handle MHz vs Hz (simple heuristic: < 1000 = MHz)
            if val < 1000 then val = val * 1e6 end
            Model.set("rx.VFO.activeValue", val)
        end
        _G.freqEntryText = ""
        events.removeModeTag("state.FreqEntryMode")
        return true
    end)

    events.registerHandler("freq_entry_cancel", function(event, widget)
        _G.freqEntryText = ""
        events.removeModeTag("state.FreqEntryMode")
        return true
    end)

    -- SignalBox Management
    events.registerHandler("sb_select", function(event, widget)
        if not widget or not widget.data or not widget.data.index then return false end
        Model.selectedSignalBoxIndex:set(widget.data.index)
        return true
    end)

    events.registerHandler("sb_drag_start", function(event, widget)
        if not widget or not widget.data or not widget.data.index then return false end
        Model.selectedSignalBoxIndex:set(widget.data.index)
        AppController.dragState = {
            index = widget.data.index,
            startFreq = Model.getSelectedSignalBox().frequency,
            startX = event.x
        }
        return true
    end)

    events.registerHandler("sb_drag_move", function(event, widget)
        if not AppController.dragState then return false end
        local ds = AppController.dragState
        local box = Model.signalBoxes:peek()[ds.index]
        if not box then return false end

        -- Calculate frequency change based on pixels moved
        -- Need spectrum width and span
        local specW = widget and widget.bounds.w or 1000
        local zoom = Model.waterfall.zoom:get() or 1.0
        local span = _G.sampleRate / zoom
        local hzPerPx = span / specW
        
        local dx = event.x - ds.startX
        local newFreq = ds.startFreq + dx * hzPerPx
        
        -- Handle edge warping
        local margin = 10 -- pixels
        if event.x < widget.bounds.x + margin then
            -- Scroll spectrum left
            local shift = span * 0.1
            Model.spectrumCenterFreq:set(Model.spectrumCenterFreq:peek() - shift)
            ds.startX = ds.startX + (shift / hzPerPx)
        elseif event.x > widget.bounds.x + widget.bounds.w - margin then
            -- Scroll spectrum right
            local shift = span * 0.1
            Model.spectrumCenterFreq:set(Model.spectrumCenterFreq:peek() + shift)
            ds.startX = ds.startX - (shift / hzPerPx)
        end

        box.frequency = newFreq
        return true
    end)

    events.registerHandler("sb_drag_end", function(event, widget)
        AppController.dragState = nil
        return true
    end)

    -- Tab through SignalBoxes
    events.registerHandler("sb_next", function(event, widget)
        local boxes = Model.signalBoxes:peek()
        local idx = Model.selectedSignalBoxIndex:peek()
        idx = (idx % #boxes) + 1
        Model.selectedSignalBoxIndex:set(idx)
        return true
    end)

    -- Naming
    events.registerHandler("sb_name_start", function(event, widget)
        local box = Model.getSelectedSignalBox()
        if not box then return false end
        
        _G.sbNamingText = box.name or ""
        _G.sbNamingCursor = #_G.sbNamingText
        events.addModeTag("state.SbNamingMode")
        return true
    end)

    events.registerHandler("sb_name_text", function(event, widget)
        if not event.text then return false end
        _G.sbNamingText = _G.sbNamingText .. event.text
        _G.sbNamingCursor = #_G.sbNamingText
        return true
    end)

    events.registerHandler("sb_name_confirm", function(event, widget)
        local box = Model.getSelectedSignalBox()
        if box then
            box.name = _G.sbNamingText
        end
        _G.sbNamingText = ""
        events.removeModeTag("state.SbNamingMode")
        return true
    end)

    events.registerHandler("sb_name_cancel", function(event, widget)
        _G.sbNamingText = ""
        events.removeModeTag("state.SbNamingMode")
        return true
    end)
end

function AppController.init()
    AppController.registerHandlers()
    -- Watch selected signal box frequency and sync to hardware
    local updatingBandFromVfo = false
    local updatingRFFromFw = false
    R.watch(function()
        local box = Model.getSelectedSignalBox()
        if not box then return end
        
        local freq = box.frequency
        local mode = box.mode
        
        -- Update Bands system
        if bands and bands.setCurrent then
            bands.setCurrent(freq)
            local currentBand = bands.getCurrent()
            if currentBand ~= "OOB" and Model.rx.selectedBand:peek() ~= currentBand then
                updatingBandFromVfo = true
                Model.rx.selectedBand:set(currentBand)
                updatingBandFromVfo = false
            end
        end
        
        dirty.VFO = true
    end)

    -- Watch Filter specific changes
    R.watch(function()
        Model.filters.hpfBypass:get()
        Model.filters.bpfIndex:get()
        
        local box = Model.getSelectedSignalBox()
        if box then local _ = box.frequency end
        
        dirty.filters = true
    end)

    -- Watch AGC changes
    R.watch(function()
        Model.rx.AGC.enabled:get()
        Model.rx.AGC.mode:get()
        dirty.AGC = true
    end)

    -- Watch host Audio Hang-AGC enable state
    R.watch(function()
        local en = Model.rx.AGC.audioEnabled:get()
        if rx and rx.setAudioAGCEnabled and en ~= nil then
            rx.setAudioAGCEnabled(en)
        end
    end)

    -- Watch RF changes
    R.watch(function()
        Model.rx.RF.gainDB:get()
        Model.rx.RF.attenuationDB:get()
        if not updatingRFFromFw then
            dirty.RF = true
        end
    end)
    
    -- Watch selected mode
    R.watch(function()
        local m = Model.rx.selectedMode:get()
        local Modes = require("Modes")
        Modes.setMode(m)
    end)

    -- Watch Bandpass filter width and center
    R.watch(function()
        local bw = Model.rx.DSP.bandpass.width:get()
        local box = Model.getSelectedSignalBox()
        local mode = (box and box.mode) or Model.rx.selectedMode:get() or "USB"
        if box and box.bandwidth then
            bw = box.bandwidth
        end
        if rx then
            local center = 0.0
            if mode == "USB" then
                center = bw / 2.0
            elseif mode == "LSB" then
                center = -bw / 2.0
            elseif mode == "CW" then
                center = (Model.rx.CW and Model.rx.CW.pitch:peek()) or 700.0
            elseif mode == "AM" or mode == "NFM" or mode == "FM" then
                center = 0.0
            end
            if rx.setBandpassCenter then rx.setBandpassCenter(center) end
            if rx.setBandpassWidth then rx.setBandpassWidth(bw) end
        end
    end)

    -- Watch selected band
    R.watch(function()
        local b = Model.rx.selectedBand:get()
        if updatingBandFromVfo then return end
        local freq = bands and bands.getDefaultFreq and bands.getDefaultFreq(b)
        if freq then
            local current = Model.rx.VFO.activeValue:peek()
            local curBand = bands and bands._getBandForFreq and bands._getBandForFreq(current)
            if curBand ~= b and math.abs(current - freq) > 1 then
                Model.set("rx.VFO.activeValue", freq)
            end
        end
    end)

    -- Watch spectrum center changes: update VFO, BPF branch, and < 1.75 MHz HPF bypass
    R.watch(function()
        local centerHz = Model.spectrumCenterFreq:get()
        local shouldBypass = (centerHz ~= nil and centerHz < 1.75e6)
        local targetBpf = BpfCal.calculate(centerHz or 14.074e6)
        if Model.filters.hpfBypass:peek() ~= shouldBypass then
            Model.set("filters.hpfBypass", shouldBypass)
        end
        if Model.filters.bpfIndex:peek() ~= targetBpf then
            Model.set("filters.bpfIndex", targetBpf)
        end
        dirty.VFO = true
        dirty.filters = true
    end)

    -- Watch ISG changes
    R.watch(function()
        Model.ISG.enabled:get()
        Model.ISG.frequencyHz:get()
        dirty.ISG = true
    end)
    
    -- Watch OSD changes
    R.watch(function()
        if Model.rx.OSD then
            Model.rx.OSD.offsetK:get()
        elseif Model.rx.QSD then
            Model.rx.QSD.offsetK:get()
        end
        dirty.OSD = true
        dirty.QSD = true
    end)

    -- Watch volume changes
    R.watch(function()
        Model.rx.volume.DB:get()
        Model.rx.volume.muted:get()
        dirty.volume = true
    end)

    -- Watch CW Pitch
    R.watch(function()
        local pitch = Model.rx.CW.pitch:get()
        if rx and rx.setBfoOffset and pitch ~= nil then
            rx.setBfoOffset(pitch)
        end
    end)

    -- Watch test tone
    R.watch(function()
        local enabled = Model.rx.testToneEnabled:get()
        if audio and audio.setTestTone and enabled ~= nil then
            audio.setTestTone(enabled, 440.0)
        end
    end)

    AppController.markAllDirty()
end

-- =============================================================================
-- Hardware Synchronization
-- =============================================================================

--- Flush all dirty state to Hardware
-- Call this once per frame at the end of the update loop
function AppController.pollState()
    if not Hardware.isHardwareEnabled() then return end
    
    local state = Hardware.getState()
    if not state then return end

    -- Sync RF sliders from firmware only while firmware RF AGC is active (agc != 3 MANUAL)
    if state.agc ~= nil and math.floor(state.agc + 0.5) ~= 3 then
        updatingRFFromFw = true
        if state.pga ~= nil and math.abs(state.pga - Model.rx.RF.gainDB:peek()) > 0.5 then
            Model.rx.RF.gainDB:set(math.floor(state.pga + 0.5))
        end
        if state.atten ~= nil and math.abs(state.atten - Model.rx.RF.attenuationDB:peek()) > 0.5 then
            local a = math.floor((math.max(0, math.min(45, state.atten)) + 1.5) / 3) * 3
            Model.rx.RF.attenuationDB:set(a)
        end
        if Hardware.recordLastSentRF then
            Hardware.recordLastSentRF(Model.rx.RF.gainDB:peek(), Model.rx.RF.attenuationDB:peek())
        end
        updatingRFFromFw = false
    end

    -- Update Filter status from hardware (not usually needed but for consistency)
    if state.hpfBypass ~= nil then
        if state.hpfBypass ~= Model.filters.hpfBypass:peek() then
            Model.filters.hpfBypass:set(state.hpfBypass)
        end
    end
    if state.bpfIndex ~= nil then
        if state.bpfIndex ~= Model.filters.bpfIndex:peek() then
            Model.filters.bpfIndex:set(state.bpfIndex)
        end
    end
end

function AppController.sync()
    local commands = {}
    local anyDirty = false

    if dirty.VFO then
        local box = Model.getSelectedSignalBox()
        if box then
            local loFreq = Model.spectrumCenterFreq:peek()
            local sigFreq = box.frequency
            local tuneHz = sigFreq - loFreq
            
            commands.VFO = loFreq
            commands.tuningOffset = tuneHz
        end
        dirty.VFO = false
        anyDirty = true
    end

    if dirty.filters then
        local centerHz = Model.spectrumCenterFreq:peek() or 14.074e6
        commands.filters = {
            hpfBypass = (centerHz < 1.75e6),
            bpfIndex = BpfCal.calculate(centerHz)
        }
        dirty.filters = false
        anyDirty = true
    end

    if dirty.volume then
        local vol = Model.rx.volume.DB:peek()
        local muted = Model.rx.volume.muted:peek()
        commands.volume = {
            DB = vol,
            muted = muted
        }
        dirty.volume = false
        anyDirty = true
    end

    if dirty.AGC then
        commands.AGC = {
            enabled = Model.rx.AGC.enabled:peek(),
            mode = Model.rx.AGC.mode:peek()
        }
        dirty.AGC = false
        anyDirty = true
    end

    if dirty.RF then
        local gain = Model.rx.RF.gainDB:peek()
        local atten = Model.rx.RF.attenuationDB:peek()
        commands.RF = {
            gainDB = gain,
            attenuationDB = atten
        }
        dirty.RF = false
        anyDirty = true
    end

    if dirty.OSD or dirty.QSD then
        local offset = 0
        if Model.rx.OSD then
            offset = Model.rx.OSD.offsetK:peek()
        elseif Model.rx.QSD then
            offset = Model.rx.QSD.offsetK:peek()
        end
        commands.OSD = {
            offsetK = offset
        }
        commands.QSD = commands.OSD
        dirty.OSD = false
        dirty.QSD = false
        anyDirty = true
    end

    if dirty.ISG then
        commands.ISG = {
            enabled = Model.ISG.enabled:peek(),
            frequencyHz = Model.ISG.frequencyHz:peek()
        }
        dirty.ISG = false
        anyDirty = true
    end

    if anyDirty then
        Hardware.sync(commands)
    end
end

return AppController
