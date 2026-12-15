#include "stats.h"

#include <math.h>
#include <string.h>

void acc_reset(acc_t *a)
{
    memset(a, 0, sizeof(*a));
}

void acc_add(acc_t *a, uint32_t v)
{
    if (a->n == 0 || v < a->min) {
        a->min = v;
    }
    if (a->n == 0 || v > a->max) {
        a->max = v;
    }
    a->n++;
    a->sum += v;
    a->sumsq += (double)v * (double)v;
}

double acc_avg(const acc_t *a)
{
    return a->n ? a->sum / a->n : 0.0;
}

double acc_sd(const acc_t *a)
{
    if (a->n < 2) {
        return 0.0;
    }
    double mean = a->sum / a->n;
    double var = a->sumsq / a->n - mean * mean;
    return var > 0 ? sqrt(var) : 0.0;
}

void mic_acc_reset(mic_acc_t *m)
{
    memset(m, 0, sizeof(*m));
}

void mic_acc_add(mic_acc_t *m, const int16_t *s, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        int16_t v = s[i];
        if (m->n == 0 || v < m->min) {
            m->min = v;
        }
        if (m->n == 0 || v > m->max) {
            m->max = v;
        }
        if (v == INT16_MIN || v == INT16_MAX) {
            m->clipped++;
        }
        m->n++;
        m->sum += v;
        m->sumsq += (double)v * (double)v;
    }
}

double mic_dc(const mic_acc_t *m)
{
    return m->n ? (double)m->sum / (double)m->n : 0.0;
}

static double to_dbfs(double amplitude)
{
    if (amplitude <= 0.0) {
        return -120.0;
    }
    double db = 20.0 * log10(amplitude / 32768.0);
    return db < -120.0 ? -120.0 : db;
}

double mic_rms_dbfs(const mic_acc_t *m)
{
    if (m->n == 0) {
        return -120.0;
    }
    double mean = (double)m->sum / (double)m->n;
    double var = m->sumsq / (double)m->n - mean * mean;
    return to_dbfs(var > 0 ? sqrt(var) : 0.0);
}

double mic_peak_dbfs(const mic_acc_t *m)
{
    if (m->n == 0) {
        return -120.0;
    }
    double lo = -(double)m->min;
    double hi = (double)m->max;
    return to_dbfs(lo > hi ? lo : hi);
}

bool jpeg_looks_whole(const uint8_t *buf, size_t len)
{
    if (!buf || len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) {
        return false;
    }
    size_t from = len > 16 ? len - 16 : 2;
    for (size_t i = len - 1; i > from; i--) {
        if (buf[i - 1] == 0xFF && buf[i] == 0xD9) {
            return true;
        }
    }
    return false;
}

bool jpeg_dims(const uint8_t *buf, size_t len, uint16_t *w, uint16_t *h)
{
    if (!buf || len < 4 || buf[0] != 0xff || buf[1] != 0xd8) {
        return false;
    }
    size_t limit = len < 4096 ? len : 4096;
    size_t i = 2;
    while (i + 4 <= limit) {
        if (buf[i] != 0xff) {
            return false;   // not at a marker: not a JPEG we can walk
        }
        uint8_t m = buf[i + 1];
        if (m == 0xff) {
            i++;            // fill byte
            continue;
        }
        if (m == 0xd8 || m == 0x01 || (m >= 0xd0 && m <= 0xd7)) {
            i += 2;         // markers without a length
            continue;
        }
        size_t seg = ((size_t)buf[i + 2] << 8) | buf[i + 3];
        if (seg < 2) {
            return false;
        }
        if (m == 0xc0 || m == 0xc1 || m == 0xc2) {
            if (i + 9 > limit) {
                return false;
            }
            *h = (uint16_t)((buf[i + 5] << 8) | buf[i + 6]);
            *w = (uint16_t)((buf[i + 7] << 8) | buf[i + 8]);
            return true;
        }
        if (m == 0xda || m == 0xd9) {
            return false;   // scan data before any frame header
        }
        i += 2 + seg;
    }
    return false;
}
