--[[
  MicroLua sealed libraries (MLuaSealLibraries; run with `mlua --seal`)
  /tests/interpreter/test_sealed.lua

  Sealing makes the globals defined at seal time read-only and the library
  tables immutable, which lets the compiler bind `math.abs` & co. at
  compile time and lower hot calls to OP_INTRINSIC. Every observable
  result must be exactly the library's: each intrinsic is compared against
  the same function called through a plain (unsealed) table, which the
  compiler cannot bind.
]]

local test = require("_base")

assert(not pcall(function() math.probe_ = 1 end),
       "test_sealed.lua must run in a sealed state (mlua --seal)")

-- The library functions, reachable only through an ordinary table
local ref = { math = {}, string = {} }
for k, v in pairs(math) do ref.math[k] = v end
for k, v in pairs(string) do ref.string[k] = v end

-- Same value, same subtype (or both NaN), or the same error
local function sameValues(okA, a, okB, b)
    if okA ~= okB then return false end
    if not okA then return a == b end
    if math.type(a) ~= math.type(b) or type(a) ~= type(b) then return false end
    if a ~= a then return b ~= b end
    return a == b
end

-- f and g (an intrinsic and the plain library call) agree
local function same(f, g)
    local okA, a = pcall(f)
    local okB, b = pcall(g)
    return sameValues(okA, a, okB, b)
end

local numbers = { 0, 1, -1, 7, -7, 123456, -123456, 2147483647, -2147483648,
                  1 / 2, -1 / 2, 5 / 2, -5 / 2, 2.0, -2.0, 1e10, -1e10, 1e300,
                  math.huge, -math.huge, math.huge - math.huge, "12", "-3.5",
                  "x", true, nil }
local strings = { "", "a", "hello", "h" .. string.char(195, 169) .. "llo", string.char(230, 151, 165, 230, 156, 172), "abc" .. string.char(0) .. "d",
                  42 }
local positions = { -3, -1, 0, 1, 2, 3, 5, 100, 3 / 2, "2", nil }

test.describe("intrinsics agree with the library", function()
    test.it("math.abs/floor/ceil/sqrt", function()
        for _, x in ipairs(numbers) do
            test.expect(same(function() return (math.abs(x)) end,
                             function() return (ref.math.abs(x)) end)).toBe(true)
            test.expect(same(function() return (math.floor(x)) end,
                             function() return (ref.math.floor(x)) end)).toBe(true)
            test.expect(same(function() return (math.ceil(x)) end,
                             function() return (ref.math.ceil(x)) end)).toBe(true)
            test.expect(same(function() return (math.sqrt(x)) end,
                             function() return (ref.math.sqrt(x)) end)).toBe(true)
        end
        -- nil holes in `numbers` end ipairs early; check nil explicitly
        test.expect(same(function() return (math.abs(nil)) end,
                             function() return (ref.math.abs(nil)) end)).toBe(true)
    end)

    test.it("math.min/max of two", function()
        for _, x in ipairs(numbers) do
            for _, y in ipairs(numbers) do
                test.expect(same(function() return (math.min(x, y)) end,
                             function() return (ref.math.min(x, y)) end)).toBe(true)
                test.expect(same(function() return (math.max(x, y)) end,
                             function() return (ref.math.max(x, y)) end)).toBe(true)
            end
        end
    end)

    test.it("string.byte/len", function()
        for _, s in ipairs(strings) do
            test.expect(same(function() return (string.len(s)) end,
                             function() return (ref.string.len(s)) end)).toBe(true)
            test.expect(same(function() return (string.byte(s)) end,
                             function() return (ref.string.byte(s)) end)).toBe(true)
            for i = 1, 11 do
                local p = positions[i]
                test.expect(same(function() return (string.byte(s, p)) end,
                             function() return (ref.string.byte(s, p)) end)).toBe(true)
            end
        end
    end)

    test.it("in every single-value context", function()
        local x = -5
        local a = math.abs(x)                      -- local initializer
        local b, c = math.abs(x), math.max(x, 2)   -- list, non-final + final
        local t = { math.abs(x), math.floor(7 / 2) } -- constructor
        test.expect(a + b + c).toBe(12)
        test.expect(t[1] + t[2]).toBe(8)
        test.expect(math.abs(x) * 2 + string.byte("A")).toBe(75) -- operands
        test.expect((math.abs(x))).toBe(5)
        -- multi-value contexts keep the plain call (and its result count)
        test.expect(select("#", string.byte("abc", 1, 3))).toBe(3)
        test.expect(select("#", math.abs(x))).toBe(1)
        local function tail(v) return math.abs(v) end
        test.expect(tail(-9)).toBe(9)
        -- a call as a statement discards its value
        math.abs(x)
    end)

    test.it("bound constants equal the library's values", function()
        test.expect(math.pi).toBe(ref.math.pi)
        test.expect(math.huge).toBe(ref.math.huge)
        test.expect(math.maxinteger).toBe(ref.math.maxinteger)
        test.expect(rawequal == nil).toBe(true) -- still absent by design
        local p = print
        test.expect(p).toBe(print)
        test.expect(type(string.format)).toBe("function")
    end)
end)

test.describe("sealed environment", function()
    test.it("refuses writes to library tables", function()
        local ok, err = pcall(function() math.abs = nil end)
        test.expect(ok).toBe(false)
        test.expect(err).toBe("attempt to modify a sealed library")
        test.expect(pcall(function() math.newfield = 1 end)).toBe(false)
        test.expect(pcall(function() string.byte = string.len end)).toBe(false)
        test.expect(pcall(function() local m = math; m.pi = 3 end)).toBe(false)
        test.expect(pcall(function() table.insert(math, 1) end)).toBe(false)
        test.expect(pcall(table.forward, math, {})).toBe(false)
        test.expect(math.newfield).toBe(nil)
        test.expect(math.abs(-2)).toBe(2)
    end)

    test.it("refuses assignment to globals sealed at seal time", function()
        local ok, err = pcall(function() print = nil end)
        test.expect(ok).toBe(false)
        test.expect(err).toBe("attempt to assign to a sealed global")
        test.expect(pcall(function() math = {} end)).toBe(false)
        test.expect(pcall(load("string, x = 1, 2"))).toBe(false)
        test.expect(pcall(load("math.pi, x = 1, 2"))).toBe(false)
        test.expect(pcall(load("function math.f() end"))).toBe(false)
        test.expect(type(print)).toBe("function")
    end)

    test.it("leaves globals defined later writable", function()
        sealed_test_global = 1
        sealed_test_global = sealed_test_global + 1
        test.expect(sealed_test_global).toBe(2)
        sealed_test_global = nil
        test.expect(sealed_test_global).toBe(nil)
    end)

    test.it("respects locals and upvalues shadowing library names", function()
        local math = { abs = function() return "mine" end, pi = 3 }
        test.expect(math.abs(-1)).toBe("mine")
        test.expect(math.pi).toBe(3)
        local string = { byte = function(s) return #s end }
        local function f() return string.byte("abcd") end
        test.expect(f()).toBe(4)
    end)

    test.it("dumps and reloads sealed code in a sealed state", function()
        local f = function(v) return math.abs(v) + math.floor(v / 2) end
        local g = load(string.dump(f))
        test.expect(g(-6)).toBe(3)
        test.expect(load(string.dump(f, true))(-6)).toBe(3)
    end)
end)

assert(test.run())
