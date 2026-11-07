/* Shared by siberia.c and siberia_cv.c. Not part of the public API. */
#pragma once
#include <stddef.h>

#define SIBERIA_HIDDEN __attribute__((visibility("hidden")))

/* The folder for one kind of registry entry, such as "siberia" or "siberia-cv". */
SIBERIA_HIDDEN int siberia__registry_dir(const char *kind, char *out, size_t size);
SIBERIA_HIDDEN int siberia__entry_path(const char *kind, const char *name, char *out, size_t size);
SIBERIA_HIDDEN void siberia__decode_name(const char *enc, char *out);
/* Reads the first line of an entry: "<pid> <service>". */
SIBERIA_HIDDEN int siberia__read_entry(const char *path, int *pid, char *service, size_t size);
SIBERIA_HIDDEN int siberia__pid_alive(int pid);
SIBERIA_HIDDEN int siberia__valid_name(const char *name);
SIBERIA_HIDDEN int siberia__claim_name(const char *path, const char *service);
