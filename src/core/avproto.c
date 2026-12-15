#include "avproto.h"

#include <string.h>

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

void av_put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

uint64_t av_get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

void av_hdr_encode(uint8_t out[AV_HDR_LEN], uint8_t type, uint8_t flags, uint32_t len, uint32_t seq,
                   uint64_t t_us)
{
    memcpy(out, "VHS1", 4);
    out[4] = type;
    out[5] = flags;
    put_u16(out + 6, AV_HDR_LEN);
    put_u32(out + 8, len);
    put_u32(out + 12, seq);
    av_put_u64(out + 16, t_us);
}

int av_hdr_decode(const uint8_t *in, size_t n, av_hdr_t *h)
{
    // The magic can be checked on a partial header: garbage fails early.
    size_t m = n < 4 ? n : 4;
    if (memcmp(in, "VHS1", m) != 0) {
        return -1;
    }
    if (n < AV_HDR_LEN) {
        return 0;
    }
    h->type = in[4];
    h->flags = in[5];
    h->hdr_len = get_u16(in + 6);
    h->len = get_u32(in + 8);
    h->seq = get_u32(in + 12);
    h->t_us = av_get_u64(in + 16);
    if (h->hdr_len < AV_HDR_LEN || h->len > AV_MAX_PAYLOAD) {
        return -1;
    }
    return 1;
}

void av_seq_init(av_seq_t *s)
{
    memset(s, 0, sizeof(*s));
}

uint32_t av_seq_take(av_seq_t *s, uint8_t type)
{
    if (type > AV_TYPE_MAX) {
        return 0;
    }
    return s->next[type]++;
}
