/*
 * HTTPS text client for Cybermode plus local and public QEMU smoke probes.
 * TLS trust is intentionally limited to the embedded ISRG Root X1 CA.
 */
#include "cybermode_https.h"
#include "cybermode_test_ca.h"
#include "cybermode_public_ca.h"
#include "cybermode_public_target.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define LOCAL_TEST_HOST "cybermode.test"
#define LOCAL_TEST_PORT 18443
#define LOCAL_TEST_ADDR "10.0.2.2"
#define PUBLIC_TEST_HOST "valid.x1.test-certs.letsencrypt.org"
#define PUBLIC_TEST_PORT 443
#define QEMU_DNS_ADDR "10.0.2.3"
#define MAX_HTTP_RESPONSE 16384
#define MAX_HTTP_REQUEST 768
#define MAX_DNS_PACKET 2048

static int SocketSend(void *ctx, const unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n = send(fd, buf, len, 0);
    if (n > 0) {
        return (int)n;
    }
    if (n < 0 && errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int SocketRecv(void *ctx, unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n = recv(fd, buf, len, 0);
    if (n >= 0) {
        return (int)n;
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

static uint16_t ReadU16(const unsigned char *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void WriteU16(unsigned char *p, uint16_t value)
{
    p[0] = (unsigned char)(value >> 8);
    p[1] = (unsigned char)(value & 0xff);
}

/* Advance over an ordinary DNS name or a compressed-name pointer. */
static int SkipDnsName(const unsigned char *packet, size_t packet_len, size_t *offset)
{
    size_t pos = *offset;

    while (pos < packet_len) {
        unsigned char label_len = packet[pos++];
        if (label_len == 0) {
            *offset = pos;
            return 0;
        }
        if ((label_len & 0xc0) == 0xc0) {
            if (pos >= packet_len) {
                return -1;
            }
            *offset = pos + 1;
            return 0;
        }
        if ((label_len & 0xc0) != 0 || label_len > 63 ||
            pos + label_len > packet_len) {
            return -1;
        }
        pos += label_len;
    }
    return -1;
}

/* Resolve one A record through QEMU user networking's DNS service. */
static int ResolveIpv4ViaQemuDns(const char *host, uint32_t *address)
{
    unsigned char query[512];
    unsigned char response[MAX_DNS_PACKET];
    struct sockaddr_in dns;
    struct timeval timeout = {4, 0};
    size_t query_len = 12;
    size_t pos;
    uint16_t question_count;
    uint16_t answer_count;
    ssize_t received;
    int fd;
    const char *label;

    if (host == NULL || address == NULL) {
        return -1;
    }
    memset(query, 0, sizeof(query));
    WriteU16(query, 0x434d);
    query[2] = 0x01; /* recursion desired */
    WriteU16(query + 4, 1); /* one question */

    label = host;
    while (*label != '\0') {
        const char *dot = strchr(label, '.');
        size_t label_len = dot != NULL ? (size_t)(dot - label) : strlen(label);
        if (label_len == 0 || label_len > 63 || query_len + label_len + 6 >= sizeof(query)) {
            return -1;
        }
        query[query_len++] = (unsigned char)label_len;
        memcpy(query + query_len, label, label_len);
        query_len += label_len;
        if (dot == NULL) {
            break;
        }
        label = dot + 1;
    }
    query[query_len++] = 0;
    WriteU16(query + query_len, 1); /* A */
    query_len += 2;
    WriteU16(query + query_len, 1); /* IN */
    query_len += 2;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    memset(&dns, 0, sizeof(dns));
    dns.sin_family = AF_INET;
    dns.sin_port = htons(53);
    dns.sin_addr.s_addr = inet_addr(QEMU_DNS_ADDR);
    if (sendto(fd, query, query_len, 0, (struct sockaddr *)&dns, sizeof(dns)) !=
        (ssize_t)query_len) {
        close(fd);
        return -1;
    }
    received = recvfrom(fd, response, sizeof(response), 0, NULL, NULL);
    close(fd);
    if (received < 12 || ReadU16(response) != 0x434d ||
        (response[2] & 0x80) == 0 || (response[3] & 0x0f) != 0 ||
        (response[3] & 0x02) != 0) {
        return -1;
    }

    question_count = ReadU16(response + 4);
    answer_count = ReadU16(response + 6);
    pos = 12;
    while (question_count-- > 0) {
        if (SkipDnsName(response, (size_t)received, &pos) != 0 || pos + 4 > (size_t)received) {
            return -1;
        }
        pos += 4;
    }
    while (answer_count-- > 0) {
        uint16_t type;
        uint16_t klass;
        uint16_t data_len;
        if (SkipDnsName(response, (size_t)received, &pos) != 0 || pos + 10 > (size_t)received) {
            return -1;
        }
        type = ReadU16(response + pos);
        klass = ReadU16(response + pos + 2);
        data_len = ReadU16(response + pos + 8);
        pos += 10;
        if (pos + data_len > (size_t)received) {
            return -1;
        }
        if (type == 1 && klass == 1 && data_len == 4) {
            memcpy(address, response + pos, 4);
            return *address != INADDR_ANY && *address != INADDR_NONE ? 0 : -1;
        }
        pos += data_len;
    }
    return -1;
}

static void FormatIpv4(uint32_t address, char *out, size_t out_capacity)
{
    uint32_t host_order = ntohl(address);
    (void)snprintf(out, out_capacity, "%u.%u.%u.%u",
                   (unsigned)((host_order >> 24) & 0xff),
                   (unsigned)((host_order >> 16) & 0xff),
                   (unsigned)((host_order >> 8) & 0xff),
                   (unsigned)(host_order & 0xff));
}

static int StartsWithCaseInsensitive(const char *text, size_t text_len, const char *prefix)
{
    size_t i;
    for (i = 0; prefix[i] != '\0'; i++) {
        if (i >= text_len || tolower((unsigned char)text[i]) !=
                             tolower((unsigned char)prefix[i])) {
            return 0;
        }
    }
    return 1;
}

static int HeaderIsChunked(const char *response, size_t header_len)
{
    size_t pos = 0;
    while (pos < header_len) {
        size_t end = pos;
        size_t colon = pos;
        while (end + 1 < header_len && !(response[end] == '\r' && response[end + 1] == '\n')) {
            if (response[end] == ':' && colon == pos) {
                colon = end;
            }
            end++;
        }
        if (colon > pos && end > colon &&
            StartsWithCaseInsensitive(response + pos, colon - pos, "transfer-encoding")) {
            size_t value = colon + 1;
            while (value < end && (response[value] == ' ' || response[value] == '\t')) {
                value++;
            }
            if (StartsWithCaseInsensitive(response + value, end - value, "chunked")) {
                return 1;
            }
        }
        pos = end + 2;
    }
    return 0;
}

static int DecodeChunked(const char *body, size_t body_len, char *out, size_t out_capacity)
{
    size_t pos = 0;
    size_t used = 0;
    while (pos < body_len) {
        unsigned long chunk_size = 0;
        size_t digits = 0;
        while (pos < body_len && body[pos] != '\r' && body[pos] != ';') {
            unsigned char c = (unsigned char)body[pos++];
            int value;
            if (isdigit(c)) {
                value = c - '0';
            } else if (tolower(c) >= 'a' && tolower(c) <= 'f') {
                value = tolower(c) - 'a' + 10;
            } else {
                return 0;
            }
            chunk_size = chunk_size * 16UL + (unsigned long)value;
            if (chunk_size > body_len) {
                return 0;
            }
            digits++;
        }
        if (pos < body_len && body[pos] == ';') {
            while (pos < body_len && body[pos] != '\r') {
                pos++;
            }
        }
        if (digits == 0 || pos + 1 >= body_len || body[pos] != '\r' || body[pos + 1] != '\n') {
            return 0;
        }
        pos += 2;
        if (chunk_size == 0) {
            if (out_capacity == 0) {
                return 0;
            }
            out[used] = '\0';
            return 1;
        }
        if (chunk_size > body_len - pos || pos + chunk_size + 1 >= body_len ||
            body[pos + chunk_size] != '\r' || body[pos + chunk_size + 1] != '\n') {
            return 0;
        }
        if (used < out_capacity - 1) {
            size_t copy_len = (size_t)chunk_size;
            if (copy_len > out_capacity - 1 - used) {
                copy_len = out_capacity - 1 - used;
            }
            memcpy(out + used, body + pos, copy_len);
            used += copy_len;
        }
        pos += (size_t)chunk_size + 2;
    }
    return 0;
}

static int ExtractText(const char *response, size_t used, const char *expected_text,
                       char *out, size_t out_capacity)
{
    const char *split = strstr(response, "\r\n\r\n");
    const char *body;
    size_t body_len;
    size_t header_len;

    if (split == NULL || (!StartsWithCaseInsensitive(response,
                          (size_t)(split - response), "HTTP/1.0 200") &&
                          !StartsWithCaseInsensitive(response,
                          (size_t)(split - response), "HTTP/1.1 200"))) {
        return 0;
    }
    body = split + 4;
    if ((size_t)(body - response) > used) {
        return 0;
    }
    body_len = used - (size_t)(body - response);
    header_len = (size_t)(split - response);
    if (HeaderIsChunked(response, header_len)) {
        if (!DecodeChunked(body, body_len, out, out_capacity)) {
            return 0;
        }
        return expected_text == NULL || expected_text[0] == '\0' || strstr(out, expected_text) != NULL;
    }
    if (body_len >= out_capacity) {
        body_len = out_capacity - 1;
    }
    memcpy(out, body, body_len);
    out[body_len] = '\0';
    return expected_text == NULL || expected_text[0] == '\0' || strstr(out, expected_text) != NULL;
}

static int HttpsFetchAtAddress(const char *host, uint16_t port, uint32_t address,
                               const char *path, const unsigned char *ca_pem, size_t ca_size,
                               const char *expected_text, char *out, size_t out_capacity,
                               int *failure_stage)
{
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_config conf;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt ca;
    struct sockaddr_in addr;
    struct timeval timeout = {4, 0};
    unsigned char response[MAX_HTTP_RESPONSE];
    char request[MAX_HTTP_REQUEST];
    size_t response_used = 0;
    size_t sent = 0;
    int request_len;
    int fd = -1;
    int ret = -1;
    int stage = 1;
    int attempt;
    int io_attempts = 0;
    uint32_t verify_flags;

    if (out == NULL || out_capacity < 2 || host == NULL || path == NULL || ca_pem == NULL) {
        if (failure_stage != NULL) {
            *failure_stage = stage;
        }
        return -1;
    }
    out[0] = '\0';
    response[0] = '\0';
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    mbedtls_x509_crt_init(&ca);

    ret = mbedtls_x509_crt_parse(&ca, ca_pem, ca_size);
    if (ret != 0) {
        stage = 1;
        goto cleanup;
    }
    ret = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                (const unsigned char *)host, strlen(host));
    if (ret != 0) {
        stage = 2;
        goto cleanup;
    }
    ret = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        stage = 3;
        goto cleanup;
    }
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);

    ret = mbedtls_ssl_setup(&ssl, &conf);
    if (ret != 0) {
        stage = 4;
        goto cleanup;
    }
    ret = mbedtls_ssl_set_hostname(&ssl, host);
    if (ret != 0) {
        stage = 5;
        goto cleanup;
    }
    if (port == 443) {
        request_len = snprintf(request, sizeof(request),
                               "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n"
                               "Accept: text/html, text/plain;q=0.9, */*;q=0.1\r\n"
                               "Accept-Encoding: identity\r\nUser-Agent: Cybermode/0.1\r\n\r\n",
                               path, host);
    } else {
        request_len = snprintf(request, sizeof(request),
                               "GET %s HTTP/1.0\r\nHost: %s:%u\r\nConnection: close\r\n"
                               "Accept: text/html, text/plain;q=0.9, */*;q=0.1\r\n"
                               "Accept-Encoding: identity\r\nUser-Agent: Cybermode/0.1\r\n\r\n",
                               path, host, (unsigned)port);
    }
    if (request_len < 0 || (size_t)request_len >= sizeof(request)) {
        ret = -1;
        stage = 6;
        goto cleanup;
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        ret = -errno;
        stage = 6;
        goto cleanup;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = address;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ret = -errno;
        stage = 7;
        goto cleanup;
    }
    mbedtls_ssl_set_bio(&ssl, &fd, SocketSend, SocketRecv, NULL);

    stage = 8;
    for (attempt = 0; attempt < 12; attempt++) {
        ret = mbedtls_ssl_handshake(&ssl);
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            break;
        }
    }
    if (ret != 0) {
        goto cleanup;
    }
    verify_flags = mbedtls_ssl_get_verify_result(&ssl);
    if (verify_flags != 0) {
        ret = (int)verify_flags;
        stage = 9;
        goto cleanup;
    }

    stage = 10;
    while (sent < (size_t)request_len) {
        ret = mbedtls_ssl_write(&ssl, (const unsigned char *)request + sent,
                                (size_t)request_len - sent);
        if (ret > 0) {
            sent += (size_t)ret;
            io_attempts = 0;
            continue;
        }
        if ((ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) &&
            ++io_attempts <= 12) {
            continue;
        }
        goto cleanup;
    }

    stage = 11;
    for (attempt = 0; attempt < 64 && response_used < sizeof(response) - 1; attempt++) {
        ret = mbedtls_ssl_read(&ssl, response + response_used,
                               sizeof(response) - 1 - response_used);
        if (ret > 0) {
            response_used += (size_t)ret;
            response[response_used] = '\0';
            if (expected_text != NULL && expected_text[0] != '\0' &&
                ExtractText((const char *)response, response_used, expected_text,
                            out, out_capacity)) {
                ret = 0;
                stage = 0;
                break;
            }
            continue;
        }
        if (ret == 0 || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            break;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        goto cleanup;
    }
    if (stage != 0 && (expected_text == NULL || expected_text[0] == '\0') &&
        response_used > 0 && ExtractText((const char *)response, response_used, NULL,
                                         out, out_capacity)) {
        ret = 0;
        stage = 0;
    }
    if (stage != 0) {
        ret = -1;
    }

cleanup:
    if (fd >= 0) {
        close(fd);
    }
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&ca);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    if (failure_stage != NULL) {
        *failure_stage = stage;
    }
    if (stage != 0) {
        printf("cybermode: HTTPS request failed host=%s stage=%d code=%d\n", host, stage, ret);
        return -1;
    }
    return 0;
}

int CybermodeHttpsFetchText(char *out, size_t out_capacity)
{
    int stage = 0;
    int result = HttpsFetchAtAddress(LOCAL_TEST_HOST, LOCAL_TEST_PORT,
                                     inet_addr(LOCAL_TEST_ADDR), "/cybermode-https",
                                     CYBERMODE_TEST_CA_PEM, sizeof(CYBERMODE_TEST_CA_PEM),
                                     "CYBERMODE_HTTPS_OK", out, out_capacity, &stage);
    if (result != 0) {
        printf("cybermode: local HTTPS fixture failed stage=%d\n", stage);
    }
    return result;
}

int CybermodeHttpsFetchPublicText(char *out, size_t out_capacity, int *route)
{
    uint32_t address = 0;
    int stage = 0;
    int result;
    char ip_text[16];

    if (route != NULL) {
        *route = 0;
    }
    if (ResolveIpv4ViaQemuDns(PUBLIC_TEST_HOST, &address) == 0) {
        FormatIpv4(address, ip_text, sizeof(ip_text));
        printf("cybermode: public DNS passed (QEMU DNS %s) ip=%s\n", QEMU_DNS_ADDR, ip_text);
        result = HttpsFetchAtAddress(PUBLIC_TEST_HOST, PUBLIC_TEST_PORT, address, "/",
                                     CYBERMODE_PUBLIC_CA_PEM, sizeof(CYBERMODE_PUBLIC_CA_PEM),
                                     PUBLIC_TEST_HOST, out, out_capacity, &stage);
        if (result == 0) {
            if (route != NULL) {
                *route = 1;
            }
            return 0;
        }
        printf("cybermode: public HTTPS via guest DNS IP failed stage=%d\n", stage);
    } else {
        printf("cybermode: public DNS failed (QEMU DNS %s)\n", QEMU_DNS_ADDR);
    }

    /* The CI runner resolves this target before boot; this tests the guest's public
     * TCP/TLS route even if its general DNS resolver is not configured. SNI,
     * certificate-chain, hostname, and certificate-date checks still apply. */
    {
        const char *p = CYBERMODE_PUBLIC_TEST_FALLBACK_IPS;
        while (*p != '\0') {
            size_t n = 0;
            while (p[n] != '\0' && p[n] != ',') {
                n++;
            }
            if (n > 0 && n < sizeof(ip_text)) {
                char candidate[16];
                memcpy(candidate, p, n);
                candidate[n] = '\0';
                address = inet_addr(candidate);
                if (address != INADDR_NONE && address != INADDR_ANY) {
                    printf("cybermode: public HTTPS trying fallback IP %s with SNI\n", candidate);
                    result = HttpsFetchAtAddress(PUBLIC_TEST_HOST, PUBLIC_TEST_PORT, address, "/",
                                                 CYBERMODE_PUBLIC_CA_PEM,
                                                 sizeof(CYBERMODE_PUBLIC_CA_PEM),
                                                 PUBLIC_TEST_HOST, out, out_capacity, &stage);
                    if (result == 0) {
                        if (route != NULL) {
                            *route = 2;
                        }
                        return 0;
                    }
                    printf("cybermode: public HTTPS fallback IP failed stage=%d\n", stage);
                }
            }
            p += n;
            if (*p == ',') {
                p++;
            }
        }
    }
    return -1;
}

int CybermodeHttpsFetchPage(const char *host, uint16_t port, const char *path,
                            char *out, size_t out_capacity)
{
    uint32_t address = 0;
    int stage = 0;

    if (host == NULL || path == NULL || out == NULL || out_capacity < 2 ||
        port == 0 || ResolveIpv4ViaQemuDns(host, &address) != 0) {
        return -1;
    }
    return HttpsFetchAtAddress(host, port, address, path,
                               CYBERMODE_PUBLIC_CA_PEM, sizeof(CYBERMODE_PUBLIC_CA_PEM),
                               NULL, out, out_capacity, &stage);
}
