#include "out.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lineedit.h"

static SemaphoreHandle_t s_lock;
static lineedit_t s_le;

void out_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.tx_buffer_size = 4096;
    cfg.rx_buffer_size = 512;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
        // stdout now goes through the driver too; without a PC reading the port
        // the driver drops output instead of blocking.
        usb_serial_jtag_vfs_use_driver();
    }
    setvbuf(stdin, NULL, _IONBF, 0);
    le_init(&s_le);
}

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

void out_emit(const rep_t *r)
{
    lock();
    fputs(rep_line(r), stdout);
    fputs("\n", stdout);
    fflush(stdout);
    unlock();
}

void out_msg(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    lock();
    fputs(buf, stdout);
    fputs("\n", stdout);
    fflush(stdout);
    unlock();
}

void out_raw(const char *buf, size_t len)
{
    lock();
    fwrite(buf, 1, len, stdout);
    fflush(stdout);
    unlock();
}

void secure_zero(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) {
        *v++ = 0;
    }
}

bool out_readline(const char *prompt, char *line, size_t cap, bool secret)
{
    if (prompt && *prompt) {
        out_raw(prompt, strlen(prompt));
    }
    le_set_secret(&s_le, secret);
    bool ok = false;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        char echo[LE_ECHO_MAX];
        size_t echo_len = 0;
        le_result_t res = le_feed(&s_le, c, echo, &echo_len);
        if (echo_len) {
            out_raw(echo, echo_len);
        }
        if (res == LE_LINE) {
            size_t n = s_le.len < cap - 1 ? s_le.len : cap - 1;
            memcpy(line, s_le.buf, n);
            line[n] = '\0';
            ok = true;
            break;
        }
        if (res == LE_CANCEL) {
            line[0] = '\0';
            break;
        }
    }
    // The editor's buffer may hold a password: clear it either way.
    secure_zero(s_le.buf, sizeof(s_le.buf));
    s_le.len = 0;
    le_set_secret(&s_le, false);
    return ok;
}
