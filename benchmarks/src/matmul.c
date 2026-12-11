#include <stdio.h>
#include <stdlib.h>
#define N 512
static int a[N][N], b[N][N];
static long long c[N][N];
int main(void) {
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) {
            a[i][j] = (i * 7 + j * 13) % 1000 - 500;
            b[i][j] = (i * 11 + j * 3) % 1000 - 500;
        }
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) {
            long long s = 0;
            for (int k = 0; k < N; k++)
                s += (long long)a[i][k] * b[k][j];
            c[i][j] = s;
        }
    long long total = 0;
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++)
            total += c[i][j];
    printf("%lld\n%lld\n", c[0][0], total);
    return 0;
}
