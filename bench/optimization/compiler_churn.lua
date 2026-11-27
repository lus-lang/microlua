local program = "local x = 2\n" .. string.rep("x = x + 1\n", 40) .. "return x\n"
local sum = 0
for i = 1, 400 do
    local f = assert(load(program))
    sum = sum + f()
end
print(sum)
