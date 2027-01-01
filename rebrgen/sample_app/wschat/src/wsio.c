/* wschat: the WebSocket frames, over the C code generated from example/websocket.bgn */
#include "wsio.h"

#include <stdlib.h>
#include <string.h>

#include "websocket.h" /* generated: --output-mode=header */

int buf_reserve(Buf* b, size_t extra, size_t limit) {
    if (extra > limit || b->len > limit - extra) return -1;
    if (b->cap - b->len >= extra) return 0;
    size_t cap = b->cap ? b->cap : 256;
    while (cap - b->len < extra) cap = cap > limit / 2 ? limit : cap * 2;
    uint8_t* data = realloc(b->data, cap);
    if (!data) return -1;
    b->data = data;
    b->cap = cap;
    return 0;
}

int buf_append(Buf* b, const void* p, size_t n, size_t limit) {
    if (buf_reserve(b, n, limit) != 0) return -1;
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
    return 0;
}

void buf_consume(Buf* b, size_t n) {
    if (n >= b->len) {
        b->len = 0;
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

void buf_free(Buf* b) {
    free(b->data);
    memset(b, 0, sizeof *b);
}

/* The failures of Frame_decode and Frame_encode come here, through EBM_EMIT_ERROR_INFO (src/ebm_config.h).
   e->input is the DecoderInput or the EncoderInput of the call (e->is_encode): each is the first member of a
   Reader or a Writer, which keeps the last error. */
typedef struct {
    int kind; /* EBM_ERROR_*; -1: none */
    const char* text;
    size_t offset;
    uint64_t value;
} WsError;

/* The DecoderInput is the first member, so that the handlers find the rest from the pointer they get. */
typedef struct {
    DecoderInput in;
    FreeFunctionInput free;
    size_t limit; /* the largest payload */
    bool over_limit;
    WsError error;
} Reader;


/* frees only what reader_reserve made: a vector with capacity 0 is a view of the input (c_output.md) */
static void reader_free(FreeFunctionInput* self, VECTOR_OF(void)* v, size_t elem_size) {
    (void)self;
    (void)elem_size;
    if (!v->data || v->capacity == 0) return;
    free(v->data);
}

static void reader_deallocate(FreeFunctionInput* self, void* p) {
    (void)self;
    free(p);
}

/* The payload is reserved once with its length (input.map); a payload over the limit fails here */
static int reader_reserve(DecoderInput* self, VECTOR_OF(void)* v, size_t size, size_t elem_size) {
    Reader* r = (Reader*)self;
    if (v->capacity >= size) return 0;
    if (size > r->limit) {
        r->over_limit = true;
        return -1;
    }
    void* p = realloc(v->data, size * elem_size); /* elem_size is 1: size <= limit does not overflow */
    if (!p) return -1;
    v->data = p;
    v->capacity = size;
    return 0;
}

/* Without reserve the decode would append byte by byte; it is still called if reserve was not enough */
static int reader_append(DecoderInput* self, VECTOR_OF(void)* v, const void* data, size_t size, const char* type) {
    (void)type;
    if (v->size == v->capacity && reader_reserve(self, v, v->capacity ? v->capacity * 2 : 64, size) != 0) return -1;
    memcpy((uint8_t*)v->data + v->size * size, data, size);
    v->size++;
    return 0;
}

/* the payload length the decode has read so far; false while it is not known */
static bool known_length(Frame* f, uint64_t* len) {
    if (f->PayloadLength < 126) {
        *len = f->PayloadLength;
        return true;
    }
    OPTIONAL_OF(uint64_t) ext = Frame_get_ExtendedPayloadLength(f);
    if (!ext.has_value) return false;
    *len = ext.value;
    return true;
}

int ws_read_frame(WsReader* wr, const uint8_t* in, size_t len, size_t max_payload, WsFrame* frame, size_t* used, const char** err) {
    memset(frame, 0, sizeof *frame);
    *err = NULL;
    if (len < wr->need) return WS_NEED_MORE;
    Reader r;
    memset(&r, 0, sizeof r);
    r.in.data = in;
    r.in.data_end = in + len;
    r.in.append = reader_append;
    r.in.reserve = reader_reserve;
    r.in.free_input = &r.free;
    r.free.free = reader_free;
    r.free.deallocate = reader_deallocate;
    r.limit = max_payload;
    r.error.kind = -1;
    Frame f;
    int res = Frame_decode(&f, &r.in);
    uint64_t payload_len = 0;
    bool length_known = known_length(&f, &payload_len);
    if (res != 0) {
        Frame_free(&f, &r.free); /* also after a failure (c_output.md) */
        if (r.over_limit || (length_known && payload_len > max_payload)) {
            *err = "the payload is longer than the limit";
            return WS_TOO_BIG;
        }
        if (r.error.kind == EBM_ERROR_SHORT_INPUT && r.error.offset != (size_t)-1) {
            /* value bytes are needed at offset: no decode is tried before they are there */
            wr->need = r.error.value > SIZE_MAX - r.error.offset ? SIZE_MAX : r.error.offset + (size_t)r.error.value;
            if (wr->need <= len) wr->need = len + 1; /* not expected: at least one more byte */
            return WS_NEED_MORE;
        }
        if (r.error.kind == EBM_ERROR_UNSPECIFIED) {
            *err = r.error.text ? r.error.text : "out of memory";
            return WS_NO_MEMORY;
        }
        *err = r.error.text ? r.error.text : "broken frame";
        return WS_ERROR;
    }
    wr->need = 0;
    if (payload_len > max_payload) {
        Frame_free(&f, &r.free);
        *err = "the payload is longer than the limit";
        return WS_TOO_BIG;
    }
    frame->opcode = Frame_get_Opcode(&f);
    frame->fin = Frame_get_FIN(&f);
    frame->rsv = Frame_get_RSV1(&f) || Frame_get_RSV2(&f) || Frame_get_RSV3(&f);
    frame->masked = f.Mask == 1;
    /* Payload is made by reader_reserve (masked, capacity != 0), or is a view of `in` (capacity 0): copy that */
    if (f.Payload.capacity) {
        frame->payload = f.Payload.data; /* now ours */
    }
    else if (f.Payload.size) {
        frame->payload = malloc(f.Payload.size);
        if (!frame->payload) return WS_NO_MEMORY;
        memcpy(frame->payload, f.Payload.data, f.Payload.size);
    }
    frame->len = f.Payload.size;
    *used = r.in.offset;
    return WS_OK;
}

void ws_frame_free(WsFrame* frame) {
    free(frame->payload);
    memset(frame, 0, sizeof *frame);
}

typedef struct {
    EncoderInput out;
    Buf* buf;
    size_t base; /* where this frame starts in buf */
    size_t limit;
    WsError error;
} Writer;

void ws_on_error(const struct EbmError* e) {
    WsError* to = e->is_encode ? &((Writer*)e->input)->error : &((Reader*)e->input)->error;
    *to = (WsError){e->kind, e->text, e->offset, e->value};
}

/* Called when `size` more bytes do not fit after offset (only with EBM_C_ENCODER_GROW, see frame.c) */
static int writer_grow(EncoderInput* self, size_t size) {
    Writer* w = (Writer*)self;
    w->buf->len = w->base + self->offset; /* realloc keeps all the bytes up to cap anyway */
    if (buf_reserve(w->buf, size, w->limit) != 0) return -1;
    self->data = w->buf->data + w->base;
    self->data_end = w->buf->data + w->buf->cap;
    return 0;
}

int ws_write_frame(Buf* out, size_t limit, int opcode, bool fin, const uint8_t* payload, size_t len, const uint8_t* mask_key, const char** err) {
    Frame f;
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, fin ? 1 : 0);
    Frame_set_Opcode(&f, (OpCode)opcode);
    /* The length in 3 forms is ours to choose: PayloadLength first, as the setter of
       ExtendedPayloadLength looks at it to choose the case */
    f.PayloadLength = len < 126 ? (uint8_t)len : len < 0x10000 ? 126 : 127;
    if (len >= 126 && !Frame_set_ExtendedPayloadLength(&f, len)) {
        *err = "the length does not fit the form that PayloadLength chose";
        return WS_ERROR;
    }
    if (mask_key) {
        f.Mask = 1; /* before the setter of MaskingKey, which looks at it */
        ARRAY_OF(uint8_t, 4) key;
        memcpy(key, mask_key, 4);
        Frame_set_MaskingKey(&f, key);
    }
    /* the payload as it is: the encode masks it (input.map(unmask, unmask)) and does not change it */
    f.Payload.data = (uint8_t*)payload;
    f.Payload.size = len; /* capacity 0: a view, which nothing frees */
    Writer w;
    memset(&w, 0, sizeof w);
    w.buf = out;
    w.base = out->len;
    w.limit = limit;
    w.out.data = out->data ? out->data + out->len : NULL;
    w.out.data_end = out->data ? out->data + out->cap : NULL;
    w.out.grow = writer_grow;
    w.error.kind = -1;
    if (Frame_encode(&f, &w.out) != 0) {
        *err = w.error.text ? w.error.text : "encode failed";
        return WS_ERROR;
    }
    out->len = w.base + w.out.offset;
    return WS_OK;
}

/* ---- the handshake: SHA-1 and base64 (used only for Sec-WebSocket-Accept) ---- */

static uint32_t rol(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

static void sha1_block(uint32_t h[5], const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
        else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
        else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
        else f = b ^ c ^ d, k = 0xCA62C1D6;
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

void ws_sha1(const uint8_t* data, size_t n, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t i = 0;
    for (; i + 64 <= n; i += 64) sha1_block(h, data + i);
    uint8_t last[128] = {0};
    size_t rest = n - i;
    memcpy(last, data + i, rest);
    last[rest] = 0x80;
    size_t total = rest + 9 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int j = 0; j < 8; j++) last[total - 1 - j] = (uint8_t)(bits >> (8 * j));
    sha1_block(h, last);
    if (total == 128) sha1_block(h, last + 64);
    for (int j = 0; j < 5; j++) out[4 * j] = h[j] >> 24, out[4 * j + 1] = h[j] >> 16, out[4 * j + 2] = h[j] >> 8, out[4 * j + 3] = (uint8_t)h[j];
}

void ws_base64(const uint8_t* in, size_t n, char* out) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63];
        out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

void ws_accept_key(const char* key, size_t key_len, char out[29]) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t buf[128 + sizeof guid];
    if (key_len > 128) key_len = 128; /* a key is 24 characters; a longer one gives a wrong value, not an overflow */
    memcpy(buf, key, key_len);
    memcpy(buf + key_len, guid, sizeof guid - 1);
    uint8_t digest[20];
    ws_sha1(buf, key_len + sizeof guid - 1, digest);
    ws_base64(digest, 20, out);
}

bool ws_utf8_valid(const uint8_t* s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t k;
        uint32_t cp, min;
        if ((c & 0xE0) == 0xC0) k = 1, cp = c & 0x1F, min = 0x80;
        else if ((c & 0xF0) == 0xE0) k = 2, cp = c & 0x0F, min = 0x800;
        else if ((c & 0xF8) == 0xF0) k = 3, cp = c & 0x07, min = 0x10000;
        else return false;
        if (n - i <= k) return false;
        for (size_t j = 1; j <= k; j++) {
            if ((s[i + j] & 0xC0) != 0x80) return false;
            cp = cp << 6 | (s[i + j] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += k + 1;
    }
    return true;
}
