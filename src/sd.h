// The microSD card (SPI mode on the Sense board), for local recordings.
//
// Safety rules, enforced here:
// - the card is never formatted (a card without a FAT file system is reported
//   and left alone);
// - only the folder /sd/vhs-netcam/ is used, and in it only names the firmware
//   makes (rec-NNNN.vrec), for writing, reading and deleting. Nothing else on
//   the card is opened, listed, renamed or deleted (the F0 probe's folder
//   vhs-netcam-probe included).
//
// The card is mounted on demand (a recording, a download, a listing) and
// unmounted SD_IDLE_UNMOUNT_S after its last use, so the LED (which shares
// GPIO21 with the card's CS) shows its patterns again.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void sd_init(void);
// Mounts when needed and counts a user. False (and *err, a short reason) when
// the card cannot be used.
bool sd_acquire(const char **err);
void sd_release(void);
bool sd_mounted(void);
// Unmounts now (console). False when a user holds the card.
bool sd_unmount_now(void);

// True for a recording's name: rec-NNNN.vrec.
bool sd_name_ok(const char *name);
// "/sd/vhs-netcam/<name>"; false when the name is not a recording's name.
bool sd_path(const char *name, char *path, size_t cap);
// Creates the folder when missing (the card must be acquired).
bool sd_ensure_dir(void);
// Next free rec-NNNN.vrec name (the card must be acquired).
bool sd_next_rec_name(char *name, size_t cap);
// Free space in bytes (the card must be acquired); 0 when unknown.
uint64_t sd_free_bytes(void);
// Deletes one recording, or every one but the current with "all". Returns the count.
int sd_rm(const char *name);
// The folder as JSON (for /sd/list): {"dir","files":[{name,size,recording}],
// "free_mb","total_mb"}. A malloc'd string, or NULL with *err set.
char *sd_list_json(const char **err);
// Console: the card's facts, and the folder.
void sd_emit_info(void);
void sd_list(void);

// SHA-256 of one recording in the background ("NC sdsum" line).
bool sd_sum_start(const char *name);
bool sd_job_busy(void);
void sd_stop(void);

// A DMA-capable internal buffer when one is free, else PSRAM (*internal says
// which). 4-byte aligned.
void *sd_alloc_io(size_t size, bool *internal);

#ifdef __cplusplus
}
#endif
