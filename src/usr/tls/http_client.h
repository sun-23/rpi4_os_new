#pragma once

#include <sys/types.h>

#define HTTP_OK              0
#define HTTP_ERR_ARG        -1
#define HTTP_ERR_URL        -2
#define HTTP_ERR_DNS        -3
#define HTTP_ERR_CONNECT    -4
#define HTTP_ERR_TIMEOUT    -5
#define HTTP_ERR_TLS_CERT   -6
#define HTTP_ERR_TLS        -7
#define HTTP_ERR_IO         -8
#define HTTP_ERR_PROTO      -9
#define HTTP_ERR_REDIRECT   -10
#define HTTP_ERR_DECOMPRESS -11
#define HTTP_ERR_MEM        -12

typedef struct
{
    int status_code;
    u8 *body;          // heap-allocated, NUL-terminated (free with http_response_free)
    usize body_len;
    u32 tls_verify_flags;
} HttpResponse;

typedef struct
{
    u32 timeout_ms;          // default 10000
    usize max_body_bytes;    // default 4 * 1024 * 1024
    const u8 *ca_pem;        // optional custom CA PEM (NUL-terminated); NULL = built-in bundle
    usize ca_pem_len;        // includes trailing NUL
    bool skip_sntp;          // if true, do not auto-call net_sntp()
} HttpOptions;

int http_get(const char *url, HttpResponse *resp, const HttpOptions *opt);
void http_response_free(HttpResponse *resp);
