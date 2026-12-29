#ifndef INSTAR_DRIVER_PKG_H
#define INSTAR_DRIVER_PKG_H

#include <stdbool.h>

bool instar_manifest_root(const char *directory, char *root);
bool instar_manifest_dependency(const char *root, const char *name, char *result);
int instar_driver_pkg(int argc, char **argv);

#endif
