#ifndef INSTAR_DRIVER_MAP_H
#define INSTAR_DRIVER_MAP_H

int instar_driver_index(const char *root, int argc, char **argv);
int instar_driver_map(const char *root, int argc, char **argv);
int instar_driver_search(const char *root, int argc, char **argv);
int instar_driver_ui(const char *root, const char *executable, int argc, char **argv);

#endif
