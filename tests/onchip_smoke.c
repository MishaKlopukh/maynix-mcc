/*
 * tests/onchip_smoke.c — Self-contained smoke test compiled by /bin/mcc inside MAYNIX64
 */
static int os_sys3(int num, int a0, int a1, int a2) {
    asm("    PUSH #FP+5");
    asm("    PUSH #FP+4");
    asm("    PUSH #FP+3");
    asm("    PUSH #FP+2");
    asm("    #0x1000000000011 ~> IP");
    asm("    SP+4 ~> SP");
    asm("    #FP ~> SP");
    asm("    POP FP");
    asm("    POP RP");
    asm("    RET");
    return num + a0 + a1 + a2;
}

static void os_puts(const char *s) {
    os_sys3(12, (int)s, 0, 0);
}

static int fib(int n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

typedef struct {
    int a;
    int b;
} pair_t;

static int sw_check(int x) {
    int r = 0;
    switch (x) {
        case 1: r = 10; break;
        case 2: r = 20;
        case 3: r += 5; break;
        default: r = -1;
    }
    return r;
}

extern void *malloc(int words);
extern void  free(void *ptr);

static int heap_check(void) {
    int *big = (int *)malloc(20000);
    if (!big) return 0;
    big[0] = 0x11223344;
    big[10000] = 0x55667788;
    big[19999] = 0x99AABBCC;
    if (big[0] != 0x11223344 || big[10000] != 0x55667788 || big[19999] != 0x99AABBCC) return 0;
    free(big);

    int *a = (int *)malloc(10000);
    int *b = (int *)malloc(10000);
    if (!a || !b) return 0;
    a[0] = 12345;
    a[9999] = 54321;
    b[0] = 67890;
    b[9999] = 9876;
    if (a[0] != 12345 || a[9999] != 54321 || b[0] != 67890 || b[9999] != 9876) return 0;
    free(a);
    free(b);

    int *c = (int *)malloc(20000);
    if (!c) return 0;
    c[0] = 0xCAFEBABE;
    c[19999] = 0x12345678;
    if (c[0] != 0xCAFEBABE || c[19999] != 0x12345678) return 0;
    free(c);
    return 1;
}

int main(void) {
    pair_t p = { .b = 12, .a = 30 };
    int sum = 0;
    for (int i = 0; i < 6; i++) sum += i;
    int f = fib(10);
    int d = 100 / 7;
    int s = sw_check(2);
    if (p.a + p.b == 42 && sum == 15 && f == 55 && d == 14 && s == 25 && heap_check()) {
        os_puts("ONCHIP MCC PASS\n");
        return 0;
    }
    os_puts("ONCHIP MCC FAIL\n");
    return 1;
}
