// The microSD card (SPI mode on the Sense board), for the local recording probe.
//
// Safety rules, enforced here:
// - the card is never formatted (a card without a FAT file system is reported
//   and left alone);
// - files outside /sd/vhs-netcam-probe/ are only listed (names and sizes), never
//   opened, written, renamed or deleted;
// - inside that folder only names the probe makes are accepted
//   (rec-NNNN.vrec, bench.bin), for writing, reading and deleting.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "report.h"

#ifdef __cplusplus
extern "C" {
#endif

// Mounts the card at /sd (SPI clock in kHz). Emits "F0 sd_mount" (and
// "F0 sd_info" on success). True when mounted.
bool sd_mount(int freq_khz);
// sdmmc=true: SD mode, 1 bit, on the S3's SDMMC host (same pins; an experiment
// beside the SPI mode the board is wired and documented for).
bool sd_mount_mode(int freq_khz, bool sdmmc);
void sd_unmount(void);
bool sd_mounted(void);
// "F0 sd_info": card type, name, size, file system, cluster, free space.
void sd_emit_info(void);
// Lists the root (root=true) or the probe folder: "F0 sd_ls" per entry
// (name, size, dir) and "F0 sd_ls_end". The root is listed, never read.
void sd_list(bool root);

// True for a probe file name (rec-NNNN.vrec or bench.bin).
bool sd_name_ok(const char *name);
// "/sd/vhs-netcam-probe/<name>"; false when the name is not a probe name.
bool sd_probe_path(const char *name, char *path, size_t cap);
// Creates the probe folder when missing. False when it cannot be made.
bool sd_ensure_dir(void);
// Next free rec-NNNN.vrec name.
bool sd_next_rec_name(char *name, size_t cap);
// Deletes one probe file, or every probe file with "all". Emits "F0 sd_rm".
int sd_rm(const char *name);
// The probe folder as JSON (for /sd/list). Returns a malloc'd string or NULL.
char *sd_list_json(void);

// One background job at a time: a benchmark or a checksum.
typedef struct {
    int mib;              // file size per run, MiB
    long bs[8];           // write/read call sizes, bytes
    int n_bs;
    bool src_int;         // from an internal DMA-capable buffer
    bool src_psram;       // from a PSRAM buffer
    bool read;            // read the file back too
} sdbench_args_t;

bool sd_bench_start(const sdbench_args_t *a);
bool sd_sum_start(const char *name);
bool sd_job_busy(void);
void sd_stop(void);

// A DMA-capable internal buffer when one is free, else PSRAM (*internal says
// which). 4-byte aligned.
void *sd_alloc_io(size_t size, bool *internal);

#ifdef __cplusplus
}
#endif
