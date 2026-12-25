-- Driver of the cross language test for ebm2lua. See ../README.md for the protocol.
local generated, cases, start = arg[1], arg[2], math.tointeger(tonumber(arg[3]))
local module = dofile(generated)

-- Errors that are not from a check that the generated code makes (error("...") and the range of
-- the value that string.pack writes). An index out of range and a value that is not an integer
-- are found by _bgn.at, _bgn.set and _bgn.int, but they are what a panic or an IndexError is in
-- the other languages.
local CRASHES = {
    "attempt to ", "stack overflow", "not enough memory", "table index is nil",
    "has no integer representation", "invalid key to 'next'", "is out of range: the length is",
    "not an integer: ", "not a number: ", "value out of range",
}

local function crash(message)
    for _, c in ipairs(CRASHES) do
        if string.find(message, c, 1, true) then
            return true
        end
    end
    return false
end

local function is_struct(x)
    return type(x) == "table" and getmetatable(x) ~= nil
end

-- Hidden names of the generated code (ADR 0044): _tmpN, _StructN, _encode, _decode
local SKIPPED = { new = true, decode = true, encode = true }

local dump

local function members(v, out)
    for name, x in pairs(v) do
        if string.sub(name, 1, 1) == "_" then
            -- the storage of a union or of packed bit fields belongs to v
            if is_struct(x) then
                members(x, out)
            else
                out[name] = dump(x)
            end
        else
            out[name] = dump(x)
        end
    end
    local cls = getmetatable(v)
    for name, f in pairs(cls) do
        if type(f) == "function" and not SKIPPED[name] and string.sub(name, 1, 1) ~= "_"
            and string.sub(name, 1, 4) ~= "set_" and debug.getinfo(f, "u").nparams == 1 then
            local ok, x = pcall(f, v)
            if ok and x ~= nil then
                out["?" .. name] = dump(x)
            end
        end
    end
end

-- A sequence; a struct is an object
local ARRAY = {}

dump = function(v)
    local t = type(v)
    if t == "nil" then
        return nil
    elseif t == "boolean" then
        return v and 1 or 0
    elseif t == "number" then
        if math.type(v) == "integer" then
            if v < 0 then
                return "i64:" .. tostring(v)
            end
            return v
        end
        if v ~= v then
            return "f:nan"
        end
        return "f:" .. string.gsub(string.pack(">d", v), ".", function(c) return string.format("%02x", string.byte(c)) end)
    elseif t == "string" then
        local out = setmetatable({}, ARRAY)
        for i = 1, #v do
            out[i] = string.byte(v, i)
        end
        return out
    elseif is_struct(v) then
        local out = {}
        members(v, out)
        return out
    else
        local out = setmetatable({}, ARRAY)
        for i = 1, #v do
            out[i] = dump(v[i])
        end
        return out
    end
end

local function json_string(s)
    return '"' .. string.gsub(s, '[%c"\\\128-\255]', function(c)
        return string.format("\\u%04x", string.byte(c))
    end) .. '"'
end

local function json(v)
    local t = type(v)
    if t == "number" then
        return string.format("%d", v)
    elseif t == "string" then
        return json_string(v)
    elseif t == "boolean" then
        return v and "true" or "false"
    elseif getmetatable(v) == ARRAY then
        local parts = {}
        for i = 1, #v do
            parts[i] = json(v[i])
        end
        return "[" .. table.concat(parts, ",") .. "]"
    else
        local keys = {}
        for k in pairs(v) do
            keys[#keys + 1] = k
        end
        table.sort(keys)
        local parts = {}
        for i, k in ipairs(keys) do
            parts[i] = json_string(k) .. ":" .. json(v[k])
        end
        return "{" .. table.concat(parts, ",") .. "}"
    end
end

local function hex(s)
    return (string.gsub(s, ".", function(c) return string.format("%02x", string.byte(c)) end))
end

local function run(cls, data)
    local ok, object, next_pos = pcall(cls.decode, data)
    if not ok then
        local e = tostring(object)
        return { s = "decode", e = e, c = crash(e) }
    end
    local res = { n = next_pos - 1 }
    local dumped
    ok, dumped = pcall(dump, object)
    if not ok then
        res.s, res.e, res.c = "dump", tostring(dumped), true
        return res
    end
    res.v = dumped
    local encoded
    ok, encoded = pcall(object.encode, object)
    if not ok then
        local e = tostring(encoded)
        res.s, res.e, res.c = "encode", e, crash(e)
        return res
    end
    res.s, res.o = "ok", hex(encoded)
    return res
end

local i = 0
for line in io.lines(cases) do
    if i >= start then
        local fmt, hexa = string.match(line, "^([^\t]*)\t?(.*)$")
        local data = string.gsub(hexa, "%x%x", function(h) return string.char(tonumber(h, 16)) end)
        local res
        -- a format inside another one is a table of the file as well
        local cls = module[fmt] or module[string.match(fmt, "([^.]*)$")]
        if cls == nil then
            res = { s = "decode", e = "no format " .. fmt, c = true }
        else
            res = run(cls, data)
        end
        res.i = i
        io.write(json(res), "\n")
        io.flush()
    end
    i = i + 1
end
