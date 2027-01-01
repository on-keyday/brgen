/* bench: the time of ws_write_frame / ws_read_frame for a payload of N bytes (masked), and of a loop
   that does the same by hand. build: see build.sh (BENCH=1) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "wsio.h"

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char** argv) {
    size_t n = argc > 1 ? strtoull(argv[1], NULL, 10) : 1 << 20;
    int rounds = argc > 2 ? atoi(argv[2]) : 50;
    uint8_t* payload = malloc(n);
    for (size_t i = 0; i < n; i++) payload[i] = (uint8_t)i;
    const uint8_t key[4] = {1, 2, 3, 4};
    const char* err;
    double t0 = now();
    Buf out = {0};
    for (int r = 0; r < rounds; r++) {
        out.len = 0;
        if (ws_write_frame(&out, n + 14, WS_BINARY, true, payload, n, key, &err)) return printf("encode: %s\n", err), 1;
    }
    double t1 = now();
    for (int r = 0; r < rounds; r++) {
        WsReader rd = {0};
        WsFrame f;
        size_t used;
        if (ws_read_frame(&rd, out.data, out.len, n, &f, &used, &err)) return printf("decode: %s\n", err ? err : "?"), 1;
        if (f.len != n || memcmp(f.payload, payload, n)) return printf("decode: wrong payload\n"), 1;
        ws_frame_free(&f);
    }
    double t2 = now();
    /* by hand: the same mask loop, into a buffer of the right size */
    uint8_t* hand = malloc(n + 14);
    for (int r = 0; r < rounds; r++) {
        for (size_t i = 0; i < n; i++) hand[14 + i] = payload[i] ^ key[i % 4];
        __asm__ volatile("" : : "r"(hand) : "memory"); /* keeps the loop */
    }
    double t3 = now();
    printf("payload %zu bytes x %d: encode %.1f MB/s, decode %.1f MB/s, a mask loop by hand %.1f MB/s\n", n, rounds,
           n * rounds / (t1 - t0) / 1e6, n * rounds / (t2 - t1) / 1e6, n * rounds / (t3 - t2) / 1e6);
    free(hand);
    free(payload);
    buf_free(&out);
    return 0;
}
