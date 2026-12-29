#ifndef INSTAR_DRIVER_FMT_H
#define INSTAR_DRIVER_FMT_H

#include <stddef.h>

char *instar_format_source(const char *source, size_t *length);
int instar_driver_fmt(int argc, char **argv);

#endif
