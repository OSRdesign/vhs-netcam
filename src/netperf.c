#include "netperf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "net.h"
#include "out.h"
#include "sysinfo.h"

#define NP_CHUNK 8192

static volatile bool s_tcp_running;
static volatile bool s_tcp_stop;
static char s_host[16];
static int s_port;
static int s_secs;

void netperf_run(const char *kind, np_send_fn fn, void *ctx, int secs, volatile bool *stop)
{
    uint8_t *chunk = malloc(NP_CHUNK);
    const char *reason = "done";
    uint64_t total = 0;
    uint64_t sec_bytes = 0;
    int64_t t0 = esp_timer_get_time();
    int64_t next = t0 + 1000000;
    int sec = 0;
    char sec_kind[24];
    snprintf(sec_kind, sizeof(sec_kind), "%s_sec", kind);

    if (!chunk) {
        reason = "no_memory";
    } else {
        for (int i = 0; i < NP_CHUNK; i++) {
            chunk[i] = (uint8_t)i;
        }
        while (esp_timer_get_time() - t0 < (int64_t)secs * 1000000) {
            if (*stop) {
                reason = "stop";
                break;
            }
            if (!fn(ctx, chunk, NP_CHUNK)) {
                reason = "peer_closed";
                break;
            }
            total += NP_CHUNK;
            sec_bytes += NP_CHUNK;
            int64_t now = esp_timer_get_time();
            if (now >= next) {
                sec++;
                char buf[REP_LINE_MAX];
                rep_t r;
                rep_begin(&r, buf, sizeof(buf), sec_kind);
                rep_int(&r, "sec", sec);
                rep_fix(&r, "mbps", sec_bytes * 8.0 / 1e6 / ((now - next + 1000000) / 1e6), 2);
                rep_int(&r, "rssi", net_rssi());
                out_emit(&r);
                sec_bytes = 0;
                next = now + 1000000;
            }
        }
    }
    free(chunk);

    double elapsed = (esp_timer_get_time() - t0) / 1e6;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), kind);
    rep_fix(&r, "secs", elapsed, 2);
    rep_int(&r, "bytes", (long long)total);
    rep_fix(&r, "mbps", elapsed > 0 ? total * 8.0 / elapsed / 1e6 : 0, 2);
    rep_str(&r, "reason", reason);
    rep_int(&r, "rssi", net_rssi());
    rep_int(&r, "ch", net_channel());
    rep_str(&r, "ps", net_power_save());
    si_rep_temp_up(&r);
    out_emit(&r);
}

static bool sock_send(void *ctx, const void *buf, size_t len)
{
    int fd = *(int *)ctx;
    const uint8_t *p = buf;
    while (len > 0) {
        int n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static void emit_err(const char *err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "err");
    rep_str(&r, "in", "tcp");
    rep_str(&r, "err", err);
    out_emit(&r);
}

// Non-blocking connect with a 3 s limit.
static int connect_to(const char *host, int port)
{
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
        int err = 0;
        socklen_t elen = sizeof(err);
        if (select(fd + 1, NULL, &wfds, NULL, &tv) != 1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    struct timeval snd = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof(snd));
    return fd;
}

static void tcp_task(void *arg)
{
    (void)arg;
    int fd = connect_to(s_host, s_port);
    if (fd < 0) {
        emit_err("connect_failed:is_the_listener_running?");
    } else {
        netperf_run("tcp", sock_send, &fd, s_secs, &s_tcp_stop);
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    s_tcp_running = false;
    vTaskDelete(NULL);
}

bool netperf_tcp_start(const char *host, int port, int secs)
{
    struct in_addr probe;
    if (s_tcp_running || strlen(host) >= sizeof(s_host) || inet_pton(AF_INET, host, &probe) != 1) {
        return false;
    }
    strcpy(s_host, host);
    s_port = port;
    s_secs = secs;
    s_tcp_stop = false;
    s_tcp_running = true;
    if (xTaskCreatePinnedToCore(tcp_task, "tcp", 5120, NULL, 5, NULL, 1) != pdPASS) {
        s_tcp_running = false;
        return false;
    }
    return true;
}

void netperf_stop(void)
{
    s_tcp_stop = true;
}
