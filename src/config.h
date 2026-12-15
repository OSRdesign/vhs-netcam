// Board pins and firmware defaults: Seeed XIAO ESP32S3 Sense.
#pragma once

#define FW_NAME "vhs-netcam"
#define REPORT_PROTO 2      // version of the console's "NC ..." line format (the F0 probe was 1)

// Camera connector (Seeed's pin map; the same as CAMERA_MODEL_XIAO_ESP32S3 in
// Espressif's Arduino CameraWebServer example). No power-down or reset line.
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK   10
#define CAM_PIN_SIOD   40
#define CAM_PIN_SIOC   39
#define CAM_PIN_D7     48   // Y9
#define CAM_PIN_D6     11   // Y8
#define CAM_PIN_D5     12   // Y7
#define CAM_PIN_D4     14   // Y6
#define CAM_PIN_D3     16   // Y5
#define CAM_PIN_D2     18   // Y4
#define CAM_PIN_D1     17   // Y3
#define CAM_PIN_D0     15   // Y2
#define CAM_PIN_VSYNC  38
#define CAM_PIN_HREF   47
#define CAM_PIN_PCLK   13

// PDM microphone on the Sense board
#define MIC_PIN_CLK    42
#define MIC_PIN_DATA   41

// BOOT button (GPIO0, low when pressed). Held at a reset it enters the ROM
// download mode; while the firmware runs it opens the pairing window.
#define BTN_PIN        0

// User LED, lit when the pin is low. Shared with the microSD card's CS: while
// the card is mounted the SPI driver owns the pin and the LED shows card
// traffic (lit while CS is low), not the patterns.
#define LED_PIN        21

// microSD slot on the Sense board, SPI mode (Seeed's pin map; J3 bridged as
// shipped). No overlap with the camera or the microphone pins.
#define SD_PIN_SCK     7
#define SD_PIN_MISO    8
#define SD_PIN_MOSI    9
#define SD_PIN_CS      21
#define SD_MOUNT_POINT "/sd"
#define SD_KHZ         20000  // F0b: 26 and 40 MHz failed with the tested card
// The only folder the firmware writes to; files outside it are never opened,
// renamed or deleted (the F0 probe's folder vhs-netcam-probe is left alone).
#define SD_REC_DIR     "vhs-netcam"
#define SD_IDLE_UNMOUNT_S 15  // the card is unmounted this long after its last use

// Camera. F0 measured XCLK 24 MHz giving corrupt JPEGs (10x the size, bad
// data): the firmware never uses it. 20 MHz is the fastest clean clock.
#define CAM_XCLK_MHZ   20
#define CAM_FB_COUNT   2
#define CAM_SLOTS      4      // PSRAM frame slots shared by the stream, the recorder and snapshots
#define CAM_WATCHDOG_RETRY_S 30   // after a failed restart, try again this often

// Defaults (settings can change them; see store.h)
#define DEF_SIZE       "XGA"  // 1024x768, binned: 27.8 fps, about 31 KB a frame at q12 (F0)
#define DEF_QUALITY    12
#define DEF_FPS_CAP    20     // N4: "fastest up to 20 fps"
#define DEF_MIC_RATE   16000
#define DEF_AP_ADDR    "10.44.0.1"   // N14
#define DEF_FALLBACK_S 30     // N9: own network when no stored network joined within this
#define AP_MAX_CLIENTS 2
#define WIFI_SLOTS     3      // stored home networks

// Streaming while recording: allowed up to this size (F1 board test: RAM and card speed).
#define REC_STREAM_MAX_SIZE "XGA"
// Streams and recordings are refused below this much free internal RAM.
#define MIN_FREE_INTERNAL (24 * 1024)

// Thermal guard (the chip's own sensor). Throttle halves the frame-rate cap;
// pause stops the camera (streams keep sound, a recording ends) until resume.
#define TH_THROTTLE_C  65.0f
#define TH_PAUSE_C     70.0f
#define TH_RESUME_C    62.0f
#define TH_HYST_C      3.0f

// Pairing (report 066, 5.2)
#define PAIR_HOLD_MS   3000
#define PAIR_WINDOW_MS 60000

// /av stream
#define AV_AUDIO_RING_CHUNKS 64     // 2 s of 512-sample chunks
#define AV_SEND_TIMEOUT_S 3         // a send blocked this long ends the client

// Settings kept in flash (NVS namespace).
#define NVS_NS         "vhsnetcam"
