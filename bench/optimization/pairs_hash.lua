local t = {}
for i = 1, 4000 do t[-i] = i end
local sum = 0
for pass = 1, 12 do
    for k, v in pairs(t) do sum = sum + v + k + 1 end
end
print(sum)
