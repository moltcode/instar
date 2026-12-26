#include "rt_internal.h"
#include "rt_net_buffer.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct {
    NetBuf output;
    const char *error;
    bool encode;
    bool gzip;
    size_t len;
    uint8_t input[];
} CompressJob;

static void compress_free(void *data) {
    CompressJob *job = data;
    nb_free(&job->output);
    free(job);
}

static void compress_work(void *data) {
    CompressJob *job = data;
    int window = job->gzip ? MAX_WBITS + 16 : -MAX_WBITS;
    z_stream z = {0};
    int status = job->encode
        ? deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window, 8, Z_DEFAULT_STRATEGY)
        : inflateInit2(&z, window);
    if (status != Z_OK) {
        job->error = "cannot initialize zlib";
        return;
    }

    z.next_in = job->input;
    z.avail_in = (uInt)job->len;
    uint8_t chunk[8192];
    for (;;) {
        size_t remaining = job->output.limit - job->output.len;
        uInt capacity = remaining < sizeof(chunk) ? (uInt)remaining + 1 : sizeof(chunk);
        z.next_out = chunk;
        z.avail_out = capacity;
        status = job->encode ? deflate(&z, Z_FINISH) : inflate(&z, Z_NO_FLUSH);
        size_t produced = capacity - z.avail_out;
        if (produced > remaining) {
            job->error = "compression output limit exceeded";
            break;
        }
        if (!nb_append(&job->output, chunk, produced)) {
            job->error = "out of memory";
            break;
        }
        if (status == Z_STREAM_END) {
            if (!z.avail_in) break;
            // RFC 1952 allows concatenated members. The byte budget spans all members.
            if (job->gzip && !job->encode && inflateReset(&z) == Z_OK) continue;
            job->error = "trailing compressed data";
            break;
        }
        if (status != Z_OK) {
            job->error = job->encode ? "zlib compression failed" : "invalid or truncated compressed stream";
            break;
        }
    }
    if (job->encode) deflateEnd(&z); else inflateEnd(&z);
}

static V compress_run(V input, bool encode, bool gzip, int64_t limit) {
    if (limit < 0 || limit > INT_MAX - 1) return rt_err(vs("invalid output limit"));
    size_t len = v_bytes_len(input);
    CompressJob *job = malloc(sizeof(*job) + len);
    if (!job) return rt_err(vs("out of memory"));
    nb_init(&job->output, (size_t)limit);
    job->error = NULL;
    job->encode = encode;
    job->gzip = gzip;
    job->len = len;
    memcpy(job->input, v_bytes_ptr(input), len);
    if (!rt_dirty_submit_owned(compress_work, compress_free, job)) return rt_err(vs("dirty pool overloaded"));
    V result = job->error ? rt_err(vs(job->error)) : rt_ok(v_bytes(job->output.data, job->output.len));
    rt_release();
    return result;
}

V instar_compress_gzip(int n, V *args) {
    (void)n;
    return compress_run(args[0], true, true, INT_MAX - 1);
}

V instar_compress_gunzip(int n, V *args) {
    (void)n;
    return compress_run(args[0], false, true, args[1].i);
}

V instar_compress_deflate(int n, V *args) {
    (void)n;
    return compress_run(args[0], true, false, INT_MAX - 1);
}

V instar_compress_inflate(int n, V *args) {
    (void)n;
    return compress_run(args[0], false, false, args[1].i);
}
