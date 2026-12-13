#ifndef CYBERMODE_HTTPS_H
#define CYBERMODE_HTTPS_H

#include <stddef.h>
#include <stdint.h>

/* Deterministic local CI fixture, used to validate the app's TLS path. */
int CybermodeHttpsFetchText(char *out, size_t out_capacity);

/* One public Let's Encrypt test page; route is 1 for QEMU DNS or 2 for IP fallback. */
int CybermodeHttpsFetchPublicText(char *out, size_t out_capacity, int *route);

/* Fetch a user-selected HTTPS page, validating it against the embedded ISRG Root X1. */
int CybermodeHttpsFetchPage(const char *host, uint16_t port, const char *path,
                            char *out, size_t out_capacity);

#endif
