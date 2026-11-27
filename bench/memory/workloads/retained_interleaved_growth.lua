retained = {{}, {}}
for i = 1, 6000 do
    retained[1][i] = i
    retained[2][i] = i
end
print(#retained[1], #retained[2])
