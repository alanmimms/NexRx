--[[
  UTF8Shim.lua - Minimal Lua 5.4 utf8 library fallback for LuaJIT / Lua 5.1
]]

if not _G.utf8 then
  local utf8 = {}

  local function byteLen(b)
    if b < 0x80 then return 1
    elseif b >= 0xC2 and b <= 0xDF then return 2
    elseif b >= 0xE0 and b <= 0xEF then return 3
    elseif b >= 0xF0 and b <= 0xF4 then return 4
    end
    return nil
  end

  function utf8.char(...)
    local out = {}
    local nArgs = select("#", ...)
    for i = 1, nArgs do
      local cp = select(i, ...)
      if cp <= 0x7F then
        out[#out + 1] = string.char(cp)
      elseif cp <= 0x7FF then
        out[#out + 1] = string.char(
          0xC0 + math.floor(cp / 0x40),
          0x80 + (cp % 0x40)
        )
      elseif cp <= 0xFFFF then
        out[#out + 1] = string.char(
          0xE0 + math.floor(cp / 0x1000),
          0x80 + (math.floor(cp / 0x40) % 0x40),
          0x80 + (cp % 0x40)
        )
      elseif cp <= 0x10FFFF then
        out[#out + 1] = string.char(
          0xF0 + math.floor(cp / 0x40000),
          0x80 + (math.floor(cp / 0x1000) % 0x40),
          0x80 + (math.floor(cp / 0x40) % 0x40),
          0x80 + (cp % 0x40)
        )
      end
    end
    return table.concat(out)
  end

  function utf8.len(s, i, j)
    local len = #s
    local pos = i or 1
    local stop = j or len
    local count = 0
    while pos <= stop do
      local seq = byteLen(s:byte(pos))
      if not seq or (pos + seq - 1) > stop then
        return nil, pos
      end
      pos = pos + seq
      count = count + 1
    end
    return count
  end

  function utf8.offset(s, n, i)
    local len = #s
    local pos = i or (n >= 0 and 1 or (len + 1))
    if n == 0 then
      while pos > 1 and (s:byte(pos) >= 0x80 and s:byte(pos) <= 0xBF) do
        pos = pos - 1
      end
      return pos
    elseif n > 0 then
      local count = 1
      while pos <= len and count < n do
        local seq = byteLen(s:byte(pos)) or 1
        pos = pos + seq
        count = count + 1
      end
      return (count == n) and pos or nil
    else
      local count = 0
      while pos > 1 and count > n do
        pos = pos - 1
        local b = s:byte(pos)
        if b < 0x80 or b >= 0xC0 then
          count = count - 1
        end
      end
      return (count == n) and pos or nil
    end
  end

  function utf8.codes(s)
    local len = #s
    local pos = 1
    return function()
      if pos > len then
        return nil
      end
      local startPos = pos
      local b1 = s:byte(pos)
      local seq = byteLen(b1) or 1
      local cp = b1
      if seq == 2 then
        cp = ((b1 % 0x20) * 0x40) + (s:byte(pos + 1) % 0x40)
      elseif seq == 3 then
        cp = ((b1 % 0x10) * 0x1000)
          + ((s:byte(pos + 1) % 0x40) * 0x40)
          + (s:byte(pos + 2) % 0x40)
      elseif seq == 4 then
        cp = ((b1 % 0x08) * 0x40000)
          + ((s:byte(pos + 1) % 0x40) * 0x1000)
          + ((s:byte(pos + 2) % 0x40) * 0x40)
          + (s:byte(pos + 3) % 0x40)
      end
      pos = pos + seq
      return startPos, cp
    end
  end

  _G.utf8 = utf8
end
