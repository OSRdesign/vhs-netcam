// Local recording: JPEG frames and microphone sound into one file on the
// microSD card (/sd/vhs-netcam/rec-NNNN.vrec). The frames come from the
// camera service, so a stream can run beside a recording (both at the same
// size, up to REC_STREAM_MAX_SIZE).
//
// File format "VHSREC1" (little-endian, append-only, byte-exact framing):
//   file header, 64 bytes:
//     0  char[8] "VHSREC1\0"     8  u32 header size (64)   12 u32 version (1)
//     16 u16 width   18 u16 height   20 u8 JPEG quality   21 u8 XCLK MHz
//     22 u16 0       24 u32 audio rate (0: no audio)   28 u16 channels (1)
//     30 u16 bits (16)   32 u64 start time (esp_timer us)   40 char[16] firmware
//     56 u64 0
//   then records, each a 24-byte header and its payload:
//     0 char[4] type: "JPEG" (one frame), "PCM " (S16LE mono samples),
//                     "END " (text: key=value totals, last record)
//     4 u32 payload bytes   8 u64 time (esp_timer us: the frame's capture time,
//     or the first sample's)   16 u32 sequence (per type)   20 u32 aux
//     (JPEG: width << 16 | height; PCM: sample count)
// tools/vrec_convert.py turns a file into MKV (or MP4).
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "jsonw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int secs;       // 0: until stopped
    int size;       // F0_SIZES index; -1: the default (or what a stream uses)
    int quality;    // -1: the default
    bool audio;
} rec_opts_t;

typedef struct {
    int status;            // HTTP status
    const char *code;
    const char *message;
} rec_refusal_t;

void rec_init(void);
// Starts a recording; the file name goes to name (16 bytes).
bool rec_start(const rec_opts_t *o, char *name, size_t cap, rec_refusal_t *why);
void rec_stop(void);
void rec_stop_reason(const char *reason);
bool rec_running(void);
// True when name is the file being recorded now.
bool rec_is_file(const char *name);
// The "recording" object of /status and /rec answers.
void rec_status_json(jw_t *w);

#ifdef __cplusplus
}
#endif
