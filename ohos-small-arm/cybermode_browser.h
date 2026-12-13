#ifndef CYBERMODE_BROWSER_H
#define CYBERMODE_BROWSER_H

#include <stddef.h>
#include <stdint.h>

#define CYBERMODE_BROWSER_MAX_URL 256

/* Accept https:// URLs or bare hostnames; reject plain HTTP and unsafe authority syntax. */
int CybermodeBrowserParseUrl(const char *input,
                             char *host, size_t host_capacity,
                             uint16_t *port,
                             char *path, size_t path_capacity,
                             char *normalized_url, size_t url_capacity);

/* Convert a small HTML response to readable ASCII text; scripts/styles/head are omitted. */
size_t CybermodeBrowserHtmlToText(const char *html, size_t html_length,
                                  char *text, size_t text_capacity);

#endif
