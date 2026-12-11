#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const char *words[20] = {
    "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta",
    "iota", "kappa", "lambda", "mu", "nu", "xi", "omicron", "pi", "rho",
    "sigma", "tau", "upsilon" };
int main(void) {
    size_t cap = 1u << 22;
    char *text = malloc(cap);
    size_t len = 0;
    unsigned long long state = 123456789;
    for (int i = 0; i < 300000; i++) {
        state = (state * 1103515245ULL + 12345ULL) % 2147483648ULL;
        const char *w = words[state % 20];
        size_t wl = strlen(w);
        if (len + wl + 1 >= cap) { cap *= 2; text = realloc(text, cap); }
        if (len) text[len++] = ' ';
        memcpy(text + len, w, wl);
        len += wl;
    }
    text[len] = 0;
    long long n_tokens = 0, total_chars = 0, longest = 0, cur = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == ' ') {
            if (cur > 0) {
                n_tokens++; total_chars += cur;
                if (cur > longest) longest = cur;
                cur = 0;
            }
        } else cur++;
    }
    if (cur > 0) { n_tokens++; total_chars += cur; if (cur > longest) longest = cur; }
    printf("%lld\n%lld\n%lld\n", n_tokens, total_chars, longest);
    free(text);
    return 0;
}
