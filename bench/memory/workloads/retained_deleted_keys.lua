retained = {}
local keys = {}
for i = 1, 150 do
    local key = {}
    for j = 1, 32 do key[j] = j end
    keys[i] = key
    retained[key] = true
end
for i = 1, #keys do retained[keys[i]] = nil end
print(next(retained) == nil)
