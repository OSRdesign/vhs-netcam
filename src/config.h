// Board pins and probe defaults: Seeed XIAO ESP32S3 Sense.
#pragma once

#define FW_NAME "vhs-netcam"
#define F0_PROTO 1          // version of the "F0 ..." line format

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

// User LED, lit when the pin is low. Shared with the microSD card's CS (no card in F0).
#define LED_PIN        21

// Probe defaults (each one can be changed per command)
#define DEF_XCLK_MHZ   20
#define DEF_QUALITY    12
#define DEF_FB_COUNT   2
#define DEF_SWEEP_SECS 10
#define DEF_WARM_MS    1000
#define DEF_MIC_RATE   16000
#define DEF_REPORT_S   5      // soak and stream report period

// Settings kept in flash (NVS namespace). Only the Wi-Fi network is stored.
#define NVS_NS         "vhsnetcam"
