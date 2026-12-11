MASK = (1 << 63) - 1
state = 88172645463325252
total = 0
for _ in range(100000000):
    state = (state * 6364136223846793005 + 1442695040888963407) & MASK
    total += (state >> 33) & 127
print(total)
print(state)
