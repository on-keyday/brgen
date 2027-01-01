/* wschat-client: a CLI of the chat. Each line of stdin is a text message; each message from the
   server is a line of stdout. "/ping" sends a ping. At the end of stdin it closes (1000) and waits
   for the reply of the server.
   -f N sends each message in fragments of N bytes; -s writes the frames one byte at a time. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "wsio.h"

static size_t max_message = 1 << 20;
static size_t fragment = 0;
static bool slow = false;
static bool quiet = false;

static void random_bytes(uint8_t* p, size_t n) {
    FILE* fp = fopen("/dev/urandom", "rb");
    if (!fp || fread(p, 1, n, fp) != n) {
        for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rand();
    }
    if (fp) fclose(fp);
}

static int send_all(int fd, const uint8_t* p, size_t n) {
    size_t step = slow ? 1 : n;
    for (size_t i = 0; i < n;) {
        size_t k = n - i < step ? n - i : step;
        ssize_t w = send(fd, p + i, k, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        i += (size_t)w;
        if (slow) usleep(200);
    }
    return 0;
}

static int send_frame(int fd, int opcode, bool fin, const uint8_t* p, size_t n) {
    Buf out = {0};
    uint8_t key[4];
    random_bytes(key, 4);
    const char* err;
    if (ws_write_frame(&out, max_message + 14, opcode, fin, p, n, key, &err) != WS_OK) {
        fprintf(stderr, "encode: %s\n", err);
        buf_free(&out);
        return -1;
    }
    int r = send_all(fd, out.data, out.len);
    buf_free(&out);
    return r;
}

static int send_message(int fd, const uint8_t* p, size_t n) {
    if (!fragment || n <= fragment) return send_frame(fd, WS_TEXT, true, p, n);
    for (size_t i = 0; i < n; i += fragment) {
        size_t k = n - i < fragment ? n - i : fragment;
        if (send_frame(fd, i == 0 ? WS_TEXT : WS_CONTINUATION, i + k == n, p + i, k) != 0) return -1;
    }
    return 0;
}

static int handshake(int fd, const char* host, int port, Buf* in) {
    uint8_t nonce[16];
    random_bytes(nonce, sizeof nonce);
    char key[25];
    ws_base64(nonce, sizeof nonce, key);
    char req[512];
    int n = snprintf(req, sizeof req,
                     "GET /chat HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
                     host, port, key);
    if (send_all(fd, (const uint8_t*)req, (size_t)n) != 0) return -1;
    for (;;) {
        uint8_t tmp[4096];
        ssize_t r = recv(fd, tmp, sizeof tmp, 0);
        if (r <= 0) {
            fprintf(stderr, "handshake: the server closed\n");
            return -1;
        }
        if (buf_append(in, tmp, (size_t)r, 16384) != 0 || buf_append(in, "", 1, 16384) != 0) {
            fprintf(stderr, "handshake: the reply is too long\n");
            return -1;
        }
        in->len--;
        char* end = strstr((char*)in->data, "\r\n\r\n");
        if (!end) continue;
        size_t head_len = (size_t)(end + 4 - (char*)in->data);
        if (strncmp((char*)in->data, "HTTP/1.1 101", 12) != 0) {
            fprintf(stderr, "handshake: %.*s\n", (int)strcspn((char*)in->data, "\r"), (char*)in->data);
            return -1;
        }
        char want[29];
        ws_accept_key(key, strlen(key), want);
        char* accept = strcasestr((char*)in->data, "\r\nSec-WebSocket-Accept:");
        if (!accept || accept > end) {
            fprintf(stderr, "handshake: no Sec-WebSocket-Accept\n");
            return -1;
        }
        accept += 23;
        while (*accept == ' ') accept++;
        if (strncmp(accept, want, 28) != 0) {
            fprintf(stderr, "handshake: a wrong Sec-WebSocket-Accept\n");
            return -1;
        }
        buf_consume(in, head_len);
        return 0;
    }
}

int main(int argc, char** argv) {
    int port = 8080;
    int opt;
    while ((opt = getopt(argc, argv, "p:f:m:sq")) != -1) {
        switch (opt) {
            case 'p': port = atoi(optarg); break;
            case 'f': fragment = strtoull(optarg, NULL, 10); break;
            case 'm': max_message = strtoull(optarg, NULL, 10); break;
            case 's': slow = true; break;
            case 'q': quiet = true; break;
            default:
                fprintf(stderr, "usage: %s [-p port] [-f fragment_bytes] [-m max_message] [-s] [-q]\n", argv[0]);
                return 2;
        }
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
        perror("connect");
        return 1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    Buf in = {0}, line = {0}, message = {0};
    int status = 1;
    if (handshake(fd, "127.0.0.1", port, &in) != 0) goto done;
    if (!quiet) fprintf(stderr, "connected\n");

    WsReader reader = {0};
    bool stdin_open = true, close_sent = false;
    int message_opcode = 0;
    for (;;) {
        /* the frames already read */
        for (;;) {
            WsFrame f;
            size_t used;
            const char* err;
            int r = ws_read_frame(&reader, in.data, in.len, max_message, &f, &used, &err);
            if (r == WS_NEED_MORE) break;
            if (r != WS_OK) {
                fprintf(stderr, "a broken frame from the server: %s\n", err ? err : "too long");
                goto done;
            }
            buf_consume(&in, used);
            if (f.masked) {
                fprintf(stderr, "a masked frame from the server\n");
                ws_frame_free(&f);
                goto done;
            }
            if (f.opcode == WS_PING) {
                send_frame(fd, WS_PONG, true, f.payload, f.len);
            }
            else if (f.opcode == WS_PONG) {
                if (!quiet) fprintf(stderr, "pong %.*s\n", (int)f.len, (char*)f.payload);
            }
            else if (f.opcode == WS_CLOSE) {
                unsigned code = f.len >= 2 ? (unsigned)(f.payload[0] << 8 | f.payload[1]) : 1005;
                if (!quiet) fprintf(stderr, "closed by the server: %u %.*s\n", code, f.len > 2 ? (int)f.len - 2 : 0, f.len > 2 ? (char*)f.payload + 2 : "");
                if (!close_sent) {
                    uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)code};
                    send_frame(fd, WS_CLOSE, true, p, f.len >= 2 ? 2 : 0);
                }
                ws_frame_free(&f);
                status = close_sent && code == 1000 ? 0 : 3;
                goto done;
            }
            else {
                if (f.opcode != WS_CONTINUATION) message_opcode = f.opcode;
                if (buf_append(&message, f.payload, f.len, max_message) != 0) {
                    fprintf(stderr, "a message too long\n");
                    ws_frame_free(&f);
                    goto done;
                }
                if (f.fin) {
                    if (message_opcode == WS_TEXT) printf("%.*s\n", (int)message.len, (char*)message.data);
                    else printf("(binary, %zu bytes)\n", message.len);
                    fflush(stdout);
                    message.len = 0;
                }
            }
            ws_frame_free(&f);
        }
        struct pollfd pfd[2] = {{fd, POLLIN, 0}, {0, POLLIN, 0}};
        if (poll(pfd, stdin_open ? 2 : 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfd[0].revents) {
            uint8_t tmp[65536];
            ssize_t r = recv(fd, tmp, sizeof tmp, 0);
            if (r <= 0) {
                fprintf(stderr, "the connection ended without a close\n");
                goto done;
            }
            if (buf_append(&in, tmp, (size_t)r, max_message + 65536) != 0) {
                fprintf(stderr, "too much data from the server\n");
                goto done;
            }
        }
        if (stdin_open && pfd[1].revents) {
            uint8_t tmp[65536];
            ssize_t r = read(0, tmp, sizeof tmp);
            if (r <= 0) {
                stdin_open = false;
                uint8_t p[] = {1000 >> 8, 1000 & 0xff};
                if (send_frame(fd, WS_CLOSE, true, p, 2) != 0) goto done;
                close_sent = true;
                continue;
            }
            if (buf_append(&line, tmp, (size_t)r, max_message + 1) != 0) {
                fprintf(stderr, "a line too long\n");
                goto done;
            }
            uint8_t* nl;
            while ((nl = memchr(line.data, '\n', line.len))) {
                size_t n = (size_t)(nl - line.data);
                if (n == 5 && memcmp(line.data, "/ping", 5) == 0) send_frame(fd, WS_PING, true, (const uint8_t*)"hi", 2);
                else if (send_message(fd, line.data, n) != 0) goto done;
                buf_consume(&line, n + 1);
            }
        }
    }
done:
    close(fd);
    buf_free(&in);
    buf_free(&line);
    buf_free(&message);
    return status;
}
