retained = {}
for i = 1, 80 do
    local co = coroutine.create(function() return 42 end)
    local ok, value = coroutine.resume(co)
    assert(ok and value == 42)
    retained[i] = co
end
print(#retained)
