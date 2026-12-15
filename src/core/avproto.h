// The /av stream's record format (pure C, tested on the PC). See PROTOCOL.md.
//
// Every record is a 24-byte little-endian header and a payload:
//   0  char[4] magic "VHS1"
//   4  u8  type (AV_HELLO ... AV_END)
//   5  u8  flags (JPEG: AV_FLAG_SIZE_CHANGED; PCM: AV_FLAG_LOST)
//   6  u16 header length (24; a reader skips any extra bytes)
//   8  u32 payload length
//   12 u32 sequence number, counted per type from 0
//   16 u64 device time in microseconds since boot (esp_timer)
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AV_HDR_LEN 24
#define AV_PROTO_VERSION 1
#define AV_MAX_PAYLOAD (4u * 1024u * 1024u)   // a decoder refuses bigger records

enum {
    AV_HELLO = 1,   // JSON: the stream's facts (first record)
    AV_JPEG = 2,    // one JPEG frame; t = the frame's capture time
    AV_PCM = 3,     // u64 sample position, then S16LE mono samples; t = the first sample
    AV_CLOCK = 4,   // no payload; t = the moment of sending (1 Hz)
    AV_STATS = 5,   // JSON, 1 Hz
    AV_EVENT = 6,   // JSON: size, control or thermal change, camera restart, going away
    AV_END = 7,     // JSON: why the stream ends (last record)
    AV_TYPE_MAX = 7,
};

#define AV_FLAG_SIZE_CHANGED 0x01   // JPEG: the first frame after a size change
#define AV_FLAG_LOST 0x01           // PCM: samples were lost before this chunk

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint16_t hdr_len;
    uint32_t len;
    uint32_t seq;
    uint64_t t_us;
} av_hdr_t;

// Writes the 24-byte header (hdr_len is always written as AV_HDR_LEN).
void av_hdr_encode(uint8_t out[AV_HDR_LEN], uint8_t type, uint8_t flags, uint32_t len, uint32_t seq,
                   uint64_t t_us);

// Reads a header from the first n bytes of in.
// Returns 1 with *h filled, 0 when more bytes are needed, -1 when the bytes are
// not a record header (bad magic, header length below 24, payload too big).
int av_hdr_decode(const uint8_t *in, size_t n, av_hdr_t *h);

// Sequence counters, one per record type.
typedef struct {
    uint32_t next[AV_TYPE_MAX + 1];
} av_seq_t;

void av_seq_init(av_seq_t *s);
// The sequence number for the next record of this type (then counts it).
uint32_t av_seq_take(av_seq_t *s, uint8_t type);

void av_put_u64(uint8_t *p, uint64_t v);
uint64_t av_get_u64(const uint8_t *p);

#ifdef __cplusplus
}
#endif
