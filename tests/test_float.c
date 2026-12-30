static void putch(int c) {
    *(volatile int *)0x0030 = c;
}

static void puts_s(const char *s) {
    while (*s) putch(*s++);
}

static int fail(int code) {
    puts_s("FAIL ");
    putch('0' + (code / 10));
    putch('0' + (code % 10));
    putch('\n');
    return code;
}

int main(void) {
    float a = 1.5f;
    float b = 2.25f;
    float c;

    /* Basic addition & subtraction */
    c = a + b;
    if (c != 3.75f) return fail(1);
    c = b - a;
    if (c != 0.75f) return fail(2);

    /* Negative numbers & unary minus */
    c = -a;
    if (c != -1.5f) return fail(3);
    c = a + (-b);
    if (c != -0.75f) return fail(4);

    /* Multiplication */
    c = a * b;
    if (c != 3.375f) return fail(5);
    c = 3.0f * (-2.5f);
    if (c != -7.5f) return fail(6);

    /* Division */
    c = 7.5f / 2.5f;
    if (c != 3.0f) return fail(7);
    c = 9.0f / 4.0f;
    if (c != 2.25f) return fail(8);

    /* int <-> float conversions */
    float fi = (float)42;
    if (fi != 42.0f) return fail(9);
    int ii = (int)3.75f;
    if (ii != 3) return fail(10);
    int ni = (int)(-3.75f);
    if (ni != -3) return fail(11);
    float mix = 2 + 0.5f;
    if (mix != 2.5f) return fail(12);

    /* Comparisons */
    if (!(1.5f < 2.5f)) return fail(13);
    if (!(2.5f > 1.5f)) return fail(14);
    if (!(1.5f <= 1.5f)) return fail(15);
    if (!(2.5f >= 2.5f)) return fail(16);
    if (1.5f == 2.5f) return fail(17);
    if (1.5f < 1.5f) return fail(18);
    if (!(-2.0f < -1.0f)) return fail(19);
    if (!(-1.0f < 0.0f)) return fail(20);

    puts_s("FLOAT PASS\n");
    return 0;
}
