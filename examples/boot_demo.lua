print("boot demo on", _VERSION)
local squares = {}
for i = 1, 10 do squares[i] = i * i end
print("squares:", table.concat(squares, ","))
print("half:", 7 / 2, "int:", 7 // 2, "big:", 2^31)
