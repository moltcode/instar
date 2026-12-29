#ifndef INSTAR_DRIVER_LSP_H
#define INSTAR_DRIVER_LSP_H

#include <stddef.h>

struct LspDocument {
    struct LspDocument *next;
    char *uri, *path, *text;
    size_t length;
    long long version;
};

enum LspJob { LSP_CHECK, LSP_FIND };

int instar_driver_lsp(void);
void instar_lsp_worker(enum LspJob job, const char *file, const char *query);
const struct LspDocument *instar_lsp_documents(void);
const struct LspDocument *instar_lsp_document(const char *file);

#endif
