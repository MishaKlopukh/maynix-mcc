/*
 * tests/suite.c — Comprehensive end-to-end execution test for maynix/mcc
 * Executes bare-metal with crt0.{64,32}.mo on mayn_soc_emu & mayn32_soc_emu.
 */

static void t_putc(int c) {
    asm("    #FP+2 ~> UART_TX");
}

static void t_puts(const char *s) {
    while (*s) {
        t_putc(*s);
        s++;
    }
}

static void t_fail(const char *name) {
    t_puts("FAIL: ");
    t_puts(name);
    t_putc('\n');
    asm("    HALT");
}

static void check(const char *name, int got, int expected) {
    if (got != expected) {
        t_fail(name);
    }
}

static int fib(int n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

static int g_arr[] = { 10, 20, 30, 40 };

typedef struct {
    int x;
    int y;
} point_t;

static point_t g_pt = { .y = 9, .x = 4 };

static int add_fn(int a, int b) { return a + b; }
static int mul_fn(int a, int b) { return a * b; }

static int static_counter(void) {
    static int cnt = 0;
    cnt += 1;
    return cnt;
}

static int switch_test(int x) {
    int r = 0;
    switch (x) {
        case 1:
            r += 10;
            /* fallthrough */
        case 2:
            r += 20;
            break;
        case 3:
            r = 99;
            break;
        default:
            r = -1;
            break;
    }
    return r;
}

static int goto_test(int n) {
    int sum = 0;
    int i = 0;
loop:
    if (i >= n) goto done;
    sum += i;
    i++;
    goto loop;
done:
    return sum;
}

static int vararg_sum(int count, ...) {
    int *ap = &count + 1;
    int s = 0;
    for (int i = 0; i < count; i++) {
        s += ap[i];
    }
    return s;
}

static int test_compound_side_effect(void) {
    int a[4] = { 1, 2, 3, 4 };
    int idx = 0;
    a[idx++] += 10;
    return a[0] * 10 + idx;
}

int main(void) {
    /* Arithmetic & div/mod */
    check("add", 15 + 27, 42);
    check("sub", 100 - 37, 63);
    check("mul", 6 * 7, 42);
    check("div", 100 / 7, 14);
    check("mod", 100 % 7, 2);
    check("neg", -(5 - 12), 7);
    check("bit", ((0xF0 & 0x3C) | 0x03) ^ 0x0F, 0x3C);
    check("shl", 1 << 5, 32);
    check("shr", 64 >> 2, 16);

    /* Comparisons */
    check("lt", (3 < 5) + (5 < 3), 1);
    check("le", (3 <= 3) + (4 <= 3), 1);
    check("gt", (5 > 3) + (3 > 5), 1);
    check("ge", (5 >= 5) + (3 >= 5), 1);
    check("eq", (7 == 7) + (7 == 8), 1);
    check("ne", (7 != 8) + (7 != 7), 1);

    /* Loops & recursion */
    int s = 0;
    for (int i = 0; i < 10; i++) {
        if (i == 3) continue;
        if (i == 8) break;
        s += i;
    }
    check("loop", s, 0 + 1 + 2 + 4 + 5 + 6 + 7);
    check("fib10", fib(10), 55);

    /* Do-while */
    int dw = 0, di = 0;
    do { dw += di++; } while (di < 5);
    check("dowhile", dw, 10);

    /* Globals & local arrays */
    check("g_arr", g_arr[0] + g_arr[1] + g_arr[2] + g_arr[3], 100);
    int la[4] = { 5, 6, 7 };
    check("l_arr", la[0] + la[1] + la[2] + la[3], 18);

    /* Pointer arithmetic & subtraction */
    int *p0 = &la[0];
    int *p2 = &la[2];
    check("ptr_diff", (int)(p2 - p0), 2);
    check("ptr_idx", *(p0 + 1), 6);

    /* Address-taken scalar */
    int x = 11;
    int *px = &x;
    *px = 33;
    check("addr_local", x, 33);

    /* Structs, designated init, copy, sizeof */
    check("g_pt", g_pt.x * 10 + g_pt.y, 49);
    check("sizeof_pt", sizeof(point_t), 2);
    point_t p = { 3, 8 };
    point_t q;
    q = p;
    q.x += 2;
    check("struct_copy", q.x + q.y + p.x, 16);

    /* Switch with fallthrough */
    check("sw1", switch_test(1), 30);
    check("sw2", switch_test(2), 20);
    check("sw3", switch_test(3), 99);
    check("sw9", switch_test(9), -1);

    /* Goto */
    check("goto", goto_test(6), 15);

    /* Function pointers */
    int (*fp)(int, int) = add_fn;
    int r1 = fp(10, 5);
    fp = mul_fn;
    int r2 = fp(10, 5);
    check("fn_ptr", r1 + r2, 65);

    /* Local static */
    check("static1", static_counter(), 1);
    check("static2", static_counter(), 2);
    check("static3", static_counter(), 3);

    /* Variadic args */
    check("vararg", vararg_sum(4, 10, 20, 30, 40), 100);

    /* Compound assignment side effect evaluated once */
    check("compound_se", test_compound_side_effect(), 111);

    t_puts("ALL PASS\n");
    return 0;
}
