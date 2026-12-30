// Password jobs are admitted before copying inputs and wiped on every exit.
#include "rt_internal.h"
#include "rt_crypto_internal.h"
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PASSWORD_BYTES = 1024, PASSWORD_JOBS = 2 };
static _Atomic unsigned password_jobs;

typedef struct PasswordJob {
    char password[PASSWORD_BYTES];
    char hash[crypto_pwhash_STRBYTES];
    size_t len;
    bool verify, ok;
} PasswordJob;

static void password_cleanup(void *ud) {
    sodium_memzero(ud, sizeof(PasswordJob));
    free(ud);
    atomic_fetch_sub_explicit(&password_jobs, 1, memory_order_relaxed);
}

static void password_run(void *ud) {
    PasswordJob *j = ud;
    if (j->verify)
        j->ok = crypto_pwhash_str_verify(j->hash, j->password, j->len) == 0;
    else
        j->ok = crypto_pwhash_str_alg(j->hash, j->password, j->len,
                                      crypto_pwhash_OPSLIMIT_INTERACTIVE,
                                      crypto_pwhash_MEMLIMIT_INTERACTIVE,
                                      crypto_pwhash_ALG_ARGON2ID13) == 0;
}

static bool password_hash_bounded(V hash) {
    // The encoded parameters control verification's work. Accept the profile
    // we issue, including single-lane parallelism, before calling libsodium.
    char prefix[96];
    int len = snprintf(prefix, sizeof(prefix), "$argon2id$v=19$m=%zu,t=%llu,p=1$",
                       (size_t)crypto_pwhash_MEMLIMIT_INTERACTIVE / 1024,
                       (unsigned long long)crypto_pwhash_OPSLIMIT_INTERACTIVE);
    size_t n = (size_t)size(hash);
    return len > 0 && (size_t)len < sizeof(prefix) && n == (size_t)len + 22 + 1 + 43 &&
           n < crypto_pwhash_STRBYTES && memcmp(str(hash), prefix, (size_t)len) == 0 &&
           memchr(str(hash), '\0', n) == NULL && str(hash)[len + 22] == '$';
}

static V password_op(V password, const V *hash) {
    if (password.kind != V_STRING || size(password) > PASSWORD_BYTES)
        return rt_err(vs("password exceeds 1024 bytes"));
    if (hash && (hash->kind != V_STRING || !password_hash_bounded(*hash)))
        return rt_err(vs("unsupported Argon2id password hash"));
    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));

    unsigned active = atomic_load_explicit(&password_jobs, memory_order_relaxed);
    do {
        if (active >= PASSWORD_JOBS) return rt_err(vs("password hashing busy"));
    } while (!atomic_compare_exchange_weak_explicit(&password_jobs, &active, active + 1,
                                                    memory_order_relaxed, memory_order_relaxed));
    PasswordJob *j = calloc(1, sizeof(*j));
    if (!j) {
        atomic_fetch_sub_explicit(&password_jobs, 1, memory_order_relaxed);
        return rt_err(vs("out of memory"));
    }
    j->len = size(password);
    memcpy(j->password, str(password), j->len);
    j->verify = hash != NULL;
    if (hash) memcpy(j->hash, str(*hash), (size_t)size(*hash));
    if (!rt_dirty_submit_owned(password_run, password_cleanup, j))
        return rt_err(vs("dirty pool overloaded"));
    V result = hash ? rt_ok(vb(j->ok)) : j->ok ? rt_ok(vs(j->hash)) : rt_err(vs("password hashing failed"));
    rt_release();
    return result;
}

V instar_crypto_hash_password(int n, V *args) {
    return n == 1 ? password_op(args[0], NULL) : rt_err(vs("expected password"));
}

V instar_crypto_verify_password(int n, V *args) {
    return n == 2 ? password_op(args[1], args) : rt_err(vs("expected hash and password"));
}
