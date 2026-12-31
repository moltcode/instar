#ifndef INSTAR_DRIVER_PKG_H
#define INSTAR_DRIVER_PKG_H

#include <stdbool.h>
#include <stddef.h>

enum NativeSection { NATIVE_COMMON, NATIVE_DARWIN, NATIVE_LINUX, NATIVE_SECTIONS };
enum NativeField { NATIVE_SOURCES, NATIVE_INCLUDES, NATIVE_LIBS, NATIVE_FRAMEWORKS, NATIVE_PKG_CONFIG, NATIVE_FIELDS };
struct NativeList {
    char **items;
    size_t count;
};
struct NativePackage {
    char *root;
    struct NativeList fields[NATIVE_SECTIONS][NATIVE_FIELDS];
    struct NativePackage *next;
};

bool instar_native_name(const char *name);
void instar_native_add(struct NativePackage **packages, const char *directory);
void instar_native_free(struct NativePackage **packages);

bool instar_manifest_root(const char *directory, char *root);
bool instar_manifest_dependency(const char *root, const char *name, char *result, bool transitive);
int instar_driver_pkg(int argc, char **argv);

#endif
