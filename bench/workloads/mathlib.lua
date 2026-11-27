-- mathlib: a numeric kernel written the plain way, calling the standard
-- library through its globals in the hot loop (math.abs/floor/max/min,
-- string.byte/len) -- the global + field lookups and C-call overhead that
-- sealed libraries (mlua --seal) bind at compile time and lower to
-- intrinsics. Integer results only, so the stdout gate holds.
local s = "the quick brown fox jumps over the lazy dog"
local n = string.len(s)
local acc, peak, low = 0, 0, 0
for i = 1, 400000 do
  local c = string.byte(s, i % n + 1)
  local d = math.abs(c - 100) + math.floor(i / 7)
  peak = math.max(peak, d % 1000)
  low = math.min(low, 50 - d % 101)
  acc = (acc + d * 3 + c) % 1000003
end
print(acc, peak, low, string.len(s))
