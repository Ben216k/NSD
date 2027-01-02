// SPDX-License-Identifier: MIT
// server_write.c -- HTTP server dump target, using libcurl

#include "server_write.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>
#include <curl/curl.h>

static CURL *g_curl = NULL;
static char g_url[256];
static uint64_t g_written = 0;
static bool g_init_done = false;
static struct curl_slist *g_headers = NULL;
static char g_escaped_name[384];

// Discard HTTP response body ("OK\n") so libcurl doesn't spam stdout
static size_t discard_response(void *ptr, size_t size, size_t nmemb, void *userdata) {
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

static size_t header_content_length(char *buffer, size_t size, size_t nitems, void *userdata) {
    size_t total = size * nitems;
    uint64_t *out = userdata;
    const char *prefix = "Content-Length:";
    size_t plen = strlen(prefix);
    if (total > plen && strncasecmp(buffer, prefix, plen) == 0) {
        *out = strtoull(buffer + plen, NULL, 10);
    }
    return total;
}

bool socketInit(void) {
    SocketInitConfig config = {0};
    config.tcp_tx_buf_size = 524288;      // 512 KB send buffer
    config.tcp_rx_buf_size = 65536;       // 64 KB recv buffer (only receiving "OK\n")
    config.tcp_tx_buf_max_size = 0;
    config.tcp_rx_buf_max_size = 0;
    config.udp_tx_buf_size = 0x2400;
    config.udp_rx_buf_size = 0xA500;
    config.sb_efficiency = 4;
    config.num_bsd_sessions = 3;
    config.bsd_service_type = BsdServiceType_User;

    Result rc = socketInitialize(&config);
    if (R_FAILED(rc)) return false;

    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_curl = curl_easy_init();
    if (!g_curl) {
        curl_global_cleanup();
        socketExit();
        return false;
    }

    // Configure persistent connection options once
    g_headers = curl_slist_append(NULL, "Expect:");
    curl_easy_setopt(g_curl, CURLOPT_HTTPHEADER, g_headers);
    curl_easy_setopt(g_curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(g_curl, CURLOPT_BUFFERSIZE, 65536L);
    curl_easy_setopt(g_curl, CURLOPT_UPLOAD_BUFFERSIZE, 262144L); // 256 KB upload chunks
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, discard_response);

    g_init_done = true;
    return true;
}

bool serverPing(const char *url) {
    if (!g_init_done) {
        say("server not initialized, call socketInit first\n");
        return false;
    }

    const char *base = url;
    if (strncmp(url, "http://", 7) == 0) base = url + 7;
    else if (strncmp(url, "https://", 8) == 0) base = url + 8;

    char clean_base[256];
    snprintf(clean_base, sizeof clean_base, "%s", base);
    size_t len = strlen(clean_base);
    if (len > 0 && clean_base[len - 1] == '/') clean_base[len - 1] = '\0';

    char ping_url[300];
    snprintf(ping_url, sizeof ping_url, "http://%s/ping", clean_base);

    curl_easy_setopt(g_curl, CURLOPT_URL, ping_url);
    curl_easy_setopt(g_curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 5L);

    CURLcode res = curl_easy_perform(g_curl);
    long http_code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http_code);

    // Clear timeouts afterward so large chunk uploads aren't cut off
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 0L);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 0L);

    if (res != CURLE_OK || http_code != 200) {
        say("serverPing FAILED (curl=%s, http=%ld) -> %s\n",
            curl_easy_strerror(res), http_code, ping_url);
        return false;
    }

    return true;
}

bool serverOpen(const char *url, const char *name) {
    if (!g_init_done) {
        say("server not initialized, call socketInit first\n");
        return false;
    }

    const char *base = url;
    g_written = 0;

    // Skip over HTTP/HTTPS if given by user
    if (strncmp(url, "http://", 7) == 0) base = url + 7;
    else if (strncmp(url, "https://", 8) == 0) base = url + 8;

    // Force use HTTP as we don't setup SSL
    snprintf(g_url, sizeof g_url, "http://%s", base);

    // Strip trailing slash
    size_t len = strlen(g_url);
    if (len > 7 && g_url[len - 1] == '/') g_url[len - 1] = '\0';

    // Setup keep-alive
    curl_easy_setopt(g_curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(g_curl, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(g_curl, CURLOPT_TCP_KEEPINTVL, 15L);

    // Pre-escape filename to avoid overhead
    char *escaped = curl_easy_escape(g_curl, name, 0);
    if (!escaped) return false;
    snprintf(g_escaped_name, sizeof g_escaped_name, "%s", escaped);
    curl_free(escaped);

    return true;
}

bool serverWrite(uint64_t offset, const void *data, size_t n) {
    char url[768];
    snprintf(url, sizeof url, "%s/?offset=%llu&size=%zu&name=%s",
             g_url, (unsigned long long)offset, n, g_escaped_name);

    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_POST, 1L);
    curl_easy_setopt(g_curl, CURLOPT_POSTFIELDS, data ? data : "");
    curl_easy_setopt(g_curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)n);

    CURLcode res = curl_easy_perform(g_curl);
    long http_code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (res != CURLE_OK || http_code != 200) {
        say("serverWrite FAILED (curl=%s, http=%ld) -> %s\n",
            curl_easy_strerror(res), http_code, url);
        return false;
    }

    g_written += n;
    return true;
}

bool serverFinish(uint64_t size) {
    char url[768];

    snprintf(url, sizeof url, "%s/finish?name=%s&size=%llu",
             g_url, g_escaped_name, (unsigned long long)size);

    say("serverFinish: size=%llu\n", (unsigned long long)size);

    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_POST, 1L);
    curl_easy_setopt(g_curl, CURLOPT_POSTFIELDS, "");
    curl_easy_setopt(g_curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);

    CURLcode res = curl_easy_perform(g_curl);
    long http_code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (res != CURLE_OK || http_code != 200) {
        say("serverFinish FAILED (curl=%s, http=%ld)\n",
            curl_easy_strerror(res), http_code);
        return false;
    }
    return true;
}

void serverClose(void) {
    if (g_curl) {
        curl_easy_setopt(g_curl, CURLOPT_HTTPHEADER, NULL);
        curl_easy_cleanup(g_curl);
        g_curl = NULL;
    }
    curl_slist_free_all(g_headers);
    g_headers = NULL;
    curl_global_cleanup();
    socketExit();
    g_init_done = false;
}

bool serverProgress(const char *name, uint64_t *written, uint64_t *size) {
    (void)name;
    char url[768];
    snprintf(url, sizeof url, "%s/progress?name=%s", g_url, g_escaped_name);

    uint64_t remote_size = 0;
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(g_curl, CURLOPT_HEADERFUNCTION, header_content_length);
    curl_easy_setopt(g_curl, CURLOPT_HEADERDATA, &remote_size);

    *written = g_written;
    long code = 0;
    CURLcode res = curl_easy_perform(g_curl);

    curl_easy_setopt(g_curl, CURLOPT_HEADERFUNCTION, NULL);
    curl_easy_setopt(g_curl, CURLOPT_HEADERDATA, NULL);
    curl_easy_setopt(g_curl, CURLOPT_NOBODY, 0L);

    if (res == CURLE_OK) {
        curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
        *size = (code == 200 && remote_size > 0) ? remote_size : g_written;
        return (code == 200);
    }
    return false;
}