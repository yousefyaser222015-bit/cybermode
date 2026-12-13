#ifndef CYBERMODE_HTTPS_H
#define CYBERMODE_HTTPS_H

#include <stddef.h>

/* Fetches the fixed QEMU CI HTTPS test page and returns its plain-text body. */
int CybermodeHttpsFetchText(char *out, size_t out_capacity);

#endif
