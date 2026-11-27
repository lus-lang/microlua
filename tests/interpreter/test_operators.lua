--[[
  MicroLua Operator Precedence & Associativity Tests
  /tests/interpreter/test_operators.lua

  Regression coverage for the Pratt-parser climbing bug where left-associative
  operators recursed at (prec + 1), making `2 + 3 * 4` parse as `(2 + 3) * 4`.
  Comparisons use `==` so exponentiation's float result doesn't perturb the
  check (we test the value, not its formatting).
]]

local test = require("_base")

test.describe("arithmetic precedence", function()
    test.it("multiplication binds tighter than addition", function()
        test.expect(2 + 3 * 4).toBe(14)   -- the exact bug: NOT (2+3)*4 == 20
        test.expect(1 + 1 * 5).toBe(6)
        test.expect(2 * 3 + 1).toBe(7)
    end)

    test.it("multiplication binds tighter than subtraction", function()
        test.expect(8 - 2 * 3).toBe(2)
        test.expect(100 - 5 * 3 + 2).toBe(87)
    end)

    test.it("modulo binds tighter than addition", function()
        test.expect(1 + 2 % 3).toBe(3)        -- 1 + (2%3)
        test.expect(10 + 9 % 4).toBe(11)      -- 10 + (9%4)
    end)
end)

test.describe("associativity", function()
    test.it("addition/subtraction are left-associative", function()
        test.expect(2 - 3 + 4).toBe(3)        -- (2-3)+4, not 2-(3+4)
        test.expect(100 - 10 - 1).toBe(89)    -- (100-10)-1, not 100-(10-1)
    end)

    test.it("multiplication is left-associative", function()
        test.expect(2 * 3 * 4).toBe(24)
    end)

    test.it("exponentiation is right-associative", function()
        test.expect(2 ^ 3 ^ 2 == 512).toBeTrue()   -- 2^(3^2)=2^9, not (2^3)^2=64
        test.expect(2 ^ 2 ^ 3 == 256).toBeTrue()   -- 2^(2^3)=2^8, not (2^2)^3=64
    end)

    test.it("unary minus binds looser than exponentiation", function()
        test.expect(-2 ^ 2 == -4).toBeTrue()       -- -(2^2), not (-2)^2
    end)
end)

test.describe("cross-level precedence", function()
    test.it("arithmetic binds tighter than comparison", function()
        test.expect(1 + 2 < 3 + 4).toBeTrue()      -- (1+2) < (3+4)
        test.expect(2 * 3 == 6).toBeTrue()
        test.expect(2 + 2 * 3 - 1).toBe(7)
    end)

    test.it("comparison binds tighter than and/or", function()
        test.expect(2 + 3 == 5 and 1 or 0).toBe(1)
        test.expect(1 + 1 == 2 and 3 * 2 == 6).toBeTrue()
    end)

    test.it("and binds tighter than or", function()
        -- false and X is false, so result is the `or` branch
        test.expect(false and true or true).toBeTrue()
        test.expect(true or false and false).toBeTrue()
    end)

    test.it("not binds tighter than comparison", function()
        test.expect(not 1 == 2).toBeFalse()        -- (not 1) == 2 -> false == 2
    end)
end)

test.describe("concatenation precedence", function()
    test.it("addition binds tighter than concatenation", function()
        test.expect(1 .. 2 + 3).toBe("15")         -- 1 .. (2+3)
    end)

    test.it("concatenation chains", function()
        test.expect(1 .. 2 .. 3).toBe("123")
    end)
end)

test.describe("float arithmetic canonicalization", function()
    test.it("integral float results collapse to integers", function()
        test.expect(2.5 + 2.5).toBe(5)
        test.expect(2.5 + 2.5 == 5).toBeTrue()
        test.expect(type(2.5 + 2.5)).toBe("number")
        test.expect(7.5 - 2.5).toBe(5)
        test.expect(2.5 * 4).toBe(10)
        test.expect(1.25 * 8.0).toBe(10)
    end)

    test.it("fractional results stay floats", function()
        -- Fractions built by integer division are exact binary values;
        -- decimal literals are avoided here because the freestanding
        -- float parser can be a final-ulp off (pre-existing, documented).
        local half = 1 / 2
        local quarter = 1 / 4
        test.expect(half + quarter).toBe(3 / 4)
        test.expect(half * half).toBe(quarter)
        test.expect(7 / 2 - 5 / 4).toBe(9 / 4)
        test.expect(half + quarter > 0).toBeTrue()
        test.expect(type(half + quarter)).toBe("number")
    end)

    test.it("non-finite results stay floats", function()
        local inf = 1e300 * 1e300
        test.expect(inf > 1e308).toBeTrue()
        local nan = inf - inf
        test.expect(nan == nan).toBe(false)
    end)
end)

test.describe("compare-branch fusion", function()
    test.it("statement conditions behave across all four comparisons", function()
        local hits = 0
        for i = 1, 10 do
            if i < 3 then hits = hits + 1 end
            if i <= 3 then hits = hits + 10 end
            if i == 3 then hits = hits + 100 end
            if i ~= 3 then hits = hits + 1000 end
        end
        test.expect(hits).toBe(2 + 30 + 100 + 9000)
        local i = 0
        while i < 7 do i = i + 2 end
        test.expect(i).toBe(8)
        local j = 10
        repeat j = j - 3 until j <= 0
        test.expect(j).toBe(-2)
    end)

    test.it("comparison results used as values still work", function()
        local b = 1 < 2
        test.expect(b).toBe(true)
        test.expect(type(3 == 3)).toBe("boolean")
        local c = (1 < 2) and (4 < 3)
        test.expect(c).toBe(false)
        test.expect(not (5 < 1)).toBe(true)
        local function pred(x) return x <= 7 end
        test.expect(pred(7)).toBe(true)
        test.expect(pred(8)).toBe(false)
    end)

    test.it("and-chain jumps land after a fused condition", function()
        -- Regression: `a and x < y` patches the and-jump to the position
        -- right after the compare; fusing the compare into the branch
        -- must not strand that target inside the fused instruction.
        local t = { 3, 1, 2 }
        local seen = 0
        for i = 1, 3 do
            if i > 1 and t[i - 1] > t[i] then
                seen = seen + 1
            end
        end
        test.expect(seen).toBe(1)
        local flag = false
        if flag and 1 < 2 then seen = -1 end
        test.expect(seen).toBe(1)
        if (2 < 3) and (4 < 5) then seen = seen + 10 end
        test.expect(seen).toBe(11)
    end)

    test.it("locals read in fused-condition loops are not cleared early", function()
        -- Regression guard for the last-use optimizer: a fused backward
        -- branch (repeat/until compare) is still a loop back-edge, so a
        -- body-local read inside the loop is NOT a last use.
        local x = 5
        local acc = 0
        local i = 0
        repeat
            acc = acc + x -- only textual read of x; loops 3 times
            i = i + 1
        until i >= 3
        test.expect(acc).toBe(15)
    end)
end)

test.describe("integer division and modulo edges", function()
    -- These pin the VM's inline int MOD/DIV fast path against MLuaArith's
    -- semantics: C-truncated MOD, %0 -> 0 (documented divergence from
    -- reference Lua), and the MLUA_INT_MIN pair that traps in hardware if
    -- either path forgets its guard.
    local INT_MIN = -0x7FFFFFFF - 1

    test.it("truncated modulo on negatives", function()
        test.expect(7 % 3).toBe(1)
        test.expect(-7 % 3).toBe(-1)
        test.expect(7 % -3).toBe(1)
        test.expect(-7 % -3).toBe(-1)
    end)

    test.it("modulo by zero yields 0 (documented divergence)", function()
        local z = 0
        test.expect(5 % z).toBe(0)
        test.expect(INT_MIN % z).toBe(0)
    end)

    test.it("INT_MIN % -1 is 0, INT_MIN / -1 goes float", function()
        local m1 = -1
        test.expect(INT_MIN % m1).toBe(0)
        -- quotient 2^31 does not fit I32: must take the float path, and
        -- 2^31 is exactly representable so the value is exact
        test.expect(INT_MIN / m1 == 2147483648).toBeTrue()
    end)

    test.it("evenly-dividing int division stays integer-exact", function()
        test.expect(12 / 4).toBe(3)
        test.expect(-12 / 4).toBe(-3)
        test.expect(12 / -4).toBe(-3)
        test.expect(INT_MIN / 2).toBe(-1073741824)
    end)

    test.it("fractional division takes the float path", function()
        test.expect(7 / 2).toBe(3.5)
        test.expect(-7 / 2).toBe(-3.5)
    end)
end)

test.describe("fused locals shapes", function()
    -- Exercises the GETLOCAL2 / ADD_SET parser fusions through their edge
    -- paths: error propagation out of the fused add, captured (upvalue)
    -- accumulators, and pair reads inside and/or (which must NOT fuse
    -- across the branch the short-circuit inserts).
    test.it("accumulator sum over two locals", function()
        local a, b = 3, 4
        local s = 0
        s = s + a
        s = s + b
        s = s + (a + b)
        test.expect(s).toBe(14)
    end)

    test.it("fused add raises on non-numbers", function()
        local s = 0
        local bad = "x"
        local ok = pcall(function()
            local t = 0
            t = t + bad
            return t
        end)
        test.expect(ok).toBeFalse()
        test.expect(s).toBe(0)
    end)

    test.it("captured accumulator keeps upvalue semantics", function()
        local count = 0
        local function bump(n)
            count = count + n
        end
        bump(2); bump(3)
        test.expect(count).toBe(5)
    end)

    test.it("short-circuit between local reads stays correct", function()
        local x, y = false, 7
        local r = x or y
        test.expect(r).toBe(7)
        local p, q = 1, nil
        test.expect(p and q).toBe(nil)
    end)

    test.it("float and mixed adds through the fused store", function()
        local f = 0.5
        local g = 0.25 -- decimal literal only compared against itself
        f = f + f      -- 1.0 -> canonicalizes to int 1
        test.expect(f).toBe(1)
        local m = 2
        m = m + 0.5
        test.expect(m).toBe(2.5)
        test.expect(g + g == 2 * g).toBeTrue()
    end)
end)

test.describe("immediate-operand fast paths", function()
    -- `x op <literal>` runs as one fused dispatch when x is an int; every
    -- result must match the general path (operand in a variable).
    local INT_MAX = 0x7FFFFFFF
    local INT_MIN = -0x7FFFFFFF - 1
    local xs = {0, 1, -1, 7, -7, 100, -100, 127, -128, 1000003,
                INT_MAX, INT_MIN, INT_MAX - 3, INT_MIN + 3, 2.5, -0.5}
    local function k(v) return v end -- defeats any constant folding

    test.it("add/sub/mul with literals match the variable forms", function()
        for _, x in ipairs(xs) do
            test.expect(x + 1).toBe(x + k(1))
            test.expect(x - 1).toBe(x - k(1))
            test.expect(x + 127).toBe(x + k(127))
            test.expect(x - 128).toBe(x - k(128))
            test.expect(x + -128).toBe(x + k(-128))
            test.expect(x * 3).toBe(x * k(3))
            test.expect(x * -1).toBe(x * k(-1))
            test.expect(x * 0).toBe(x * k(0))
        end
    end)

    test.it("mod with literals matches, including the guarded divisors", function()
        for _, x in ipairs(xs) do
            test.expect(x % 97).toBe(x % k(97))
            test.expect(x % -3).toBe(x % k(-3))
            test.expect(x % 1).toBe(x % k(1))
            test.expect(x % -1).toBe(x % k(-1))
        end
        test.expect(INT_MIN % -1).toBe(0)
        local ok = pcall(function() return xs[2] % 0 end)
        test.expect(ok).toBe(pcall(function() return xs[2] % k(0) end))
    end)

    test.it("compare-branch with literals matches", function()
        for _, x in ipairs(xs) do
            local a = (x < 2) and 1 or 0
            local b = (x < k(2)) and 1 or 0
            test.expect(a).toBe(b)
            local branches = 0
            if x <= -1 then branches = branches + 1 end
            if x == 7 then branches = branches + 10 end
            if x ~= 0 then branches = branches + 100 end
            local expected = 0
            if x <= k(-1) then expected = expected + 1 end
            if x == k(7) then expected = expected + 10 end
            if x ~= k(0) then expected = expected + 100 end
            test.expect(branches).toBe(expected)
        end
    end)

    test.it("non-int left operands take the general path", function()
        test.expect(2.5 + 1).toBe(3.5)
        test.expect(pcall(function() return "10" + 1 end)).toBeFalse()
        local ok = pcall(function() local t = {} return t - 1 end)
        test.expect(ok).toBeFalse()
        test.expect(("a" == 1)).toBeFalse()
        local s = "x"
        test.expect(s ~= 1).toBeTrue()
    end)

    test.it("numeric for: fused variable assignment keeps loop semantics", function()
        local seen = {}
        for i = 10, 1, -3 do seen[#seen + 1] = i end
        test.expect(table.concat(seen, ",")).toBe("10,7,4,1")
        local n = 0
        for i = 1, 0 do n = n + 1 end
        test.expect(n).toBe(0)
        -- the body may reassign its copy; the next step still counts on
        local steps = 0
        for i = 1, 5 do i = i * 100; steps = steps + 1 end
        test.expect(steps).toBe(5)
        -- each iteration captures a fresh variable
        local fs = {}
        for i = 1, 3 do fs[i] = function() return i end end
        test.expect(fs[1]() + fs[2]() * 10 + fs[3]() * 100).toBe(321)
        -- near the int limit
        local last
        for i = INT_MAX - 2, INT_MAX do last = i end
        test.expect(last).toBe(INT_MAX)
    end)

    test.it("calls followed by result adjustment keep their arity", function()
        local function none() end
        local function three() return 1, 2, 3 end
        local a, b = none()
        test.expect(a).toBe(nil)
        test.expect(b).toBe(nil)
        local x = three()
        test.expect(x).toBe(1)
        local p, q, r, s2 = three()
        test.expect(r).toBe(3)
        test.expect(s2).toBe(nil)
        test.expect(select("#", three())).toBe(3)
        local t = {three(), three()}
        test.expect(#t).toBe(4)
        local u, v = string.byte("AB", 1, 2)
        test.expect(u + v).toBe(131)
    end)
end)

assert(test.run())
