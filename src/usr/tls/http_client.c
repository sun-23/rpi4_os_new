#include "http_client.h"
#include "ca_bundle.h"
#include "miniz_tinfl.h"
#include "os_lib.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

typedef struct
{
    int sock;
    u32 timeout_ms;
    bool timed_out;
} TlsBioCtx;

static int tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    TlsBioCtx *b = (TlsBioCtx *)ctx;
    int r = sock_send(b->sock, buf, (u32)len, b->timeout_ms);
    if (r == SOCK_ERR_TIMEOUT)
    {
        b->timed_out = true;
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (r < 0)
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;
}

static int tls_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    TlsBioCtx *b = (TlsBioCtx *)ctx;
    int r = sock_recv(b->sock, buf, (u32)len, b->timeout_ms);
    if (r == SOCK_ERR_TIMEOUT)
    {
        b->timed_out = true;
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (r == 0)
        return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    if (r < 0)
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;
}

static int parse_url(const char *url, bool *is_https, char *host, usize hcap,
                     u16 *port, char *path, usize pcap)
{
    if (!url)
        return -1;
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0)
    {
        *is_https = true;
        p += 8;
        *port = 443;
    }
    else if (strncmp(p, "http://", 7) == 0)
    {
        *is_https = false;
        p += 7;
        *port = 80;
    }
    else
    {
        return -1;
    }

    const char *slash = p;
    while (*slash && *slash != '/')
        slash++;

    const char *colon = p;
    while (*colon && *colon != ':' && *colon != '/')
        colon++;

    usize hlen = (usize)((colon < slash ? colon : slash) - p);
    if (hlen == 0 || hlen >= hcap)
        return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon < slash && *colon == ':')
    {
        u32 v = 0;
        const char *q = colon + 1;
        while (*q >= '0' && *q <= '9')
            v = v * 10 + (u32)(*q++ - '0');
        if (q != slash || v == 0 || v > 65535)
            return -1;
        *port = (u16)v;
    }

    const char *pp = *slash ? slash : "/";
    usize plen = strlen(pp);
    if (plen >= pcap)
        return -1;
    memcpy(path, pp, plen + 1);
    return 0;
}

static int header_find_value(const char *hdrs, usize hdr_len, const char *name,
                             char *out, usize out_cap)
{
    usize nlen = strlen(name);
    const char *end = hdrs + hdr_len;
    const char *p = hdrs;
    while (p < end)
    {
        const char *eol = p;
        while (eol < end && *eol != '\n')
            eol++;
        usize line_len = (usize)(eol - p);
        if (line_len > 0 && p[line_len - 1] == '\r')
            line_len--;

        if (line_len > nlen + 1 && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':')
        {
            const char *v = p + nlen + 1;
            const char *vend = p + line_len;
            while (v < vend && (*v == ' ' || *v == '\t'))
                v++;
            while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t'))
                vend--;
            usize vlen = (usize)(vend - v);
            if (vlen >= out_cap)
                vlen = out_cap - 1;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return 0;
        }
        p = (eol < end) ? (eol + 1) : end;
    }
    return -1;
}

static int decode_chunked(const u8 *in, usize in_len, u8 **out_buf, usize *out_len)
{
    u8 *out = (u8 *)malloc(in_len + 1);
    if (!out)
        return -1;
    usize out_pos = 0;
    usize pos = 0;

    while (pos < in_len)
    {
        usize line_start = pos;
        while (pos < in_len && in[pos] != '\n')
            pos++;
        if (pos >= in_len)
        {
            free(out);
            return -1;
        }
        usize line_end = (pos > line_start && in[pos - 1] == '\r') ? (pos - 1) : pos;
        pos++; // skip '\n'

        char hex[32];
        usize hlen = line_end - line_start;
        if (hlen >= sizeof(hex))
            hlen = sizeof(hex) - 1;
        memcpy(hex, in + line_start, hlen);
        hex[hlen] = '\0';
        char *semi = strchr(hex, ';');
        if (semi)
            *semi = '\0';

        unsigned long chunk_sz = strtoul(hex, NULL, 16);
        if (chunk_sz == 0)
            break;
        if (pos + chunk_sz > in_len)
        {
            free(out);
            return -1;
        }
        memcpy(out + out_pos, in + pos, (usize)chunk_sz);
        out_pos += (usize)chunk_sz;
        pos += (usize)chunk_sz;
        if (pos + 1 < in_len && in[pos] == '\r' && in[pos + 1] == '\n')
            pos += 2;
        else if (pos < in_len && in[pos] == '\n')
            pos++;
    }
    out[out_pos] = '\0';
    *out_buf = out;
    *out_len = out_pos;
    return 0;
}

static int gunzip_buffer(const u8 *in, usize in_len, u8 **out_buf, usize *out_len)
{
    // RFC 1952 gzip header: 1f 8b 08 flags ...
    if (in_len < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 0x08)
        return -1;
    u8 flg = in[3];
    usize pos = 10;
    if (flg & 0x04) // FEXTRA
    {
        if (pos + 2 > in_len)
            return -1;
        u16 xlen = (u16)in[pos] | ((u16)in[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if (flg & 0x08) // FNAME
    {
        while (pos < in_len && in[pos] != 0)
            pos++;
        pos++;
    }
    if (flg & 0x10) // FCOMMENT
    {
        while (pos < in_len && in[pos] != 0)
            pos++;
        pos++;
    }
    if (flg & 0x02) // FHCRC
        pos += 2;
    if (pos + 8 > in_len)
        return -1;

    usize deflate_len = in_len - pos - 8;
    size_t dec_len = 0;
    void *dec = tinfl_decompress_mem_to_heap(in + pos, deflate_len, &dec_len, 0);
    if (!dec)
        return -1;
    u8 *res = (u8 *)realloc(dec, dec_len + 1);
    if (!res)
    {
        free(dec);
        return -1;
    }
    res[dec_len] = '\0';
    *out_buf = res;
    *out_len = (usize)dec_len;
    return 0;
}

static int http_get_single(const char *url, HttpResponse *resp, const HttpOptions *opt,
                           char *redir_url, usize redir_cap)
{
    bool is_https = false;
    char host[128];
    char path[512];
    u16 port = 80;

    if (parse_url(url, &is_https, host, sizeof(host), &port, path, sizeof(path)) != 0)
        return HTTP_ERR_URL;

    u32 timeout_ms = (opt && opt->timeout_ms) ? opt->timeout_ms : 10000;
    usize max_body = (opt && opt->max_body_bytes) ? opt->max_body_bytes : (4 * 1024 * 1024);

    if (is_https && !(opt && opt->skip_sntp) && os_get_time() == 0)
        net_sntp();

    u32 ip = 0;
    if (net_dns(host, &ip) != 0)
        return HTTP_ERR_DNS;

    int sock = sock_open(SOCK_TCP);
    if (sock < 0)
        return HTTP_ERR_CONNECT;
    int crc = sock_connect(sock, ip, port, timeout_ms);
    if (crc == SOCK_ERR_TIMEOUT)
    {
        sock_close(sock);
        return HTTP_ERR_TIMEOUT;
    }
    if (crc != 0)
    {
        sock_close(sock);
        return HTTP_ERR_CONNECT;
    }

    int rc = HTTP_ERR_IO;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cacert;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    TlsBioCtx bio = {sock, timeout_ms, false};
    bool tls_inited = false;

    if (is_https)
    {
        tls_inited = true;
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&cacert);
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&ctr_drbg);

        if (psa_crypto_init() != PSA_SUCCESS)
        {
            printf("[tls] psa_crypto_init failed\n");
            rc = HTTP_ERR_TLS;
            goto cleanup;
        }

        const char *pers = "rpi4_http_client";
        int er = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
                                       (const unsigned char *)pers, strlen(pers));
        if (er != 0)
        {
            printf("[tls] ctr_drbg_seed failed -0x%04x\n", -er);
            rc = HTTP_ERR_TLS;
            goto cleanup;
        }

        // Always trust the built-in Mozilla bundle. If the caller supplies
        // an extra CA (for example the local /TESTCA.PEM), append it to the
        // same chain so both public and test servers work.
        int xr = mbedtls_x509_crt_parse(&cacert,
                                        (const unsigned char *)CA_BUNDLE_PEM,
                                        CA_BUNDLE_PEM_LEN);
        if (xr < 0)
        {
            printf("[tls] built-in CA parse failed -0x%04x\n", -xr);
            rc = HTTP_ERR_TLS_CERT;
            goto cleanup;
        }
        if (opt && opt->ca_pem)
        {
            xr = mbedtls_x509_crt_parse(&cacert, opt->ca_pem, opt->ca_pem_len);
            if (xr < 0)
            {
                printf("[tls] extra CA parse failed -0x%04x\n", -xr);
                rc = HTTP_ERR_TLS_CERT;
                goto cleanup;
            }
        }

        er = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT);
        if (er != 0)
        {
            printf("[tls] ssl_config_defaults failed -0x%04x\n", -er);
            rc = HTTP_ERR_TLS;
            goto cleanup;
        }

        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf, &cacert, NULL);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &ctr_drbg);
#ifdef MBEDTLS_SSL_PROTO_TLS1_3
        // Do not turn a TLS 1.3 NewSessionTicket into a read error; this
        // client does not resume sessions.
        mbedtls_ssl_conf_tls13_enable_signal_new_session_tickets(
            &conf, MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_DISABLED);
#endif

        er = mbedtls_ssl_setup(&ssl, &conf);
        if (er == 0)
            er = mbedtls_ssl_set_hostname(&ssl, host);
        if (er != 0)
        {
            printf("[tls] ssl_setup/set_hostname failed -0x%04x\n", -er);
            rc = HTTP_ERR_TLS;
            goto cleanup;
        }

        mbedtls_ssl_set_bio(&ssl, &bio, tls_bio_send, tls_bio_recv, NULL);

        int hret;
        while ((hret = mbedtls_ssl_handshake(&ssl)) != 0)
        {
            if (hret != MBEDTLS_ERR_SSL_WANT_READ && hret != MBEDTLS_ERR_SSL_WANT_WRITE)
            {
                char ebuf[96];
                mbedtls_strerror(hret, ebuf, sizeof(ebuf));
                u32 vflags = mbedtls_ssl_get_verify_result(&ssl);
                resp->tls_verify_flags = vflags;
                printf("[tls] handshake hret=%d (0x%x) %s vflags=0x%x timed_out=%d\n",
                       hret, hret, ebuf, vflags, bio.timed_out);
                if (bio.timed_out || hret == MBEDTLS_ERR_SSL_TIMEOUT)
                    rc = HTTP_ERR_TIMEOUT;
                else if (vflags != 0 || hret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED)
                    rc = HTTP_ERR_TLS_CERT;
                else
                    rc = HTTP_ERR_TLS;
                goto cleanup;
            }
        }
        u32 vflags = mbedtls_ssl_get_verify_result(&ssl);
        resp->tls_verify_flags = vflags;
        if (vflags != 0)
        {
            rc = HTTP_ERR_TLS_CERT;
            goto cleanup;
        }
    }

    char req[1024];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "User-Agent: rpi4-os/1.0\r\n"
                           "Accept-Encoding: gzip, deflate\r\n"
                           "Connection: close\r\n\r\n",
                           path, host);
    if (req_len <= 0 || req_len >= (int)sizeof(req))
    {
        rc = HTTP_ERR_URL;
        goto cleanup;
    }

    // Send full request
    usize sent = 0;
    while (sent < (usize)req_len)
    {
        int w;
        if (is_https)
        {
            w = mbedtls_ssl_write(&ssl, (const unsigned char *)req + sent, (size_t)req_len - sent);
            if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
            if (w <= 0)
            {
                char ebuf[96];
                mbedtls_strerror(w, ebuf, sizeof(ebuf));
                printf("[tls] write w=%d (0x%x) %s timed_out=%d\n",
                       w, w, ebuf, bio.timed_out);
                rc = bio.timed_out ? HTTP_ERR_TIMEOUT : HTTP_ERR_TLS;
                goto cleanup;
            }
        }
        else
        {
            w = sock_send(sock, req + sent, (u32)(req_len - (int)sent), timeout_ms);
            if (w <= 0)
            {
                rc = (w == SOCK_ERR_TIMEOUT) ? HTTP_ERR_TIMEOUT : HTTP_ERR_IO;
                goto cleanup;
            }
        }
        sent += (usize)w;
    }

    // Read full response
    usize cap = 16384;
    usize total = 0;
    u8 *raw = (u8 *)malloc(cap);
    if (!raw)
    {
        rc = HTTP_ERR_MEM;
        goto cleanup;
    }

    while (1)
    {
        if (total + 4096 + 1 > cap)
        {
            if (cap >= max_body + 65536)
                break;
            usize ncap = cap * 2;
            u8 *nraw = (u8 *)realloc(raw, ncap);
            if (!nraw)
            {
                free(raw);
                rc = HTTP_ERR_MEM;
                goto cleanup;
            }
            raw = nraw;
            cap = ncap;
        }

        int r;
        if (is_https)
        {
            r = mbedtls_ssl_read(&ssl, raw + total, 4096);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
#ifdef MBEDTLS_SSL_PROTO_TLS1_3
            if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            {
                mbedtls_ssl_session sess;
                mbedtls_ssl_session_init(&sess);
                (void)mbedtls_ssl_get_session(&ssl, &sess);
                mbedtls_ssl_session_free(&sess);
                continue;
            }
#endif
            if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0)
            {
                printf("[http] eof after %llu bytes\n", (unsigned long long)total);
                break;
            }
            if (r < 0)
            {
                if (total > 0 && !bio.timed_out)
                {
                    printf("[http] tls read-after-data r=%d total=%llu\n",
                           r, (unsigned long long)total);
                    break;
                }
                char ebuf[96];
                mbedtls_strerror(r, ebuf, sizeof(ebuf));
                printf("[tls] read r=%d (0x%x) %s timed_out=%d total=%llu\n",
                       r, r, ebuf, bio.timed_out, (unsigned long long)total);
                free(raw);
                rc = bio.timed_out ? HTTP_ERR_TIMEOUT : HTTP_ERR_TLS;
                goto cleanup;
            }
        }
        else
        {
            r = sock_recv(sock, raw + total, 4096, timeout_ms);
            if (r == 0)
                break;
            if (r < 0)
            {
                if (total > 0 && r != SOCK_ERR_TIMEOUT)
                    break;
                free(raw);
                rc = (r == SOCK_ERR_TIMEOUT) ? HTTP_ERR_TIMEOUT : HTTP_ERR_IO;
                goto cleanup;
            }
        }
        total += (usize)r;
    }
    raw[total] = '\0';

    // Find end of headers
    usize hdr_end = 0;
    for (usize i = 0; i + 3 < total; i++)
    {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n')
        {
            hdr_end = i + 4;
            break;
        }
    }
    if (hdr_end == 0)
    {
        printf("[http] no header end total=%llu first=", (unsigned long long)total);
        for (usize i = 0; i < total && i < 32; i++)
            printf("%02x", raw[i]);
        printf("\n");
        free(raw);
        rc = HTTP_ERR_PROTO;
        goto cleanup;
    }

    // Parse status code
    const char *sp = (const char *)memchr(raw, ' ', hdr_end);
    if (!sp)
    {
        printf("[http] no status space total=%llu\n", (unsigned long long)total);
        free(raw);
        rc = HTTP_ERR_PROTO;
        goto cleanup;
    }
    resp->status_code = atoi(sp + 1);

    // Check redirect
    if (resp->status_code == 301 || resp->status_code == 302 ||
        resp->status_code == 303 || resp->status_code == 307 || resp->status_code == 308)
    {
        char loc[512];
        if (header_find_value((const char *)raw, hdr_end, "Location", loc, sizeof(loc)) == 0 && redir_url)
        {
            if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0)
                snprintf(redir_url, redir_cap, "%s", loc);
            else if (loc[0] == '/')
                snprintf(redir_url, redir_cap, "%s://%s:%u%s",
                         is_https ? "https" : "http", host, (unsigned)port, loc);
            else
                snprintf(redir_url, redir_cap, "%s://%s:%u/%s",
                         is_https ? "https" : "http", host, (unsigned)port, loc);
            free(raw);
            rc = 1; // signal redirect
            goto cleanup;
        }
    }

    u8 *body_ptr = raw + hdr_end;
    usize body_len = total - hdr_end;

    char te[64];
    u8 *unchunked = NULL;
    if (header_find_value((const char *)raw, hdr_end, "Transfer-Encoding", te, sizeof(te)) == 0 &&
        strstr(te, "chunked"))
    {
        if (decode_chunked(body_ptr, body_len, &unchunked, &body_len) != 0)
        {
            printf("[http] chunk decode failed body_len=%llu total=%llu\n",
                   (unsigned long long)body_len, (unsigned long long)total);
            free(raw);
            rc = HTTP_ERR_PROTO;
            goto cleanup;
        }
        body_ptr = unchunked;
    }
    else
    {
        char cl[32];
        if (header_find_value((const char *)raw, hdr_end, "Content-Length", cl, sizeof(cl)) == 0)
        {
            usize expected = (usize)strtoul(cl, NULL, 10);
            if (expected < body_len)
                body_len = expected;
        }
    }

    char ce[64];
    u8 *final_body = NULL;
    usize final_len = 0;
    if (header_find_value((const char *)raw, hdr_end, "Content-Encoding", ce, sizeof(ce)) == 0)
    {
        if (strcasecmp(ce, "gzip") == 0)
        {
            if (gunzip_buffer(body_ptr, body_len, &final_body, &final_len) != 0)
            {
                free(unchunked);
                free(raw);
                rc = HTTP_ERR_DECOMPRESS;
                goto cleanup;
            }
        }
        else if (strcasecmp(ce, "deflate") == 0)
        {
            size_t dec_len = 0;
            void *dec = tinfl_decompress_mem_to_heap(body_ptr, body_len, &dec_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
            if (!dec)
            {
                free(unchunked);
                free(raw);
                rc = HTTP_ERR_DECOMPRESS;
                goto cleanup;
            }
            final_body = (u8 *)realloc(dec, dec_len + 1);
            if (!final_body)
            {
                free(dec);
                free(unchunked);
                free(raw);
                rc = HTTP_ERR_MEM;
                goto cleanup;
            }
            final_body[dec_len] = '\0';
            final_len = (usize)dec_len;
        }
    }

    if (!final_body)
    {
        final_body = (u8 *)malloc(body_len + 1);
        if (!final_body)
        {
            free(unchunked);
            free(raw);
            rc = HTTP_ERR_MEM;
            goto cleanup;
        }
        memcpy(final_body, body_ptr, body_len);
        final_body[body_len] = '\0';
        final_len = body_len;
    }

    free(unchunked);
    free(raw);
    resp->body = final_body;
    resp->body_len = final_len;
    rc = HTTP_OK;

cleanup:
    if (tls_inited)
    {
        mbedtls_ssl_close_notify(&ssl);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_x509_crt_free(&cacert);
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
    }
    sock_close(sock);
    return rc;
}

int http_get(const char *url, HttpResponse *resp, const HttpOptions *opt)
{
    if (!url || !resp)
        return HTTP_ERR_ARG;
    memset(resp, 0, sizeof(*resp));

    char cur_url[512];
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (int hop = 0; hop < 5; hop++)
    {
        char next_url[512];
        int rc = HTTP_OK;
        for (int attempt = 0; attempt < 3; attempt++)
        {
            next_url[0] = '\0';
            http_response_free(resp);
            memset(resp, 0, sizeof(*resp));
            rc = http_get_single(cur_url, resp, opt, next_url, sizeof(next_url));
            if (rc == 1)
                break;
            if (rc == HTTP_OK || rc == HTTP_ERR_TLS_CERT ||
                rc == HTTP_ERR_ARG || rc == HTTP_ERR_URL ||
                rc == HTTP_ERR_REDIRECT)
                break;
            // Transient DNS/connect/timeout/TLS/IO/protocol failures are
            // retried with a fresh socket.
            if (attempt < 2)
            {
                http_response_free(resp);
                memset(resp, 0, sizeof(*resp));
                usleep(200000);
            }
        }
        if (rc == 1)
        {
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            continue;
        }
        return rc;
    }
    return HTTP_ERR_REDIRECT;
}

void http_response_free(HttpResponse *resp)
{
    if (!resp)
        return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}
