n = 512
a = [[(i * 7 + j * 13) % 1000 - 500 for j in range(n)] for i in range(n)]
b = [[(i * 11 + j * 3) % 1000 - 500 for j in range(n)] for i in range(n)]
c = []
for i in range(n):
    ai = a[i]
    row = []
    for j in range(n):
        s = 0
        for k in range(n):
            s += ai[k] * b[k][j]
        row.append(s)
    c.append(row)
total = 0
for row in c:
    for v in row:
        total += v
print(c[0][0])
print(total)
