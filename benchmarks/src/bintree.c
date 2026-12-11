#include <stdio.h>
#include <stdlib.h>
typedef struct Node { struct Node *l, *r; } Node;
static Node *make(int d) {
    if (d == 0) return NULL;
    Node *n = malloc(sizeof(Node));
    n->l = make(d - 1);
    n->r = make(d - 1);
    return n;
}
static long long check(Node *t) {
    if (!t) return 1;
    return 1 + check(t->l) + check(t->r);
}
int main(void) {
    long long c1 = check(make(16));
    long long c2 = check(make(16));
    printf("%lld\n%lld\n", c1, c2);
    return 0;
}
