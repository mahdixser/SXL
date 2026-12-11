words = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
         "theta", "iota", "kappa", "lambda", "mu", "nu", "xi",
         "omicron", "pi", "rho", "sigma", "tau", "upsilon"]
state = 123456789
parts = []
for _ in range(300000):
    state = (state * 1103515245 + 12345) % 2147483648
    parts.append(words[state % 20])
text = " ".join(parts)
n_tokens = 0
total_chars = 0
longest = 0
cur = 0
for ch in text:
    if ch == " ":
        if cur > 0:
            n_tokens += 1
            total_chars += cur
            if cur > longest:
                longest = cur
            cur = 0
    else:
        cur += 1
if cur > 0:
    n_tokens += 1
    total_chars += cur
    if cur > longest:
        longest = cur
print(n_tokens)
print(total_chars)
print(longest)
