#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

// Darwin ships ICU's stable, unversioned C ABI without the public headers.
#ifdef __APPLE__
typedef uint16_t UChar;
typedef int32_t UErrorCode;
typedef struct UStringPrepProfile UStringPrepProfile;
typedef struct UParseError UParseError;
enum {
    U_ZERO_ERROR = 0, U_INVALID_CHAR_FOUND = 10, U_BUFFER_OVERFLOW_ERROR = 15,
    USPREP_RFC4013_SASLPREP = 10, USPREP_DEFAULT = 0,
    U_STRINGPREP_PROHIBITED_ERROR = 0x10400,
    U_STRINGPREP_UNASSIGNED_ERROR, U_STRINGPREP_CHECK_BIDI_ERROR,
};
extern UStringPrepProfile *usprep_openByType(int32_t, UErrorCode *);
extern void usprep_close(UStringPrepProfile *);
extern int32_t usprep_prepare(const UStringPrepProfile *, const UChar *, int32_t,
                             UChar *, int32_t, int32_t, UParseError *, UErrorCode *);
extern UChar *u_strFromUTF8(UChar *, int32_t, int32_t *, const char *, int32_t, UErrorCode *);
extern char *u_strToUTF8(char *, int32_t, int32_t *, const UChar *, int32_t, UErrorCode *);
#else
#include <unicode/usprep.h>
#include <unicode/ustring.h>
#endif

enum { PG_PASSWORD_LIMIT = 1024, PG_SALT_LIMIT = 1024, PG_ITERATION_LIMIT = 1000000 };

typedef enum { PG_TLS_CONNECT, PG_TLS_READ, PG_TLS_WRITE } PgTlsOp;

// OpenSSL's socket BIO can raise SIGPIPE. Block it only around calls into
// OpenSSL, never while the actor is parked on the poller.
static int tls_call(SSL *ssl, PgTlsOp op, void *data, int len, int *ssl_err) {
#if !defined(SO_NOSIGPIPE)
    sigset_t mask, old, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &mask, &old) != 0) {
        *ssl_err = SSL_ERROR_SYSCALL;
        return -1;
    }
    bool drain = sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE);
#endif
    ERR_clear_error();
    int rc = op == PG_TLS_CONNECT ? SSL_connect(ssl)
           : op == PG_TLS_READ ? SSL_read(ssl, data, len)
           : SSL_write(ssl, data, len);
    *ssl_err = rc > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl, rc);
#if !defined(SO_NOSIGPIPE)
    if (drain) {
        struct timespec now = {0};
        while (sigtimedwait(&mask, NULL, &now) < 0 && errno == EINTR) {}
    }
    (void)pthread_sigmask(SIG_SETMASK, &old, NULL);
#endif
    return rc;
}

static ssize_t tls_io(RtNetSlot *slot, SSL *ssl, PgTlsOp op, void *data, size_t len,
                      int64_t deadline) {
    while (!slot->closing) {
        if (rt_netpoll_now_ms() >= deadline && deadline >= 0) return -2;
        int err;
        int rc = tls_call(ssl, op, data, (int)len, &err);
        if (rc > 0) return rc;
        if (err == SSL_ERROR_ZERO_RETURN && op == PG_TLS_READ) return 0;
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return -1;
        int ready = rt_netpoll_wait(slot, err == SSL_ERROR_WANT_READ ? RT_NET_READ : RT_NET_WRITE,
                                    deadline);
        if (ready <= 0) return ready == 0 ? -2 : -1;
    }
    return -1;
}

static ssize_t tls_read(RtNetSlot *slot, uint8_t *data, size_t len, int64_t deadline) {
    return tls_io(slot, slot->transport, PG_TLS_READ, data, len, deadline);
}

static bool tls_write(RtNetSlot *slot, const uint8_t *data, size_t len, int64_t deadline) {
    size_t sent = 0;
    while (sent < len) {
        size_t left = len - sent;
        size_t chunk = left > INT_MAX ? INT_MAX : left;
        ssize_t n = tls_io(slot, slot->transport, PG_TLS_WRITE, (void *)(data + sent), chunk, deadline);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static void tls_free(void *ssl) { SSL_free(ssl); }

typedef struct PgTlsUpgrade {
    RtNetOp read;
    RtNetOp write;
    SSL *ssl;
} PgTlsUpgrade;

static void upgrade_cleanup(void *data) {
    PgTlsUpgrade *job = data;
    SSL_free(job->ssl);
    rt_netpoll_unlock(&job->write);
    net_op_release(&job->read);
    free(job);
}

static SSL *tls_client(const char *host, const char *ca, int fd) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    bool ok = SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) == 1;
    if (ok) ok = ca ? SSL_CTX_load_verify_locations(ctx, ca, NULL) == 1
                    : SSL_CTX_set_default_verify_paths(ctx) == 1;
    SSL *ssl = ok ? SSL_new(ctx) : NULL;
    SSL_CTX_free(ctx);
    if (!ssl) return NULL;

    unsigned char addr[16];
    if (inet_pton(AF_INET, host, addr) == 1 || inet_pton(AF_INET6, host, addr) == 1) {
        ok = X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host) == 1;
    } else {
        X509_VERIFY_PARAM *verify = SSL_get0_param(ssl);
        X509_VERIFY_PARAM_set_hostflags(verify, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ok = SSL_set_tlsext_host_name(ssl, host) == 1 &&
             X509_VERIFY_PARAM_set1_host(verify, host, 0) == 1;
    }
    if (ok && SSL_set_fd(ssl, fd) == 1) return ssl;
    SSL_free(ssl);
    return NULL;
}

V std_pg_tls_upgrade(int n, V *args) {
    if (n != 4 || args[0].kind != V_INT || args[1].kind != V_STRING ||
        args[3].kind != V_INT || !rt_c_string(args[1]))
        return rt_err(vs("invalid PostgreSQL TLS arguments"));

    V ca = is_tag(args[2], "Some") ? at(args[2], 0) : VUNIT;
    if (ca.kind != V_UNIT && (ca.kind != V_STRING || !rt_c_string(ca)))
        return rt_err(vs("invalid PostgreSQL TLS CA file"));
    RtNetSlot *slot = net_acquire(args[0].i);
    if (!slot || !slot->owner) {
        net_release(slot);
        return rt_err(vs("invalid PostgreSQL socket"));
    }
    PgTlsUpgrade *job = calloc(1, sizeof(*job));
    if (!job) {
        net_release(slot);
        return rt_err(vs("out of memory"));
    }
    job->read.slot = job->write.slot = slot;
    rt_hold(upgrade_cleanup, job);
    const char *err = "PostgreSQL TLS upgrade requires an unbuffered socket";
    int64_t deadline = net_make_deadline(args[3].i);
    if (rt_netpoll_lock(&job->read, RT_NET_READ, deadline) == 1 &&
        rt_netpoll_lock(&job->write, RT_NET_WRITE, deadline) == 1 &&
        !slot->rlen && !slot->read_transport) {
        job->ssl = tls_client(str(args[1]), ca.kind == V_UNIT ? NULL : str(ca), slot->fd);
        if (!job->ssl) {
            err = "could not configure PostgreSQL TLS";
        } else {
            ssize_t rc = tls_io(slot, job->ssl, PG_TLS_CONNECT, NULL, 0, deadline);
            if (rc > 0) {
                slot->read_transport = tls_read;
                slot->write_transport = tls_write;
                slot->free_transport = tls_free;
                slot->transport = job->ssl;
                job->ssl = NULL;
                err = NULL;
            } else {
                err = rc == -2 ? "PostgreSQL TLS timed out"
                               : "PostgreSQL TLS handshake or certificate verification failed";
            }
        }
    }
    rt_release();
    return err ? rt_err(vs(err)) : rt_ok(VUNIT);
}

typedef struct PgPbkdf {
    char password[PG_PASSWORD_LIMIT];
    unsigned char salt[PG_SALT_LIMIT];
    unsigned char key[32];
    int password_len;
    int salt_len;
    int iterations;
    bool ok;
} PgPbkdf;

static void pbkdf_cleanup(void *data) {
    PgPbkdf *job = data;
    OPENSSL_cleanse(job, sizeof(*job));
    free(job);
}

static void derive(PgPbkdf *job, const char *password, int length) {
    job->ok = PKCS5_PBKDF2_HMAC(password, length, job->salt, job->salt_len,
                               job->iterations, EVP_sha256(), sizeof(job->key), job->key) == 1;
}

static bool ascii_password(const PgPbkdf *job) {
    for (int i = 0; i < job->password_len; i++)
        if ((unsigned char)job->password[i] >= 0x80) return false;
    return true;
}

// PostgreSQL uses the original password if Unicode is invalid or the
// SASLprep profile rejects it. Otherwise PBKDF2 uses the UTF-8 prepared form.
static void pbkdf_worker(void *data) {
    PgPbkdf *job = data;
    if (ascii_password(job)) {
        derive(job, job->password, job->password_len);
        return;
    }
    UChar input[PG_PASSWORD_LIMIT];
    UErrorCode status = U_ZERO_ERROR;
    int32_t length = 0;
    u_strFromUTF8(input, PG_PASSWORD_LIMIT, &length, job->password, job->password_len, &status);
    if (status == U_INVALID_CHAR_FOUND) derive(job, job->password, job->password_len);
    if (status > U_ZERO_ERROR) {
        OPENSSL_cleanse(input, sizeof(input));
        return;
    }
    status = U_ZERO_ERROR;
    UStringPrepProfile *profile = usprep_openByType(USPREP_RFC4013_SASLPREP, &status);
    if (status > U_ZERO_ERROR || !profile) {
        OPENSSL_cleanse(input, sizeof(input));
        return;
    }
    int32_t count = usprep_prepare(profile, input, length, NULL, 0, USPREP_DEFAULT, NULL, &status);
    if (status == U_STRINGPREP_PROHIBITED_ERROR || status == U_STRINGPREP_UNASSIGNED_ERROR ||
        status == U_STRINGPREP_CHECK_BIDI_ERROR)
        derive(job, job->password, job->password_len);
    if ((status <= U_ZERO_ERROR || status == U_BUFFER_OVERFLOW_ERROR) && count >= 0) {
        UChar *prepared = calloc((size_t)count + 1, sizeof(*prepared));
        if (prepared) {
            status = U_ZERO_ERROR;
            usprep_prepare(profile, input, length, prepared, count + 1, USPREP_DEFAULT, NULL, &status);
            if (status <= U_ZERO_ERROR) {
                // A UTF-16 code unit needs at most three UTF-8 bytes.
                size_t capacity = (size_t)count * 3 + 1;
                char *password = malloc(capacity);
                if (password) {
                    u_strToUTF8(password, (int32_t)capacity, &length, prepared, count, &status);
                    if (status <= U_ZERO_ERROR) derive(job, password, length);
                    OPENSSL_cleanse(password, capacity);
                    free(password);
                }
            }
            OPENSSL_cleanse(prepared, ((size_t)count + 1) * sizeof(*prepared));
            free(prepared);
        }
    }
    usprep_close(profile);
    OPENSSL_cleanse(input, sizeof(input));
}

V std_pg_pbkdf2(int n, V *args) {
    if (n != 3 || args[0].kind != V_STRING || args[1].kind != V_BYTES || args[2].kind != V_INT ||
        size(args[0]) > PG_PASSWORD_LIMIT || size(args[1]) > PG_SALT_LIMIT ||
        !size(args[1]) || args[2].i < 1 || args[2].i > PG_ITERATION_LIMIT)
        return rt_err(vs("invalid PostgreSQL SCRAM derivation parameters"));
    PgPbkdf *job = calloc(1, sizeof(*job));
    if (!job) return rt_err(vs("out of memory"));
    job->password_len = size(args[0]);
    job->salt_len = size(args[1]);
    job->iterations = (int)args[2].i;
    memcpy(job->password, str(args[0]), (size_t)job->password_len);
    memcpy(job->salt, v_bytes_ptr(args[1]), (size_t)job->salt_len);
    if (!rt_dirty_submit_owned(pbkdf_worker, pbkdf_cleanup, job))
        return rt_err(vs("dirty pool overloaded"));
    V result = job->ok ? rt_ok(v_bytes(job->key, sizeof(job->key)))
                       : rt_err(vs("PostgreSQL SCRAM key derivation failed"));
    rt_release();
    return result;
}

// A pool worker is parametric in its reply payload. Instar erases that type at
// runtime, and the worker passes each callback result straight to its reply.
V std_pg_worker_pid(int n, V *args) {
    return n == 1 ? args[0] : VUNIT;
}
