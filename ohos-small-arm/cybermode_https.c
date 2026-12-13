/*
 * Tiny HTTPS text-fetch smoke client for Cybermode's QEMU CI test.
 * It connects only to QEMU's host gateway and trusts only the bundled test CA.
 * This is not a general browser or a production trust store.
 */
#include "cybermode_https.h"
#include "cybermode_test_ca.h"

#include <arpa/inet.h>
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

#define TEST_HOST "cybermode.test"
#define TEST_PORT 18443
#define TEST_ADDR "10.0.2.2"
#define MAX_HTTP_RESPONSE 2048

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

static int ExtractText(const char *response, size_t used, char *out, size_t out_capacity)
{
    const char *split = strstr(response, "\r\n\r\n");
    const char *body;
    size_t body_len;

    if (split == NULL || (strstr(response, "HTTP/1.0 200") == NULL &&
                          strstr(response, "HTTP/1.1 200") == NULL)) {
        return 0;
    }
    body = split + 4;
    if ((size_t)(body - response) > used) {
        return 0;
    }
    body_len = used - (size_t)(body - response);
    if (body_len >= out_capacity) {
        body_len = out_capacity - 1;
    }
    memcpy(out, body, body_len);
    out[body_len] = '\0';
    return strstr(out, "CYBERMODE_HTTPS_OK") != NULL;
}

int CybermodeHttpsFetchText(char *out, size_t out_capacity)
{
    static const unsigned char request[] =
        "GET /cybermode-https HTTP/1.0\r\n"
        "Host: " TEST_HOST "\r\n"
        "Connection: close\r\n\r\n";
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_config conf;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt ca;
    struct sockaddr_in addr;
    struct timeval timeout = {3, 0};
    unsigned char response[MAX_HTTP_RESPONSE];
    size_t response_used = 0;
    size_t sent = 0;
    int fd = -1;
    int ret = -1;
    int stage = 1;
    int attempt;
    int io_attempts = 0;
    uint32_t verify_flags;

    if (out == NULL || out_capacity < 2) {
        return -1;
    }
    out[0] = '\0';
    response[0] = '\0';
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    mbedtls_x509_crt_init(&ca);

    ret = mbedtls_x509_crt_parse(&ca, CYBERMODE_TEST_CA_PEM, sizeof(CYBERMODE_TEST_CA_PEM));
    if (ret != 0) {
        stage = 1;
        goto cleanup;
    }
    ret = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                (const unsigned char *)"cybermode-https", 15);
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
    ret = mbedtls_ssl_set_hostname(&ssl, TEST_HOST);
    if (ret != 0) {
        stage = 5;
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
    addr.sin_port = htons(TEST_PORT);
    addr.sin_addr.s_addr = inet_addr(TEST_ADDR);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ret = -errno;
        stage = 7;
        goto cleanup;
    }
    mbedtls_ssl_set_bio(&ssl, &fd, SocketSend, SocketRecv, NULL);

    stage = 8;
    for (attempt = 0; attempt < 8; attempt++) {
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
    while (sent < sizeof(request) - 1) {
        ret = mbedtls_ssl_write(&ssl, request + sent, sizeof(request) - 1 - sent);
        if (ret > 0) {
            sent += (size_t)ret;
            io_attempts = 0;
            continue;
        }
        if ((ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) &&
            ++io_attempts <= 8) {
            continue;
        }
        goto cleanup;
    }

    stage = 11;
    for (attempt = 0; attempt < 8 && response_used < sizeof(response) - 1; attempt++) {
        ret = mbedtls_ssl_read(&ssl, response + response_used,
                               sizeof(response) - 1 - response_used);
        if (ret > 0) {
            response_used += (size_t)ret;
            response[response_used] = '\0';
            if (ExtractText((const char *)response, response_used, out, out_capacity)) {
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
    if (stage != 0) {
        ret = -1;
    }

cleanup:
    if (stage != 0) {
        printf("cybermode: https fetch failed stage=%d code=%d\n", stage, ret);
    }
    if (fd >= 0) {
        close(fd);
    }
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&ca);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    return stage == 0 ? 0 : -1;
}
