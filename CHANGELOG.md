# Changelog

## 0.1.0 (F1)

The first camera firmware (F0 was a probe).

- `GET /av`: picture, 16 kHz mono sound and the camera's clock in one stream, every record stamped on one clock
  (PROTOCOL.md). `GET /stream` (MJPEG) and `GET /snapshot.jpg` for browsers and VLC.
- Pairing: hold BOOT 3 s for a 60-second window in which `POST /pair` hands out the token once. The token (128
  random bits) is kept in NVS; every other endpoint needs it.
- `/info`, `/status`, `/controls` (brightness, contrast, saturation, flip, mirror, white balance, exposure, gain and
  more; kept in NVS), `/settings`, `/reboot`.
- Recording to the microSD card (`/vhs-netcam/rec-NNNN.vrec`, the F0 format) over HTTP and the console, and the
  `/sd/list`, `/sd/get` (Range), `/sd/del` endpoints. A stream and a recording run together at XGA or smaller.
- Wi-Fi: up to 3 home networks typed over USB, the strongest in reach is joined; the camera's own network
  (`VHS-CAM-XXXX`, WPA2) when none was joined within 30 s, or always with `mode ap`. mDNS `vhs-cam-xxxx.local`,
  service `_vhs-cam._tcp`.
- Defaults from the F0 measurements: XCLK 20 MHz, JPEG quality 12, XGA, at most 20 frames per second.
- Camera watchdog: no frame for 4 s restarts the camera.
- Fixed the F0 fault "no frames after camera and microphone ran together, until reset": the camera driver left its
  old DMA channel selected to the camera; the firmware now clears it before every start and after every stop.
- Thermal guard: 65 C halves the frame rate, 70 C pauses the camera and stops a recording, below 62 C it resumes.
- Wi-Fi and lwIP buffers moved to PSRAM: internal RAM free while streaming went from 3-8 KB (F0) to about 100 KB.
- LED: pairing, in use, joining, no network.
- Console lines start with `NC` (F0: `F0`).
