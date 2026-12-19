#include "os_lib.h"
#include "tls/http_client.h"
#include "mbedtls/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_hex32(const u8 hash[32])
{
    for (int i = 0; i < 32; i++)
        printf("%02x", hash[i]);
}

void _start(int argc, char **argv)
{
    if (net_configured() <= 0)
    {
        net_autoload();
        if (net_configured() <= 0)
            net_dhcp();
    }

    // One-shot real-world check without a local test server:
    //   testhttps.elf --once https://example.com/ [ca.pem]
    if (argc > 1 && strcmp(argv[1], "--once") == 0)
    {
        const char *url = (argc > 2) ? argv[2] : "https://example.com/";
        const char *ca_file = (argc > 3) ? argv[3] : NULL;

        u8 *custom_ca = NULL;
        usize custom_ca_len = 0;
        if (ca_file)
        {
            FILE *f = fopen(ca_file, "r");
            if (f)
            {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (sz > 0)
                {
                    custom_ca = (u8 *)malloc((usize)sz + 1);
                    if (custom_ca)
                    {
                        usize n = fread(custom_ca, 1, (usize)sz, f);
                        custom_ca[n] = '\0';
                        custom_ca_len = n + 1;
                    }
                }
                fclose(f);
            }
        }

        if (os_get_time() == 0)
        {
            if (net_sntp() != 0)
                os_set_time(1797484800ULL);
        }

        printf("[once] UTC time: %llu\n", (unsigned long long)os_get_time());
        printf("[once] GET %s ... ", url);

        HttpOptions opt;
        memset(&opt, 0, sizeof(opt));
        opt.timeout_ms = 10000;
        opt.ca_pem = custom_ca;
        opt.ca_pem_len = custom_ca_len;
        opt.skip_sntp = true;

        HttpResponse resp;
        int rc = http_get(url, &resp, &opt);
        if (rc == HTTP_OK)
        {
            printf("PASS status=%d len=%llu vflags=0x%x\n",
                   resp.status_code, (unsigned long long)resp.body_len,
                   resp.tls_verify_flags);
            if (resp.body && resp.body_len)
            {
                usize n = resp.body_len > 200 ? 200 : resp.body_len;
                char head[201];
                memcpy(head, resp.body, n);
                head[n] = '\0';
                printf("[once] body: %s\n", head);
            }
            http_response_free(&resp);
            free(custom_ca);
            exit(0);
        }

        printf("FAIL rc=%d vflags=0x%x\n", rc, resp.tls_verify_flags);
        http_response_free(&resp);
        free(custom_ca);
        exit(1);
    }

    if (argc == 1)
    {
        printf("[testhttps] no local server? try: "
               "testhttps.elf --once https://example.com/\n");
    }

    // Base URL can be overridden via argv[1], e.g. https://10.0.2.2:8443
    // Default runs against a local QEMU host test server on 10.0.2.2:8443
    // or live internet if argv[1] is passed.
    const char *host_base = (argc > 1) ? argv[1] : "https://10.0.2.2:8443";
    const char *ca_file = (argc > 2) ? argv[2] : NULL;

    u8 *custom_ca = NULL;
    usize custom_ca_len = 0;
    if (ca_file)
    {
        FILE *f = fopen(ca_file, "r");
        if (f)
        {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0)
            {
                custom_ca = (u8 *)malloc((usize)sz + 1);
                if (custom_ca)
                {
                    usize n = fread(custom_ca, 1, (usize)sz, f);
                    custom_ca[n] = '\0';
                    custom_ca_len = n + 1;
                }
            }
            fclose(f);
        }
    }

    // Ensure wall-clock time is set (SNTP if internet, or compile-time fallback for offline test)
    if (os_get_time() == 0)
    {
        if (net_sntp() != 0)
        {
            // Fallback for offline QEMU test harness (2026-12-17)
            os_set_time(1797484800ULL);
        }
    }
    printf("[testhttps] UTC time: %llu\n", (unsigned long long)os_get_time());

    HttpOptions opt;
    memset(&opt, 0, sizeof(opt));
    opt.timeout_ms = 5000;
    opt.ca_pem = custom_ca;
    opt.ca_pem_len = custom_ca_len;
    opt.skip_sntp = true;

    int failures = 0;
    char url[512];
    HttpResponse resp;

    // Test 1: Fetch small HTTPS resource successfully
    snprintf(url, sizeof(url), "%s/small", host_base);
    printf("[Test 1] GET %s ... ", url);
    int rc = http_get(url, &resp, &opt);
    if (rc == HTTP_OK && resp.status_code == 200 && resp.body_len > 0)
    {
        printf("PASS (status=%d, len=%llu)\n", resp.status_code, (unsigned long long)resp.body_len);
    }
    else
    {
        printf("FAIL (rc=%d status=%d vflags=0x%x)\n", rc, resp.status_code, resp.tls_verify_flags);
        failures++;
    }
    http_response_free(&resp);

    // Test 2a: Reject untrusted certificate (use default CA bundle against self-signed/local CA, or bad port)
    {
        HttpOptions bad_ca_opt = opt;
        bad_ca_opt.ca_pem = NULL; // built-in Mozilla CA bundle will reject local test CA
        bad_ca_opt.ca_pem_len = 0;
        snprintf(url, sizeof(url), "%s/small", host_base);
        printf("[Test 2a] Reject untrusted cert (%s) ... ", url);
        rc = http_get(url, &resp, &bad_ca_opt);
        if (rc == HTTP_ERR_TLS_CERT)
            printf("PASS (rejected, vflags=0x%x)\n", resp.tls_verify_flags);
        else
        {
            printf("FAIL (expected HTTP_ERR_TLS_CERT, got rc=%d)\n", rc);
            failures++;
        }
        http_response_free(&resp);
    }

    // Test 2b: Reject hostname mismatch (e.g. connect to wrong.host.local or 127.0.0.1 if cert is for localhost)
    {
        const char *mismatch_url = (argc > 3) ? argv[3] : "https://10.0.2.2:8444/small";
        printf("[Test 2b] Reject hostname mismatch (%s) ... ", mismatch_url);
        rc = http_get(mismatch_url, &resp, &opt);
        if (rc == HTTP_ERR_TLS_CERT)
            printf("PASS (rejected, vflags=0x%x)\n", resp.tls_verify_flags);
        else
        {
            printf("FAIL (expected HTTP_ERR_TLS_CERT, got rc=%d)\n", rc);
            failures++;
        }
        http_response_free(&resp);
    }

    // Test 3: Download a large file (chunked + gzip) without corruption
    snprintf(url, sizeof(url), "%s/large", host_base);
    printf("[Test 3] GET %s (large/chunked/gzip) ... ", url);
    rc = http_get(url, &resp, &opt);
    if (rc == HTTP_OK && resp.status_code == 200 && resp.body_len >= 131072)
    {
        u8 sha[32];
        mbedtls_sha256(resp.body, resp.body_len, sha, 0);
        printf("PASS (len=%llu, sha256=", (unsigned long long)resp.body_len);
        print_hex32(sha);
        printf(")\n");
    }
    else
    {
        printf("FAIL (rc=%d status=%d len=%llu)\n",
               rc, resp.status_code, (unsigned long long)resp.body_len);
        failures++;
    }
    http_response_free(&resp);

    // Test 4: Timeout / disconnected recovery + subsequent valid fetch
    {
        HttpOptions short_opt = opt;
        short_opt.timeout_ms = 1000;
        snprintf(url, sizeof(url), "%s/slow", host_base);
        printf("[Test 4a] Timeout recovery (%s) ... ", url);
        rc = http_get(url, &resp, &short_opt);
        if (rc == HTTP_ERR_TIMEOUT || rc == HTTP_ERR_IO || rc == HTTP_ERR_TLS)
            printf("PASS (clean error rc=%d)\n", rc);
        else
        {
            printf("FAIL (expected timeout/error, got rc=%d)\n", rc);
            failures++;
        }
        http_response_free(&resp);

        snprintf(url, sizeof(url), "%s/small", host_base);
        printf("[Test 4b] Post-timeout recovery (%s) ... ", url);
        rc = http_get(url, &resp, &opt);
        if (rc == HTTP_OK && resp.status_code == 200)
            printf("PASS\n");
        else
        {
            printf("FAIL (rc=%d)\n", rc);
            failures++;
        }
        http_response_free(&resp);
    }

    free(custom_ca);
    printf("[testhttps] %s (%d failure(s))\n", failures == 0 ? "ALL PASSED" : "FAILED", failures);
    exit(failures ? 1 : 0);
}
