/* wschat: the WebSocket frames, over the C code generated from example/websocket.bgn */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A growable byte buffer. Every buffer of a connection has a limit, so that one peer cannot take all the memory. */
typedef struct {
    uint8_t* data;
    size_t len;
    size_t cap;
} Buf;

int buf_reserve(Buf* b, size_t extra, size_t limit); /* room for extra more bytes; 0, or -1 over the limit or without memory */
int buf_append(Buf* b, const void* p, size_t n, size_t limit);
void buf_consume(Buf* b, size_t n); /* drops n bytes from the front */
void buf_free(Buf* b);

enum {
    WS_OK = 0,
    WS_NEED_MORE = 1, /* the frame is not complete yet */
    WS_ERROR = -1,    /* a broken frame (close 1002) */
    WS_TOO_BIG = -2,  /* the payload is longer than the limit (close 1009) */
    WS_NO_MEMORY = -3,
};

enum {
    WS_CONTINUATION = 0x0,
    WS_TEXT = 0x1,
    WS_BINARY = 0x2,
    WS_CLOSE = 0x8,
    WS_PING = 0x9,
    WS_PONG = 0xA,
};

typedef struct {
    int opcode;
    bool fin;
    bool masked;
    bool rsv; /* one of RSV1..3 is set */
    uint8_t* payload; /* unmasked; malloc'ed, the caller frees it with ws_frame_free */
    size_t len;
} WsFrame;

/* State kept between the calls of ws_read_frame on one stream */
typedef struct {
    size_t need; /* the bytes the last call needed: no decode is tried before there are this many */
} WsReader;

/* Reads one frame from the front of in[0..len). WS_OK: *frame is set and *used is the number of bytes it took.
   *err is a message for an error. */
int ws_read_frame(WsReader* r, const uint8_t* in, size_t len, size_t max_payload, WsFrame* frame, size_t* used, const char** err);
void ws_frame_free(WsFrame* frame);

/* Appends a frame to out. mask_key NULL: not masked (a server); else the 4 bytes of the key (a client). */
int ws_write_frame(Buf* out, size_t limit, int opcode, bool fin, const uint8_t* payload, size_t len, const uint8_t* mask_key, const char** err);

/* the value of Sec-WebSocket-Accept for a Sec-WebSocket-Key (RFC 6455 4.2.2): base64(SHA-1(key + GUID)) */
void ws_accept_key(const char* key, size_t key_len, char out[29]);
void ws_base64(const uint8_t* in, size_t n, char* out); /* out has 4 * ((n + 2) / 3) + 1 bytes */
void ws_sha1(const uint8_t* data, size_t n, uint8_t out[20]);
bool ws_utf8_valid(const uint8_t* s, size_t n);
