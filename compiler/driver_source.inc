// Source collection and snapshots share the origin table used by diagnostics.
// One module per input. Keep original file positions for errors.
enum { MAX_FILES = 4096 };
static struct Origin {
    char *file;
    int line, offset;
    dev_t device;
    ino_t inode;
} files[MAX_FILES];
static int file_count;
static off_t source_bytes;
_Noreturn void lm_error(const char *code, const char *msg, int line, int col, int start, int end) {
    for (int i = file_count - 1; i >= 0; i--)
        if (line > files[i].line) {
            lm_path = files[i].file;
            line -= files[i].line;
            start -= files[i].offset;
            end -= files[i].offset;
            break;
        }
    lm_diagnostic(lm_path, lm_json, code, msg, line, col, start, end);
    lm_cleanup();
    exit(1);
}

static void cleanup(void) {
    if (*tmp)
        unlink(tmp);
    for (int i = 0; i < file_count; i++)
        free(files[i].file);
    tmp[0] = 0;
    file_count = 0;
    source_bytes = 0;
}

static int by_name(const void *a, const void *b) {
    return strcmp(((const struct Origin *)a)->file, ((const struct Origin *)b)->file);
}
static void add_file(const char *path) {
    if (file_count == MAX_FILES) die("more than 4096 source files");
    struct stat st;
    if (stat(path, &st)) ioerr(path);
    if (!S_ISREG(st.st_mode)) die("expected regular source file");
    if (st.st_size > 33554432) die("program exceeds 32 MiB");
    // Different import paths may refer to the same source in a diamond.
    for (int i = 0; i < file_count; i++)
        if (files[i].device == st.st_dev && files[i].inode == st.st_ino) return;
    source_bytes += st.st_size;
    if (source_bytes > 33554432) die("program exceeds 32 MiB");
    char *name = strdup(path);
    if (!name) ioerr("strdup");
    files[file_count++] = (struct Origin){.file=name, .device=st.st_dev, .inode=st.st_ino};
}
static bool collect(const char *directory) {
    bool present = false;
    DIR *dir = opendir(directory);
    if (!dir) {
        if (errno == ENOENT || errno == ENOTDIR)
            return false;
        ioerr(directory);
    }
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno)
                ioerr(directory);
            break;
        }
        if (e->d_name[0] == '.' || !ends(e->d_name, ".ins"))
            continue;
        char p[PATH_MAX];
        path(p, directory, e->d_name);
        struct stat st;
        if (stat(p, &st))
            ioerr(p);
        if (!S_ISREG(st.st_mode))
            continue;
        present = true;
        add_file(p);
    }
    closedir(dir);
    return present;
}
#include "workspace.h"

// Check, emit and build never replace a cached program's input snapshot.
static FILE *scratch(void) {
    char name[PATH_MAX];
    path(name, root, "bin/input.XXXXXX");
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name))
        ioerr(name);
    return fdopen(fd, "w+b");
}
static FILE *snapshot(const char *src, const char *dest) {
    if (!dest && !file_count)
        return NULL;
    FILE *out = dest ? fopen(dest, "w+b") : scratch();
    if (!out)
        ioerr(src);
    int lines = 0;
    size_t total = 0;
    for (int i = 0; i < (file_count ? file_count : 1); i++) {
        const char *file = file_count ? files[i].file : src;
        FILE *in = fopen(file, "rb");
        if (!in)
            ioerr(file);
        files[i].line = lines;
        files[i].offset = (int)total;
        size_t n;
        char buf[32768];
        while ((n = fread(buf, 1, sizeof buf, in))) {
            total += n;
            if (total > 33554432)
                die("program exceeds 32 MiB");
            if (file_count)
                for (size_t j = 0; j < n; j++)
                    if (buf[j] == '\n')
                        lines++;
            if (fwrite(buf, 1, n, out) != n)
                ioerr(file);
        }
        if (i + 1 < file_count) {
            if (fputc('\n', out) == EOF)
                ioerr(file);
            lines++;
            if (++total > 33554432)
                die("program exceeds 32 MiB");
        }
        if (ferror(in) || fclose(in))
            ioerr(file);
    }
    if (fflush(out))
        ioerr(src);
    rewind(out);
    return out;
}

static bool file_mentions_sql(const char *p) {
    if (ends(p, "/stdlib/sql.ins") || ends(p, "stdlib/sql.ins")) return true;
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, "std::sql") != NULL || strstr(buf, "instar_sql_") != NULL;
}
static bool uses_sql(const char *entry_file) {
    for (int i = 0; i < file_count; i++)
        if (ends(files[i].file, "/stdlib/sql.ins") || ends(files[i].file, "stdlib/sql.ins"))
            return true;
    return file_count == 0 && entry_file && file_mentions_sql(entry_file);
}

// The emitter omits unused definitions, including their native declarations.
static void native_dependencies(FILE *generated, bool *need_crypto, bool *need_tls, bool *need_zlib) {
    static const char crypto[] = "extern V instar_crypto_";
    static const char http_client[] = "extern V instar_http_client_request(";
    static const char compress[] = "extern V instar_compress_";
    if (fseek(generated, 0, SEEK_SET)) ioerr("generated C");
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, generated) >= 0) {
        if (!strncmp(line, crypto, sizeof(crypto) - 1)) *need_crypto = true;
        if (!strncmp(line, http_client, sizeof(http_client) - 1)) *need_tls = true;
        if (!strncmp(line, compress, sizeof(compress) - 1)) *need_zlib = true;
        if (*need_crypto && *need_tls && *need_zlib) break;
    }
    if (!(*need_crypto && *need_tls && *need_zlib) && !feof(generated)) ioerr("generated C");
    free(line);
}
