/* Driver of the cross language test for ebm2c. See ../README.md for the protocol.
   run.py writes main.c: it includes the generated header, then this file, then a
   dump function for each struct and cross_find(), which gives the run function of a format.
   C has no exceptions: a failed decode or encode is a return value and comes from a check,
   so a crash is only what kills the process (a signal or an AddressSanitizer report). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char cross_error[512];

static void cross_set_last_error(const char* msg) {
    snprintf(cross_error, sizeof(cross_error), "%s", msg);
}

#ifdef EBM_ALLOCATE
static void* cross_allocate(struct DecoderInput* self, size_t size) {
    (void)self;
    return malloc(size);
}
#endif

#ifdef EBM_DEALLOCATE
static void cross_deallocate(FreeFunctionInput* self, void* ptr) {
    (void)self;
    free(ptr);
}
#endif

#ifdef EBM_DEFINE_VECTOR_TYPES
static int cross_append(struct DecoderInput* self, VECTOR_OF(void)* vector, const void* elem, size_t elem_size, const char* type) {
    (void)self;
    (void)type;
    if (vector->size >= vector->capacity) {
        size_t capacity = vector->capacity == 0 ? 4 : vector->capacity * 2;
        void* data = realloc(vector->data, capacity * elem_size);
        if (!data) {
            return -1;
        }
        vector->data = data;
        vector->capacity = capacity;
    }
    memcpy((char*)vector->data + vector->size * elem_size, elem, elem_size);
    vector->size++;
    return 0;
}

/* the input that is being decoded */
static const uint8_t* cross_data;
static size_t cross_size;

static void cross_free(FreeFunctionInput* self, VECTOR_OF(void)* vector, size_t elem_size) {
    (void)self;
    if (elem_size == 1 && (uintptr_t)vector->data >= (uintptr_t)cross_data &&
        (uintptr_t)vector->data <= (uintptr_t)cross_data + cross_size) {
        return; /* a vector of bytes that was read at once points into the input */
    }
    /* the vector is left as it is: a free callback of a user need not clear it, so a
       vector that the generated code frees twice has to be a double free here too */
    free(vector->data);
}
#endif

/* ---------------------------------------------------------------- JSON */

static char* cross_out;
static size_t cross_len, cross_cap;

static void cross_raw(const char* s, size_t n) {
    if (cross_len + n + 1 > cross_cap) {
        size_t cap = cross_cap ? cross_cap : 4096;
        while (cap < cross_len + n + 1) {
            cap *= 2;
        }
        cross_out = (char*)realloc(cross_out, cap);
        if (!cross_out) {
            abort();
        }
        cross_cap = cap;
    }
    memcpy(cross_out + cross_len, s, n);
    cross_len += n;
    cross_out[cross_len] = 0;
}

static void cross_text(const char* s) {
    cross_raw(s, strlen(s));
}

/* a comma unless the value is the first of an object or an array, or follows a key */
static void cross_sep(void) {
    if (cross_len > 0 && !strchr("{[:", cross_out[cross_len - 1])) {
        cross_raw(",", 1);
    }
}

static void cross_quote(const char* s) {
    cross_raw("\"", 1);
    for (; *s; s++) {
        char b[8];
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            b[0] = '\\';
            b[1] = (char)c;
            cross_raw(b, 2);
        }
        else if (c < 0x20) {
            snprintf(b, sizeof(b), "\\u%04x", c);
            cross_text(b);
        }
        else {
            cross_raw((const char*)&c, 1);
        }
    }
    cross_raw("\"", 1);
}

static void cross_key(const char* name) {
    cross_sep();
    cross_quote(name);
    cross_raw(":", 1);
}

static void cross_open(const char* c) {
    cross_sep();
    cross_text(c);
}

static void cross_close(const char* c) {
    cross_text(c);
}

static void cross_u64(unsigned long long v) {
    char b[32];
    cross_sep();
    snprintf(b, sizeof(b), "%llu", v);
    cross_text(b);
}

static void cross_i64(long long v) {
    char b[32];
    cross_sep();
    snprintf(b, sizeof(b), "%lld", v);
    cross_text(b);
}

static void cross_f64(double v) {
    char b[32];
    uint64_t bits;
    cross_sep();
    if (v != v) {
        cross_text("\"f:nan\"");
        return;
    }
    memcpy(&bits, &v, sizeof(bits));
    snprintf(b, sizeof(b), "\"f:%016" PRIx64 "\"", bits);
    cross_text(b);
}

/* an integer, an enum or a float */
#define CROSS_SCALAR(x) _Generic((x), float: cross_f64, double: cross_f64, signed char: cross_i64, short: cross_i64, int: cross_i64, \
                                 long: cross_i64, long long: cross_i64, default: cross_u64)(x)

/* ---------------------------------------------------------------- run */

typedef void (*CrossRun)(const uint8_t* data, size_t size);

static void cross_input(DecoderInput* in, const uint8_t* data, size_t size) {
    memset(in, 0, sizeof(*in));
    in->data = data;
    in->data_end = data + size;
    in->set_last_error = cross_set_last_error;
#ifdef EBM_ALLOCATE
    in->allocate = cross_allocate;
#endif
#ifdef EBM_DEFINE_VECTOR_TYPES
    in->append = cross_append;
#endif
}

static void cross_free_input(FreeFunctionInput* f) {
    memset(f, 0, sizeof(*f));
#ifdef EBM_DEFINE_VECTOR_TYPES
    f->free = cross_free;
#endif
#ifdef EBM_DEALLOCATE
    f->deallocate = cross_deallocate;
#endif
}

static void cross_error_text(const char* where, int code) {
    char b[600];
    snprintf(b, sizeof(b), "%s (%d)", cross_error[0] ? cross_error : "no message", code);
    cross_key("s");
    cross_quote(where);
    cross_key("e");
    cross_quote(b);
}

/* T_decode, T_encode, T_free and the dump of T, for one format T */
#if defined(EBM_DEFINE_VECTOR_TYPES) || defined(EBM_DEALLOCATE)
#define CROSS_FREE(T, obj, f) T##_free(obj, f)
#else
#define CROSS_FREE(T, obj, f) ((void)(f))
#endif
#ifdef EBM_DECODER_FREE_INPUT
#define CROSS_SET_FREE_INPUT(in, f) ((in)->free_input = (f))
#else
#define CROSS_SET_FREE_INPUT(in, f) ((void)(f))
#endif

#ifdef EBM_DEFINE_VECTOR_TYPES
#define CROSS_SET_DATA(d, n) (cross_data = (d), cross_size = (n))
#else
#define CROSS_SET_DATA(d, n) ((void)0)
#endif

#define CROSS_DEFINE_RUN(T)                                                     \
    static void cross_run_##T(const uint8_t* data, size_t size) {               \
        static uint8_t buffer[1 << 20];                                         \
        DecoderInput in;                                                        \
        EncoderInput out;                                                       \
        FreeFunctionInput f;                                                    \
        static T obj; /* --reuse: one object for all inputs of a format */      \
        int res;                                                                \
        char b[32];                                                             \
        if (!getenv("EBM_CROSS_REUSE")) {                                       \
            memset(&obj, 0, sizeof(obj));                                       \
        }                                                                       \
        cross_input(&in, data, size);                                           \
        cross_free_input(&f);                                                   \
        CROSS_SET_FREE_INPUT(&in, &f);                                          \
        CROSS_SET_DATA(data, size);                                             \
        cross_error[0] = 0;                                                     \
        res = T##_decode(&obj, &in);                                            \
        if (res != 0) {                                                         \
            cross_text("{");                                                    \
            cross_error_text("decode", res);                                    \
            CROSS_FREE(T, &obj, &f);                                            \
            return;                                                             \
        }                                                                       \
        cross_text("{");                                                        \
        cross_key("n");                                                         \
        cross_u64(in.offset);                                                   \
        cross_key("v");                                                         \
        cross_open("{");                                                        \
        cross_dump_##T(&obj);                                                   \
        cross_close("}");                                                       \
        memset(&out, 0, sizeof(out));                                           \
        out.data = buffer;                                                      \
        out.data_end = buffer + sizeof(buffer);                                 \
        out.set_last_error = cross_set_last_error;                              \
        cross_error[0] = 0;                                                     \
        res = T##_encode(&obj, &out);                                           \
        if (res != 0) {                                                         \
            cross_error_text("encode", res);                                    \
        }                                                                       \
        else {                                                                  \
            cross_key("s");                                                     \
            cross_quote("ok");                                                  \
            cross_key("o");                                                     \
            cross_text("\"");                                                  \
            for (size_t k = 0; k < out.offset; k++) {                           \
                snprintf(b, sizeof(b), "%02x", buffer[k]);                      \
                cross_text(b);                                                  \
            }                                                                   \
            cross_text("\"");                                                   \
        }                                                                       \
        CROSS_FREE(T, &obj, &f);                                                \
    }

static CrossRun cross_find(const char* name);

static int cross_hex(int c) {
    return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

int main(int argc, char** argv) {
    FILE* fp;
    char* line = NULL;
    size_t line_cap = 0;
    long start, i = 0;
    if (argc < 3) {
        return 2;
    }
    fp = fopen(argv[1], "rb");
    if (!fp) {
        return 2;
    }
    start = strtol(argv[2], NULL, 10);
    while (getline(&line, &line_cap, fp) > 0) {
        if (i >= start) {
            char* tab = strchr(line, '\t');
            char* hex;
            size_t n = 0;
            uint8_t* data;
            *tab = 0;
            hex = tab + 1;
            while (hex[n] && hex[n] != '\n') {
                n++;
            }
            /* a separate allocation for each case, so that AddressSanitizer sees a read past the end */
            data = (uint8_t*)malloc(n / 2 ? n / 2 : 1);
            for (size_t k = 0; k < n / 2; k++) {
                data[k] = (uint8_t)(cross_hex(hex[2 * k]) * 16 + cross_hex(hex[2 * k + 1]));
            }
            cross_len = 0;
            cross_find(line)(data, n / 2);
            cross_key("i");
            cross_i64(i);
            cross_text("}\n");
            fwrite(cross_out, 1, cross_len, stdout);
            fflush(stdout);
            free(data);
        }
        i++;
    }
    free(line);
    free(cross_out);
    fclose(fp);
    return 0;
}
