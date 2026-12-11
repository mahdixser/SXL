import sys
sys.setrecursionlimit(100000)
def make(d):
    if d == 0:
        return 0
    return [make(d - 1), make(d - 1)]
def check(t):
    if t == 0:
        return 1
    return 1 + check(t[0]) + check(t[1])
print(check(make(16)))
print(check(make(16)))
