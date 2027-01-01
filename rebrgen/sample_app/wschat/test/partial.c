/* partial: a frame that arrives one byte at a time. ws_read_frame waits for the bytes that the last
   decode said it needs (SHORT_INPUT: offset + value), so a frame is decoded only a few times however long
   it is. build and run: test/test.py (case_partial_decode) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wsio.h"
int main(void) {
    int failed = 0;
    size_t sizes[] = {0, 5, 125, 126, 1000, 70000};
    for (int k = 0; k < 6; k++) {
        size_t n = sizes[k];
        uint8_t* p = malloc(n + 1);
        for (size_t i = 0; i < n; i++) p[i] = (uint8_t)i;
        Buf out = {0};
        const char* err;
        const uint8_t key[4] = {9, 8, 7, 6};
        if (ws_write_frame(&out, n + 14, WS_BINARY, true, p, n, key, &err)) return printf("enc %s\n", err), 1;
        WsReader r = {0};
        int tries = 0, res = WS_NEED_MORE;
        size_t len;
        WsFrame f;
        size_t used = 0;
        for (len = 1; len <= out.len; len++) {
            if (len >= r.need) tries++;
            res = ws_read_frame(&r, out.data, len, 1 << 20, &f, &used, &err);
            if (res != WS_NEED_MORE) break;
        }
        int ok = res == WS_OK && f.len == n && used == out.len && (n == 0 || memcmp(f.payload, p, n) == 0) && tries <= 6;
        printf("payload %zu: frame %zu bytes, result %d at %zu, decodes tried %d, ok=%d\n", n, out.len, res, len, tries, ok);
        if (!ok) failed = 1;
        if (res == WS_OK) ws_frame_free(&f);
        buf_free(&out);
        free(p);
    }
    return failed;
}
