/*
 * tests/opt_sample.c — Sample C program for hand-analyzing mcc optimizations
 */

typedef struct {
    int x;
    int y;
} point_t;

int sum_array(int *a, int n) {
    int s = 0;
    for (int i = 0; i < n; i++) {
        s += a[i];
    }
    return s;
}

int point_dot(point_t *p, int scale) {
    return (p->x + p->y) * scale;
}

int main(void) {
    int arr[4];
    arr[0] = 10;
    arr[1] = 20;
    arr[2] = 30;
    arr[3] = 40;
    point_t pt = { 3, 4 };
    int s = sum_array(arr, 4);
    int d = point_dot(&pt, 8);
    return s + d;
}
