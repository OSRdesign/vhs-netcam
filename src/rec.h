// Local recording probe: JPEG frames and microphone audio into one file on
// the microSD card (/sd/vhs-netcam-probe/rec-NNNN.vrec).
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

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int secs;        // 0: until stop
    int size;        // F0_SIZES index
    int q;
    int xclk;
    int fb;
    int fps;         // cap, 0: none
    int mic;         // 1: record the microphone too
    int rate;        // microphone sample rate
    int bs;          // card write size, bytes (multiple of 512)
    int ring_kb;     // PSRAM ring between the camera and the card writer
    int sync_s;      // fsync period, s (0: only at the end)
    bool wsrc_int;   // write from an internal DMA buffer (else straight from PSRAM)
} rec_args_t;

bool rec_start(const rec_args_t *a);
void rec_stop(void);
bool rec_running(void);
// True when name is the file being recorded now.
bool rec_is_file(const char *name);

#ifdef __cplusplus
}
#endif
