--[[
  MicroLua Coroutine & Multi-Result Tests
  /tests/interpreter/test_coroutine.lua
]]

-- Framework-independent smoke checks (the harness depends on pcall, which
-- shares machinery with coroutines)
do
    local co = coroutine.create(function(a)
        local x = coroutine.yield(a + 1)
        return 99, x
    end)
    local ok, v = coroutine.resume(co, 5)
    assert(ok and v == 6, "smoke: first resume yields a+1")
    local ok2, r1, r2 = coroutine.resume(co, "hi")
    assert(ok2 and r1 == 99 and r2 == "hi", "smoke: resume arg becomes yield result")
    assert(coroutine.status(co) == "dead", "smoke: dead after return")
end

local test = require("_base")

test.describe("coroutine lifecycle", function()
    test.it("starts suspended", function()
        local co = coroutine.create(function() end)
        test.expect(coroutine.status(co)).toBe("suspended")
    end)

    test.it("runs to completion", function()
        local co = coroutine.create(function() return 42 end)
        local ok, v = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(v).toBe(42)
        test.expect(coroutine.status(co)).toBe("dead")
    end)

    test.it("rejects resuming a dead coroutine", function()
        local co = coroutine.create(function() end)
        coroutine.resume(co)
        local ok, err = coroutine.resume(co)
        test.expect(ok).toBe(false)
        test.expect(err).toMatch("dead")
    end)

    test.it("first resume passes arguments as parameters", function()
        local co = coroutine.create(function(a, b, c) return a + b + c end)
        local ok, sum = coroutine.resume(co, 1, 2, 3)
        test.expect(ok).toBe(true)
        test.expect(sum).toBe(6)
    end)
end)

test.describe("yield and resume transfer", function()
    test.it("yields values to the resumer", function()
        local co = coroutine.create(function()
            coroutine.yield(1, 2)
        end)
        local ok, a, b = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(a).toBe(1)
        test.expect(b).toBe(2)
    end)

    test.it("resume arguments become yield results", function()
        local got
        local co = coroutine.create(function()
            got = coroutine.yield()
        end)
        coroutine.resume(co)
        coroutine.resume(co, "handed-over")
        test.expect(got).toBe("handed-over")
    end)

    test.it("drives a producer loop", function()
        local co = coroutine.create(function()
            for i = 1, 5 do
                coroutine.yield(i)
            end
            return "done"
        end)
        local sum = 0
        for _ = 1, 5 do
            local ok, v = coroutine.resume(co)
            test.expect(ok).toBe(true)
            sum = sum + v
        end
        test.expect(sum).toBe(15)
        local ok, fin = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(fin).toBe("done")
        test.expect(coroutine.status(co)).toBe("dead")
    end)

    test.it("yields from nested Lua call depth", function()
        local function inner(x)
            coroutine.yield(x * 2)
            return "inner-done"
        end
        local co = coroutine.create(function()
            local r = inner(21)
            return r
        end)
        local ok, v = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(v).toBe(42)
        local ok2, r = coroutine.resume(co)
        test.expect(ok2).toBe(true)
        test.expect(r).toBe("inner-done")
    end)

    test.it("preserves upvalue state across yields", function()
        local count = 0
        local co = coroutine.create(function()
            count = count + 1
            coroutine.yield()
            count = count + 10
        end)
        coroutine.resume(co)
        test.expect(count).toBe(1)
        coroutine.resume(co)
        test.expect(count).toBe(11)
    end)

    test.it("uses varargs after a yield", function()
        local co = coroutine.create(function(...)
            coroutine.yield()
            return select("#", ...)
        end)
        coroutine.resume(co, "a", "b", "c")
        local ok, n = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(n).toBe(3)
    end)
end)

test.describe("error handling", function()
    test.it("reports body errors via resume", function()
        local co = coroutine.create(function() error("boom") end)
        local ok, err = coroutine.resume(co)
        test.expect(ok).toBe(false)
        test.expect(err).toMatch("boom")
        test.expect(coroutine.status(co)).toBe("dead")
    end)

    test.it("forbids yielding from the main thread", function()
        local ok, err = pcall(coroutine.yield)
        test.expect(ok).toBe(false)
        test.expect(err).toMatch("outside a coroutine")
    end)

    test.it("forbids yielding across a C-call boundary", function()
        local co = coroutine.create(function()
            pcall(function() coroutine.yield() end)
            return "survived"
        end)
        -- The pcall'd yield fails, pcall catches it, body completes.
        local ok, r = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(r).toBe("survived")
    end)

    test.it("allows plain pcall inside a coroutine", function()
        local co = coroutine.create(function()
            local ok, v = pcall(function() return 7 end)
            return ok, v
        end)
        local rok, ok, v = coroutine.resume(co)
        test.expect(rok).toBe(true)
        test.expect(ok).toBe(true)
        test.expect(v).toBe(7)
    end)
end)

test.describe("introspection", function()
    test.it("isyieldable is false on main, true inside", function()
        test.expect(coroutine.isyieldable()).toBe(false)
        local co = coroutine.create(function()
            return coroutine.isyieldable()
        end)
        local ok, y = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(y).toBe(true)
    end)

    test.it("running reports main vs coroutine", function()
        local c, isMain = coroutine.running()
        test.expect(c).toBeNil()
        test.expect(isMain).toBe(true)
        local co = coroutine.create(function()
            local inner, m = coroutine.running()
            return inner, m
        end)
        local ok, inner, m = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(inner).toBe(co)
        test.expect(m).toBe(false)
    end)

    test.it("nested coroutines: inner yield reaches the inner resumer", function()
        local inner = coroutine.create(function()
            coroutine.yield("from-inner")
            return "inner-end"
        end)
        local outer = coroutine.create(function()
            local ok, v = coroutine.resume(inner)
            -- Inner yielded to US, not to main
            coroutine.yield("outer-saw:" .. v)
            local ok2, fin = coroutine.resume(inner)
            return fin
        end)
        local ok, msg = coroutine.resume(outer)
        test.expect(ok).toBe(true)
        test.expect(msg).toBe("outer-saw:from-inner")
        local ok2, fin = coroutine.resume(outer)
        test.expect(ok2).toBe(true)
        test.expect(fin).toBe("inner-end")
    end)

    test.it("close kills a suspended coroutine", function()
        local co = coroutine.create(function()
            coroutine.yield()
            return "never"
        end)
        coroutine.resume(co)
        local ok = coroutine.close(co)
        test.expect(ok).toBe(true)
        test.expect(coroutine.status(co)).toBe("dead")
    end)
end)

test.describe("state isolation", function()
    test.it("main locals survive a deep coroutine", function()
        local keeper = "untouched"
        local co = coroutine.create(function()
            local a, b, c, d = 1, 2, 3, 4
            local function deep(n)
                local x, y = n * 2, n * 3
                if n > 0 then return deep(n - 1) end
                return x + y
            end
            return deep(5)
        end)
        coroutine.resume(co)
        test.expect(keeper).toBe("untouched")
    end)

    test.it("two coroutines do not share locals", function()
        local mk = function(base)
            return coroutine.create(function()
                local v = base
                coroutine.yield()
                return v
            end)
        end
        local c1, c2 = mk(100), mk(200)
        coroutine.resume(c1)
        coroutine.resume(c2)
        local _, v1 = coroutine.resume(c1)
        local _, v2 = coroutine.resume(c2)
        test.expect(v1).toBe(100)
        test.expect(v2).toBe(200)
    end)
end)

test.describe("multi-result semantics", function()
    test.it("adjusts results in assignment lists", function()
        local function two() return 1, 2 end
        local a, b, c = two()
        test.expect(a).toBe(1)
        test.expect(b).toBe(2)
        test.expect(c).toBeNil()
    end)

    test.it("truncates in the middle of a list", function()
        local function two() return 1, 2 end
        local a, b = two(), 9
        test.expect(a).toBe(1)
        test.expect(b).toBe(9)
    end)

    test.it("parenthesized calls give exactly one value", function()
        local function two() return 1, 2 end
        local a, b = (two())
        test.expect(a).toBe(1)
        test.expect(b).toBeNil()
    end)

    test.it("passes all results as final call arguments", function()
        local function two() return 3, 4 end
        local function sum(...)
            local t = { ... }
            return t[1] + t[2]
        end
        test.expect(sum(two())).toBe(7)
    end)

    test.it("expands varargs in table constructors", function()
        local function pack2(...)
            local t = { ... }
            return #t
        end
        test.expect(pack2(10, 20, 30)).toBe(3)
    end)

    test.it("counts varargs via select", function()
        local function n(...) return select("#", ...) end
        test.expect(n()).toBe(0)
        test.expect(n(1)).toBe(1)
        test.expect(n(1, nil, 3)).toBe(3)
    end)

    test.it("returns everything from a tail call", function()
        local function two() return 5, 6 end
        local function fwd() return two() end
        local a, b = fwd()
        test.expect(a).toBe(5)
        test.expect(b).toBe(6)
    end)

    test.it("runs deep tail recursion in constant frame space", function()
        local function loop(n)
            if n == 0 then return "bottom" end
            return loop(n - 1)
        end
        -- Frame cap is 64; only frame reuse makes 10000 levels possible.
        test.expect(loop(10000)).toBe("bottom")
    end)
end)

test.describe("dead coroutine ownership", function()
    test.it("preserves returned closures and repeated close results", function()
        local co = coroutine.create(function()
            local n = 41
            return function() n = n + 1; return n end
        end)
        local ok, f = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(f()).toBe(42)
        test.expect(coroutine.status(co)).toBe("dead")
        test.expect(coroutine.close(co)).toBe(true)
        test.expect(coroutine.close(co)).toBe(true)
        test.expect(f()).toBe(43)
        test.expect(coroutine.resume(co)).toBe(false)
    end)

    test.it("preserves errors and escaped values after close", function()
        local f
        local co = coroutine.create(function()
            local t = {42}
            f = function() return t[1] end
            error("retained-error")
        end)
        local ok, msg = coroutine.resume(co)
        test.expect(ok).toBe(false)
        local closed, err = coroutine.close(co)
        test.expect(closed).toBe(false)
        test.expect(err).toBe(msg)
        closed, err = coroutine.close(co)
        test.expect(closed).toBe(false)
        test.expect(err).toBe(msg)
        test.expect(f()).toBe(42)
    end)
end)

test.describe("growable coroutine stacks", function()
    test.it("recurses far past the initial frame capacity", function()
        local function depth(n) if n == 0 then return 0 end return 1 + depth(n - 1) end
        local co = coroutine.create(function(n) return depth(n) end)
        local ok, v = coroutine.resume(co, 50)
        test.expect(ok).toBe(true)
        test.expect(v).toBe(50)
    end)

    test.it("keeps open upvalues valid when locals grow", function()
        -- Each level captures a local, then a deeper call grows the locals
        -- stack; every closure must still see (and update) its own slot.
        local getters = {}
        local function nest(n)
            local mine = n * 10
            getters[n] = function(d) mine = mine + (d or 0); return mine end
            if n < 40 then nest(n + 1) end
            coroutine.yield(n)
            return mine
        end
        local co = coroutine.create(function() return nest(1) end)
        local ok, v = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(v).toBe(40)
        for i = 1, 40 do test.expect(getters[i]()).toBe(i * 10) end
        test.expect(getters[7](3)).toBe(73)
        -- unwind every level: each returns its (possibly updated) local
        local last
        for _ = 1, 40 do ok, last = coroutine.resume(co) end
        test.expect(ok).toBe(true)
        test.expect(last).toBe(10)
        test.expect(getters[7]()).toBe(73)
    end)

    test.it("passes many arguments, yields and results", function()
        local co = coroutine.create(function(...)
            local n = select("#", ...)
            local back = {coroutine.yield(...)}
            return n, #back, table.unpack(back)
        end)
        -- 24 values: past every initial coroutine capacity, within the
        -- main thread's argument arena (the varargs plus select's copy)
        local args = {}
        for i = 1, 24 do args[i] = i end
        local res = {coroutine.resume(co, table.unpack(args))}
        test.expect(res[1]).toBe(true)
        test.expect(#res).toBe(25)
        test.expect(res[25]).toBe(24)
        local fin = {coroutine.resume(co, table.unpack(args, 1, 20))}
        test.expect(fin[1]).toBe(true)
        test.expect(fin[2]).toBe(24)
        test.expect(fin[3]).toBe(20)
        test.expect(fin[23]).toBe(20)
    end)

    test.it("grows a coroutine resumer receiving many values", function()
        local inner = coroutine.create(function()
            local t = {}
            for i = 1, 45 do t[i] = i * 2 end
            coroutine.yield(table.unpack(t))
            return table.unpack(t, 1, 20)
        end)
        local outer = coroutine.create(function()
            local a = {coroutine.resume(inner)}
            local b = {coroutine.resume(inner)}
            return #a, a[46], #b, b[21]
        end)
        local ok, na, last, nb, lastb = coroutine.resume(outer)
        test.expect(ok).toBe(true)
        test.expect(na).toBe(46)
        test.expect(last).toBe(90)
        test.expect(nb).toBe(21)
        test.expect(lastb).toBe(40)
    end)

    test.it("expands varargs beyond the initial eval capacity", function()
        -- pass's VARARG pushes 23 values onto a 16-slot initial stack;
        -- every frame copies its varargs, so stay inside the 64-slot
        -- argument arena (20 + 20 + 23).
        local function count(...) local t = {...} return #t, t[#t] end
        local function pass(...) return count(1, 2, 3, ...) end
        local co = coroutine.create(function(...) return pass(...) end)
        local args = {}
        for i = 1, 20 do args[i] = i * 3 end
        local ok, n, last = coroutine.resume(co, table.unpack(args))
        test.expect(ok).toBe(true)
        test.expect(n).toBe(23)
        test.expect(last).toBe(60)
    end)

    test.it("survives growth inside a C callback", function()
        -- table.sort calls back into Lua; the comparator recurses deeply,
        -- growing the coroutine's stacks while sort's C frame is live.
        local function deep(n, a, b) if n == 0 then return a < b end return deep(n - 1, a, b) end
        local co = coroutine.create(function()
            local t = {}
            for i = 1, 30 do t[i] = (i * 7) % 31 end
            local x = 5
            local f = function() return x end
            table.sort(t, function(a, b) return deep(30, a, b) end)
            x = 6
            return t[1], t[30], f()
        end)
        local ok, lo, hi, cap = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(lo).toBe(1)
        test.expect(hi).toBe(30)
        test.expect(cap).toBe(6)
    end)

    test.it("bounds native recursion through nested resumes", function()
        -- Every resume nests the interpreter on the C stack; coroutines are
        -- cheap enough that the heap no longer bounds this first.
        local depth = 0
        local function nest(n)
            depth = n
            local ok, err = coroutine.resume(coroutine.create(nest), n + 1)
            if not ok then error(err, 0) end
        end
        local ok, err = pcall(nest, 1)
        test.expect(ok).toBe(false)
        test.expect(err).toBe("C stack overflow")
        test.expect(depth > 10).toBe(true)
        -- and the state stays fully usable afterwards
        local co = coroutine.create(function(a) return a * 2 end)
        local ok2, v = coroutine.resume(co, 21)
        test.expect(ok2).toBe(true)
        test.expect(v).toBe(42)
    end)

    test.it("still reports overflow at the main thread's limits", function()
        local function inf(n) return inf(n + 1) + 1 end
        local co = coroutine.create(function() return inf(1) end)
        local ok, err = coroutine.resume(co)
        test.expect(ok).toBe(false)
        test.expect(string.find(err, "overflow") ~= nil).toBe(true)
    end)
end)

-- A call whose result count is fixed (a statement: none; an expression:
-- one) compiles to CALL0/CALL1, which carries no ADJUST: a yield inside one
-- must still normalize the resume values when the coroutine continues.
test.describe("fixed-result calls across yields", function()
    test.it("drops resume values at a statement yield", function()
        local co = coroutine.create(function(a)
            local before = a
            coroutine.yield(1)
            local after = before + 1
            return before, after
        end)
        test.expect(select(2, coroutine.resume(co, 5))).toBe(1)
        local ok, b, c = coroutine.resume(co, "x", "y", "z")
        test.expect(ok).toBe(true)
        test.expect(b).toBe(5)
        test.expect(c).toBe(6)
    end)

    test.it("keeps exactly one resume value at an expression yield", function()
        local co = coroutine.create(function()
            local v = coroutine.yield()
            local w = coroutine.yield()
            local after = 7
            return v, w, after
        end)
        coroutine.resume(co)
        coroutine.resume(co, "first", "extra", "more")
        local ok, v, w, after = coroutine.resume(co)
        test.expect(ok).toBe(true)
        test.expect(v).toBe("first")
        test.expect(w).toBe(nil)
        test.expect(after).toBe(7)
    end)

    test.it("normalizes through Lua frames between the call and the yield", function()
        local function inner(x)
            return coroutine.yield(x), "dropped"
        end
        local co = coroutine.create(function()
            local r = inner(3)
            inner(4)
            return r
        end)
        test.expect(select(2, coroutine.resume(co))).toBe(3)
        test.expect(select(2, coroutine.resume(co, "a", "b"))).toBe(4)
        local ok, r = coroutine.resume(co, "c")
        test.expect(ok).toBe(true)
        test.expect(r).toBe("a")
    end)
end)

assert(test.run())
