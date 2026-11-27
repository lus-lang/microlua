-- objects: object-style code -- records with named fields read and written
-- in the hot loop (p.x = p.x + p.vx). Stresses string-keyed hash access
-- (GETFIELD_K / SETFIELD_K_POP) rather than arrays. Integer-only.
local function new(x, y)
  return { x = x, y = y, vx = 1, vy = -1, mass = 3, name = "p" }
end
local ps = {}
for i = 1, 100 do ps[i] = new(i, i * 2) end
local s = 0
for step = 1, 3000 do
  for i = 1, 100 do
    local p = ps[i]
    p.x = p.x + p.vx
    p.y = p.y + p.vy * p.mass
    if p.x > 500 then p.vx = -1 elseif p.x < 0 then p.vx = 1 end
    s = (s + p.x - p.y) % 1000003
  end
end
print(s)
