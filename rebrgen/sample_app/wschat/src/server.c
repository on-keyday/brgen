/* wschat-server: a WebSocket chat server on 127.0.0.1 (poll, one thread).
   GET / gives the page of web/index.html; GET with Upgrade: websocket joins the chat.
   A text message from one client goes to all of them, as "<id>: <text>". */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wsio.h"

#define MAX_CONNS 64
#define MAX_REQUEST 8192
#define CLOSE_WAIT_MS 2000

static size_t max_message = 1 << 20; /* -m: the largest message (and frame payload) */
static size_t max_queue = 8 << 20;   /* bytes waiting to be sent to one client */

enum { ST_HTTP, ST_WS, ST_DONE };

typedef struct {
    int fd;
    int id;
    int state;
    Buf in, out;
    WsReader reader;
    Buf message; /* the fragments of a message so far */
    int message_opcode; /* 0: no message is open */
    bool close_sent, close_received;
    bool close_after_write; /* close the socket when out is sent */
    long long close_deadline;
} Conn;

static Conn* conns[MAX_CONNS];
static int next_id = 1;
static const char* page_path;
static volatile sig_atomic_t stopping;
static bool verbose;

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void on_signal(int sig) {
    (void)sig;
    stopping = 1;
}

static void conn_free(Conn* c) {
    close(c->fd);
    buf_free(&c->in);
    buf_free(&c->out);
    buf_free(&c->message);
    free(c);
}

static void queue_frame(Conn* c, int opcode, const uint8_t* p, size_t n) {
    const char* err;
    if (c->close_sent || c->state != ST_WS) return;
    if (ws_write_frame(&c->out, max_queue, opcode, true, p, n, NULL, &err) != WS_OK) {
        if (verbose) fprintf(stderr, "[%d] dropped: cannot queue a frame: %s\n", c->id, err);
        c->state = ST_DONE; /* a client that does not read */
        return;
    }
    if (opcode == WS_CLOSE) {
        c->close_sent = true;
        c->close_deadline = now_ms() + CLOSE_WAIT_MS;
        if (c->close_received) c->close_after_write = true;
    }
}

static void send_close(Conn* c, uint16_t code, const char* reason) {
    uint8_t p[125];
    size_t n = strlen(reason);
    if (n > sizeof p - 2) n = sizeof p - 2;
    p[0] = (uint8_t)(code >> 8), p[1] = (uint8_t)code;
    memcpy(p + 2, reason, n);
    if (verbose) fprintf(stderr, "[%d] close %u %s\n", c->id, code, reason);
    queue_frame(c, WS_CLOSE, p, n + 2);
    c->close_received = true; /* after an error we do not wait for the reply: close when sent */
    c->close_after_write = true;
}

static void broadcast(const uint8_t* p, size_t n) {
    for (int i = 0; i < MAX_CONNS; i++) {
        if (conns[i] && conns[i]->state == ST_WS && !conns[i]->close_sent) queue_frame(conns[i], WS_TEXT, p, n);
    }
}

static void on_message(Conn* c, int opcode, const uint8_t* p, size_t n) {
    if (opcode == WS_BINARY) {
        send_close(c, 1003, "binary messages are not accepted");
        return;
    }
    if (!ws_utf8_valid(p, n)) {
        send_close(c, 1007, "text is not UTF-8");
        return;
    }
    char head[32];
    int h = snprintf(head, sizeof head, "%d: ", c->id);
    Buf line = {0};
    if (buf_append(&line, head, (size_t)h, max_message + sizeof head) != 0 || buf_append(&line, p, n, max_message + sizeof head) != 0) {
        buf_free(&line);
        send_close(c, 1011, "no memory");
        return;
    }
    broadcast(line.data, line.len);
    buf_free(&line);
}

static bool valid_close_code(unsigned code) {
    if (code >= 3000 && code <= 4999) return true;
    return code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006;
}

static void on_frame(Conn* c, WsFrame* f) {
    if (f->rsv) return send_close(c, 1002, "RSV bits without an extension");
    if (!f->masked) return send_close(c, 1002, "a frame of a client must be masked");
    switch (f->opcode) {
        case WS_PING:
            queue_frame(c, WS_PONG, f->payload, f->len);
            return;
        case WS_PONG:
            return;
        case WS_CLOSE: {
            uint16_t code = 1000;
            if (f->len == 1) return send_close(c, 1002, "a close payload of 1 byte");
            if (f->len >= 2) {
                code = (uint16_t)(f->payload[0] << 8 | f->payload[1]);
                if (!valid_close_code(code)) return send_close(c, 1002, "a wrong close code");
                if (!ws_utf8_valid(f->payload + 2, f->len - 2)) return send_close(c, 1007, "the close reason is not UTF-8");
            }
            c->close_received = true;
            if (!c->close_sent) {
                uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)code};
                queue_frame(c, WS_CLOSE, p, f->len >= 2 ? 2 : 0);
            }
            c->close_after_write = true;
            return;
        }
        case WS_CONTINUATION:
            if (!c->message_opcode) return send_close(c, 1002, "a continuation without a message");
            break;
        default: /* text, binary */
            if (c->message_opcode) return send_close(c, 1002, "a new message before the end of the last");
            c->message_opcode = f->opcode;
            break;
    }
    if (f->fin && c->message.len == 0) { /* not fragmented: no copy */
        int opcode = c->message_opcode;
        c->message_opcode = 0;
        on_message(c, opcode, f->payload, f->len);
        return;
    }
    if (buf_append(&c->message, f->payload, f->len, max_message) != 0) return send_close(c, 1009, "the message is too long");
    if (f->fin) {
        int opcode = c->message_opcode;
        c->message_opcode = 0;
        on_message(c, opcode, c->message.data, c->message.len);
        buf_free(&c->message);
    }
}

static void read_frames(Conn* c) {
    while (c->state == ST_WS && !c->close_received && c->in.len) {
        WsFrame f;
        size_t used = 0;
        const char* err;
        int r = ws_read_frame(&c->reader, c->in.data, c->in.len, max_message, &f, &used, &err);
        if (r == WS_NEED_MORE) return;
        if (r == WS_TOO_BIG) return send_close(c, 1009, "the frame is too long");
        if (r == WS_NO_MEMORY) return send_close(c, 1011, "out of memory");
        if (r != WS_OK) {
            char reason[100];
            snprintf(reason, sizeof reason, "broken frame: %s", err);
            return send_close(c, 1002, reason);
        }
        buf_consume(&c->in, used);
        on_frame(c, &f);
        ws_frame_free(&f);
    }
}

static const char* header_value(const char* req, const char* name, size_t* len) {
    size_t nl = strlen(name);
    for (const char* p = strstr(req, "\r\n"); p && p[2] != '\r'; p = strstr(p + 2, "\r\n")) {
        const char* line = p + 2;
        if (strncasecmp(line, name, nl) == 0 && line[nl] == ':') {
            const char* v = line + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            const char* e = strstr(v, "\r\n");
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            *len = (size_t)(e - v);
            return v;
        }
    }
    return NULL;
}

static bool has_token(const char* v, size_t n, const char* token) {
    size_t tl = strlen(token);
    for (size_t i = 0; i + tl <= n; i++) {
        if (strncasecmp(v + i, token, tl) == 0 && (i == 0 || v[i - 1] == ' ' || v[i - 1] == ',') &&
            (i + tl == n || v[i + tl] == ' ' || v[i + tl] == ',')) return true;
    }
    return false;
}

static void http_reply(Conn* c, const char* status, const char* type, const void* body, size_t n) {
    char head[256];
    int h = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", status, type, n);
    if (buf_append(&c->out, head, (size_t)h, max_queue) != 0 || buf_append(&c->out, body, n, max_queue) != 0) c->state = ST_DONE;
    c->close_after_write = true;
}

static void serve_page(Conn* c) {
    FILE* fp = page_path ? fopen(page_path, "rb") : NULL;
    if (!fp) return http_reply(c, "404 Not Found", "text/plain", "no page\n", 8);
    char body[65536];
    size_t n = fread(body, 1, sizeof body, fp);
    fclose(fp);
    http_reply(c, "200 OK", "text/html; charset=utf-8", body, n);
}

static void read_request(Conn* c) {
    if (buf_append(&c->in, "", 1, MAX_REQUEST + 1) != 0) return http_reply(c, "431 Request Header Fields Too Large", "text/plain", "", 0);
    c->in.len--; /* keeps a 0 after the bytes, for the string functions */
    char* req = (char*)c->in.data;
    /* only the request must have no 0: the frames sent right after it in the same packet may */
    char* end = memmem(req, c->in.len, "\r\n\r\n", 4);
    size_t request_len = end ? (size_t)(end + 4 - req) : c->in.len;
    if (memchr(req, 0, request_len)) return http_reply(c, "400 Bad Request", "text/plain", "", 0);
    if (!end) return;
    end[2] = 0; /* the headers end with the last \r\n */
    if (strncmp(req, "GET ", 4) != 0) return http_reply(c, "405 Method Not Allowed", "text/plain", "", 0);
    size_t ul, cl, kl, vl;
    const char* upgrade = header_value(req, "Upgrade", &ul);
    const char* connection = header_value(req, "Connection", &cl);
    const char* key = header_value(req, "Sec-WebSocket-Key", &kl);
    const char* version = header_value(req, "Sec-WebSocket-Version", &vl);
    if (!upgrade) {
        if (strncmp(req, "GET / ", 6) == 0 || strncmp(req, "GET /index.html ", 16) == 0) return serve_page(c);
        return http_reply(c, "404 Not Found", "text/plain", "not found\n", 10);
    }
    if (!has_token(upgrade, ul, "websocket") || !connection || !has_token(connection, cl, "upgrade") || !key || kl != 24) {
        return http_reply(c, "400 Bad Request", "text/plain", "not a WebSocket handshake\n", 26);
    }
    if (!version || vl != 2 || strncmp(version, "13", 2) != 0) {
        const char r[] = "HTTP/1.1 426 Upgrade Required\r\nSec-WebSocket-Version: 13\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        buf_append(&c->out, r, sizeof r - 1, max_queue);
        c->close_after_write = true;
        return;
    }
    char accept[29];
    ws_accept_key(key, kl, accept);
    char head[256];
    int h = snprintf(head, sizeof head, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
    buf_append(&c->out, head, (size_t)h, max_queue);
    buf_consume(&c->in, request_len); /* frames sent right after the request stay */
    c->state = ST_WS;
    if (verbose) fprintf(stderr, "[%d] joined\n", c->id);
    char hello[64];
    int n = snprintf(hello, sizeof hello, "* %d joined", c->id);
    broadcast((const uint8_t*)hello, (size_t)n);
    read_frames(c);
}

static void on_readable(Conn* c) {
    uint8_t tmp[65536];
    ssize_t n = recv(c->fd, tmp, sizeof tmp, 0);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        if (verbose && c->state == ST_WS && !c->close_received) fprintf(stderr, "[%d] connection lost without a close\n", c->id);
        c->state = ST_DONE;
        return;
    }
    if (n < 0) return;
    if (c->close_received) return; /* nothing more is read after a close */
    size_t limit = c->state == ST_HTTP ? MAX_REQUEST : max_message + 14 + 65536;
    if (buf_append(&c->in, tmp, (size_t)n, limit) != 0) {
        if (c->state == ST_HTTP) return http_reply(c, "431 Request Header Fields Too Large", "text/plain", "", 0);
        return send_close(c, 1009, "too much data");
    }
    if (c->state == ST_HTTP) read_request(c);
    else read_frames(c);
}

static void on_writable(Conn* c) {
    while (c->out.len) {
        ssize_t n = send(c->fd, c->out.data, c->out.len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno != EAGAIN && errno != EINTR) c->state = ST_DONE;
            return;
        }
        buf_consume(&c->out, (size_t)n);
    }
    if (c->close_after_write) c->state = ST_DONE;
}

static void accept_conn(int lfd) {
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < MAX_CONNS; i++) {
        if (!conns[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    Conn* c = calloc(1, sizeof *c);
    if (!c) {
        close(fd);
        return;
    }
    c->fd = fd;
    c->id = next_id++;
    c->state = ST_HTTP;
    conns[slot] = c;
}

static void usage(const char* argv0) {
    fprintf(stderr, "usage: %s [-p port] [-m max_message_bytes] [-w page.html] [-v]\n", argv0);
    exit(2);
}

int main(int argc, char** argv) {
    int port = 8080;
    int opt;
    while ((opt = getopt(argc, argv, "p:m:w:v")) != -1) {
        switch (opt) {
            case 'p': port = atoi(optarg); break;
            case 'm': max_message = strtoull(optarg, NULL, 10); break;
            case 'w': page_path = optarg; break;
            case 'v': verbose = true; break;
            default: usage(argv[0]);
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* only 127.0.0.1 */
    if (bind(lfd, (struct sockaddr*)&addr, sizeof addr) != 0 || listen(lfd, 16) != 0) {
        perror("bind");
        return 1;
    }
    socklen_t al = sizeof addr;
    getsockname(lfd, (struct sockaddr*)&addr, &al);
    printf("listening on 127.0.0.1:%d\n", ntohs(addr.sin_port));
    fflush(stdout);
    fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL) | O_NONBLOCK);

    long long stop_deadline = 0;
    for (;;) {
        if (stopping && !stop_deadline) {
            stop_deadline = now_ms() + CLOSE_WAIT_MS;
            for (int i = 0; i < MAX_CONNS; i++) {
                if (!conns[i]) continue;
                if (conns[i]->state == ST_WS && !conns[i]->close_sent) {
                    uint8_t p[] = {1001 >> 8, 1001 & 0xff, 'b', 'y', 'e'};
                    queue_frame(conns[i], WS_CLOSE, p, sizeof p);
                }
                else if (conns[i]->state == ST_HTTP) conns[i]->state = ST_DONE;
            }
        }
        struct pollfd pfd[MAX_CONNS + 1];
        int idx[MAX_CONNS + 1];
        int n = 0;
        bool any = false;
        long long t = now_ms();
        for (int i = 0; i < MAX_CONNS; i++) {
            Conn* c = conns[i];
            if (!c) continue;
            if (c->close_sent && !c->close_received && t >= c->close_deadline) c->state = ST_DONE; /* no reply to our close */
            if (c->close_after_write && !c->out.len) c->state = ST_DONE;
            if (c->state == ST_DONE) {
                if (verbose) fprintf(stderr, "[%d] closed\n", c->id);
                conn_free(c);
                conns[i] = NULL;
                continue;
            }
            any = true;
            pfd[n].fd = c->fd;
            pfd[n].events = (short)((c->close_received ? 0 : POLLIN) | (c->out.len ? POLLOUT : 0));
            if (c->close_sent && !c->out.len) pfd[n].events |= POLLIN; /* waits for the reply or the end */
            idx[n++] = i;
        }
        if (stopping && (!any || now_ms() >= stop_deadline)) break;
        if (!stopping) {
            pfd[n].fd = lfd;
            pfd[n].events = POLLIN;
            idx[n++] = -1;
        }
        int r = poll(pfd, (nfds_t)n, 200);
        if (r < 0 && errno != EINTR) break;
        for (int k = 0; r > 0 && k < n; k++) {
            if (!pfd[k].revents) continue;
            if (idx[k] < 0) {
                accept_conn(lfd);
                continue;
            }
            Conn* c = conns[idx[k]];
            if (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)) on_readable(c);
            if (c->state != ST_DONE && (pfd[k].revents & POLLOUT)) on_writable(c);
            if (c->state != ST_DONE && c->out.len) on_writable(c); /* a reply made by the read */
        }
    }
    for (int i = 0; i < MAX_CONNS; i++) {
        if (conns[i]) conn_free(conns[i]);
    }
    close(lfd);
    printf("stopped\n");
    return 0;
}
