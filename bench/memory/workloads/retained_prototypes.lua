local program = "local x = 2\n" .. string.rep("x = x + 1\n", 40) .. "return x\n"
retained = {}
local sum = 0
for i = 1, 16 do
    retained[i] = assert(load(program))
    sum = sum + retained[i]()
end
print(sum)
