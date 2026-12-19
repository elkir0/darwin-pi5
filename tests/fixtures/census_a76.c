/* A small C file compiled for a Cortex-A76 (ARMv8.2 + RCpc + dot product).
 *
 * The test compiles it with `clang -O2 -mcpu=cortex-a76 -c` and asserts that
 * none of the words of its __TEXT,__text classifies into any census class:
 * the census must not claim an encoding the A76 executes.  The words of the
 * object built on 2026-12-13 are hard-coded in tests/test_pacstrip_census.py
 * as A76_COMPILED_WORDS, so the check also runs where clang is absent.
 */

#include <stdint.h>
#include <string.h>

int g_sink;

static int dot_product(const int8_t *a, const int8_t *b, int n) {
    int acc = 0;
    for (int i = 0; i < n; i++) acc += a[i] * b[i];
    return acc;
}

uint32_t crc_like(uint32_t crc, const uint8_t *buf, int n) {
    for (int i = 0; i < n; i++) crc = (crc >> 8) ^ (uint32_t)buf[i] * 2654435761u;
    return crc;
}

double fp_work(double x, float y) {
    double z = x * 1.5 + y;
    if (z > 3.0) z = __builtin_sqrt(z);
    return z / (x - y + 1e-9);
}

int branchy(int x) {
    if (x & 1) return x * 3 + 1;
    if (x & 2) return x ^ 0x55;
    return x >> 1;
}

void mem_work(char *dst, const char *src, int n) {
    memcpy(dst, src, n);
    memset(dst + n, 'a', 16);
    dst[0] = (char)dot_product((const int8_t *)src, (const int8_t *)src, n);
}

int top(int x) {
    g_sink = branchy(x) + (int)fp_work(x, 2.0f) + crc_like(x, (const uint8_t *)"hi", 2);
    mem_work((char *)&g_sink, "abc", 3);
    return g_sink;
}
