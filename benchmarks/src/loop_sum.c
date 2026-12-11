#include <stdio.h>
int main(void) {
    unsigned long long state = 88172645463325252ULL;
    unsigned long long total = 0;
    for (long long i = 0; i < 100000000LL; i++) {
        state = (state * 6364136223846793005ULL + 1442695040888963407ULL)
                & 9223372036854775807ULL;
        total += (state >> 33) & 127ULL;
    }
    printf("%llu\n%llu\n", total, state);
    return 0;
}
