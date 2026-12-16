# vhs-netcam

Network camera firmware for [VHS](https://github.com/OSRdesign/cyberdeck-zero-apps/tree/main/apps/vhs), the
CyberdeckZero video app, on a **Seeed XIAO ESP32S3 Sense**.

**Version 0.1.0 (step F1).** The camera streams picture and sound to a deck on the same Wi-Fi network, serves a
plain MJPEG stream and snapshots to any browser or VLC, and records to its microSD card. It needs a pairing
token for everything; the token is handed out only while the BOOT button opens a pairing window.

The client is the VHS app in [OSRdesign/cyberdeck-zero-apps](https://github.com/OSRdesign/cyberdeck-zero-apps)
(app `vhs`); VHS 0.9.0 is the first version with network camera support. Any other client can use the endpoints
below and [PROTOCOL.md](PROTOCOL.md).

- `GET /av`: one stream with the JPEG frames, 16 kHz mono sound and the camera's clock, each record stamped with
  the camera's time in microseconds (format in [PROTOCOL.md](PROTOCOL.md)).
- `GET /stream` (MJPEG) and `GET /snapshot.jpg` for browsers, VLC and `curl`.
- Picture controls (brightness, flip, mirror, white balance, exposure and more), settings, recording, and the
  card's recordings over HTTP.
- Home Wi-Fi (up to 3 networks, typed once over USB), or the camera's own network when none is in reach.
- A watchdog restarts the camera when frames stop; a thermal guard halves the frame rate at 65 C and pauses the
  camera at 70 C.

The console prints one line per event, `NC <kind> key=value ...`; `tools/f0_table.py` turns a saved log into
tables. F0, the probe firmware that measured the board, is in the git history (commits `a28a2c8`, `2bce079`).

## Hardware

| Part | Notes |
|------|-------|
| Seeed XIAO ESP32S3 Sense | 8 MB flash, 8 MB octal PSRAM; camera board with the OV3660 (the OV5640 and OV2640 are detected too) |
| U.FL antenna | **Fit it.** |
| Heat sink | Fit it: an HD stream warms the chip to about 60 C |
| microSD card | FAT32 (SDHC). Never formatted by the firmware |
| USB-C data cable | Power, flashing and the console |

Pins (`src/config.h`): camera as Seeed's map (XCLK 10, SDA 40, SCL 39, D0-D7 15 17 18 16 14 12 11 48, VSYNC 38,
HREF 47, PCLK 13); PDM microphone clock 42, data 41; card SPI SCK 7, MISO 8, MOSI 9, CS 21; LED 21 (lit when
low); BOOT button 0.

## Build (Windows)

Needs git and **pioarduino's PlatformIO Core 6.2.0 or newer** (`pio --version` prints
`PlatformIO Core, version 6.2.0` or later). The pinned platform refuses older cores. Install it with the
[pioarduino IDE](https://marketplace.visualstudio.com/items?itemName=pioarduino.pioarduino-ide) extension for
VS Code, or from a terminal:

```powershell
curl.exe -fsSL -o get-platformio.py https://raw.githubusercontent.com/pioarduino/pioarduino-core-installer/pioarduino/get-platformio.py
python get-platformio.py
```

Run `pio` from PowerShell or cmd, with git on the PATH (the platform checks for it at every run, flashing
included). If `git --version` fails in that window, add it for the session:

```powershell
$env:Path += ';C:\Program Files\Git\cmd'
```

Not from Git Bash: ESP-IDF's tool installer refuses MSYS shells, and a first build there installs a broken tool
set.

All PlatformIO projects on the PC share `%USERPROFILE%\.platformio`. A project pinned to another pioarduino
release swaps the toolchain, esptool and SCons for its own versions when it builds. Never run two `pio` commands at
once, uploads included. Optional: to keep this project's tools apart, set `PLATFORMIO_CORE_DIR` to a folder of
its own before every `pio` command.

The first build downloads the pinned platform, ESP-IDF 5.5.6, the toolchain and the components (about 1.5 GB).
After a change in `src/` a build takes about 2 minutes. The build is free of warnings; keep it so.

```powershell
cd vhs-netcam
pio run
```

Pinned versions:

| What | Version | Where |
|------|---------|-------|
| PlatformIO Core | pioarduino 6.2.0 or newer | your install |
| PlatformIO platform | pioarduino `platform-espressif32` 55.03.313 | `platformio.ini` |
| ESP-IDF | 5.5.6 | brought by the platform |
| GCC (xtensa-esp-elf) | 14.4.0 (20261030) | brought by the platform |
| `espressif/esp32-camera` | 2.1.9 (pulls `espressif/esp_jpeg` 1.3.2) | `src/idf_component.yml`, `dependencies.lock` |
| `espressif/mdns` | 1.16.0 | `src/idf_component.yml`, `dependencies.lock` |

`sdkconfig.defaults` holds every setting that differs from ESP-IDF's defaults, with the reason next to it (Wi-Fi
and lwIP buffers in PSRAM, buffer counts, CPU 240 MHz, the camera's own options). The full `sdkconfig.*` is
generated at the first build and is not in git.

## Flash

In PowerShell, from the project folder, with git on the PATH (see Build).

1. Plug the XIAO into the PC. Find its port:
   ```powershell
   pio device list
   ```
   It is the entry with `VID:PID=303A:1001` ("USB JTAG/serial debug unit" or "USB Serial Device"), for example `COM7`.
2. Flash:
   ```powershell
   pio run -t upload --upload-port COM7
   ```
3. If the upload cannot connect ("No serial data received", "Failed to connect"): put the chip in download mode by
   hand. Hold the **B** (BOOT) button, press and release **R** (RESET), release **B**. (Or hold **B** while plugging
   the cable in.) Run `pio device list` again: the port number can change. Upload again, then press **R** once so
   the new firmware starts.

Flashing the app keeps what is stored in the board's NVS (networks, token, name, settings). `pio run -t erase`
removes all of it.

The build also writes a merged image for 0x0, `.pio\build\xiao_esp32s3_sense\firmware.factory.bin` (bootloader,
partition table, OTA data and app).

## First set-up

1. Open the console (below) and type `wifi add`: the network name and the password, neither shown.
2. Wait for `NC wifi state=connected ip=...`. The camera is also `vhs-cam-xxxx.local` (mDNS; `xxxx` is the end of
   its MAC address, see `info`).
3. Pair the deck: hold **BOOT** for 3 seconds (the LED blinks fast for 60 s), and let the deck send `POST /pair`
   in that time. It gets the token once; the window then closes. `token show` on the console prints it too.

## Console

```powershell
pio device monitor -p COM7
```

Opening the monitor does not reset the board (`monitor_dtr = 0`, `monitor_rts = 0`); type `info` to see where it
is. A program that opens the port with DTR or RTS set (some serial bridges and terminals do) resets the chip on
this USB port: close such programs, or let one program hold the port and send through it. `Ctrl+C` leaves the
monitor; `-f log2file` keeps a log for the tables.

| Command | Does |
|---------|------|
| `info`, `status`, `cam` | state, Wi-Fi, address, temperature, memory; the camera's counters (no secrets) |
| `wifi add` | store a home network: asks the name and the password, shows neither; up to 3, the strongest in reach is joined |
| `wifi list`, `wifi forget <slot>\|all`, `scan` | stored slots (no names), forget, which stored slots are in reach |
| `mode wifi\|ap` | home networks, or always the camera's own network (at the next start) |
| `ap address <a.b.c.1>`, `ap show` | the own network's address (private ranges only); its name and passphrase |
| `name <text>` | the camera's name (shown to decks, in mDNS) |
| `token show`, `token new` | print the token; make a new one (every deck must pair again; a running stream ends) |
| `pair`, `pair close` | open or close the pairing window, as BOOT held 3 s |
| `rec start [secs=0] [size=XGA] [q=12] [audio=1]`, `rec stop`, `rec` | record to the card |
| `sd info`, `sd ls`, `sd umount`, `sdsum <file>`, `sdrm <file>\|all` | the card and the recordings |
| `stats every=<s>`, `stats off`, `mem [mark]`, `tasks` | a status line every few seconds; memory (`mark`: the minimum counts from now); the least free stack of each task |
| `cam fault` | test: put the sensor in standby; the watchdog restarts it within about 4 s |
| `test nojoin`, `test temp <C>\|off`, `test dmafix on\|off` | test hooks: no join at the next start; a fake temperature for the thermal guard; the DMA fix (below) |
| `stop`, `reboot`, `help` | end streams, recording and downloads; restart |

### Wi-Fi (the network name and password are never shown, stored in git or logged)

The firmware has no network compiled in. `wifi add` keeps it in NVS (not encrypted: anyone with the board and a
USB cable can read the flash). Networks are added only over USB; `POST /settings` refuses them.

- The camera needs a **2.4 GHz** network. WPA2 and WPA3 personal work.
- At start it scans and joins the strongest stored network in reach (a hidden one is tried in turn).
- **Own network (fallback):** with no stored network, or when none was joined in the first 30 s after a start, the
  camera opens its own network `VHS-CAM-XXXX` (WPA2, a 12-character passphrase made on the board and kept in NVS;
  `ap show` prints both), at `10.44.0.1` by default, channel 6, at most 2 devices. It runs until the next start;
  restart the camera to try the home networks again. `mode ap` makes the own network permanent.
- Once joined, a lost network is joined again by itself (1, 2, 4, 8 s, then every 10 s); the fallback happens
  only in the first 30 s after a start.
- Wi-Fi power save is off while a stream runs, and on (min modem) otherwise.

## The LED

| Pattern | Means |
|---------|-------|
| Fast blink | pairing window open |
| On | a stream or a recording runs (the camera is in use) |
| Short blinks | joining a network |
| Slow blink | Wi-Fi is not up (neither joined nor own network) |
| Off | idle on a network (home or own) |

While the card is mounted (recording, downloads, `sd` commands, 15 s after the last use) pin 21 belongs to the
card and the LED flickers with card traffic.

## HTTP API

Every endpoint except `GET /` and `POST /pair` needs the token: `Authorization: Bearer <token>` (or `?t=<token>`,
which lands in browser history and logs: use it only for a browser or VLC). Only LAN addresses are served. A wrong
token answers `401`; another attempt within 1 s of a failure answers `429`. Errors are JSON:
`{"error":"<code>","message":"<text>"}`.

| Endpoint | Does |
|----------|------|
| `GET /` | a short text: what this is (no state, no token needed) |
| `GET /info` | id, name, firmware, protocol version, sensor, the sizes with their measured frame rates, the defaults, audio facts |
| `GET /status` | uptime, temperature (now, max), thermal state and limits, Wi-Fi, camera, microphone, card, memory, pairing, LED, recording, stream |
| `GET /controls`, `POST /controls` | picture controls with range and value; POST a flat JSON object, e.g. `{"vflip":1,"brightness":1}`: all checked first, all or nothing; kept in NVS |
| `GET /settings`, `POST /settings` | `name`, `mode`, `ap_address`, `size`, `quality`, `fps_cap`, `mic_rate`, `video_bias_us`; mode and address apply at the next start (`restart_needed`) |
| `POST /pair` | no token; answers `{"token","id","name"}` once while the pairing window is open, `403` otherwise |
| `POST /reboot` | restart |
| `GET /snapshot.jpg[?size=XGA&q=12]` | one JPEG (the next frame of a running stream, or a fresh start with 0.6 s for exposure) |
| `GET /stream[?size=XGA&q=12&fps=0]` | MJPEG (`multipart/x-mixed-replace`) for a browser, VLC or `curl` |
| `GET /av[?size=XGA&q=12&fps=0&video=1&audio=1]` | the multiplexed stream for decks ([PROTOCOL.md](PROTOCOL.md)) |
| `POST /rec/start[?secs=0&size=XGA&q=12&audio=1]`, `POST /rec/stop` | record to the card (`secs=0`: until stopped) |
| `GET /sd/list` | the recordings, sizes, free space |
| `GET /sd/get?f=rec-0001.vrec` | one recording; `Range: bytes=N-` (or `N-M`) answers `206` |
| `POST /sd/del?f=rec-0001.vrec` | delete one (`f=all`: every recording) |

Sizes: `QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA`. Defaults: XGA, quality 12, at most 20 frames per second
(`fps_cap`; `fps` on a stream lowers it for that client). XCLK is fixed at 20 MHz (24 MHz gives corrupt frames on
this board).

**One stream at a time** (`/stream` or `/av`): a second gets `409 busy`. A snapshot or a recording during a stream
must use the stream's size and quality (else `409 camera_busy`). A stream and a recording together run at XGA or
smaller; a larger one is refused with `409`. With less than 24 KB of internal memory free a new stream or
recording is refused with `503 low_memory`.

## Recording

Recordings go to `/vhs-netcam/rec-NNNN.vrec` on the card; nothing else on the card is opened or changed. A
recording needs at least 64 MB free. The camera copies each frame and the sound into a 2 MB PSRAM ring; a writer
task writes 32 KB at a time and syncs every 5 s, so a slow card write costs ring space, not frames. The console
prints `NC rec` every 10 s and `NC rec_end` and `NC rec_sum` (SHA-256 of what was written) at the end. Above 70 C
the recording stops with reason `over_temp`.

```powershell
$env:VHSNETCAM_TOKEN = '<token>'    # or --token
python tools\vrec_fetch.py --host <camera> list
python tools\vrec_fetch.py --host <camera> get rec-0001.vrec --sha256 <sha from rec_sum or sdsum>
python tools\vrec_convert.py rec-0001.vrec --info      # frames, gaps, audio, the END totals
python tools\vrec_convert.py rec-0001.vrec             # rec-0001.mkv: MJPEG + PCM, no re-encoding
python tools\vrec_convert.py rec-0001.vrec --mp4       # H.264 + AAC (ffmpeg on the PATH)
```

The `.vrec` layout (64-byte header, then 24-byte record headers and payloads) is in `src/rec.h`; it is unchanged
since F0.

## Robustness

- **Camera watchdog.** No frame for 4 s: the camera is closed and started again (the start resets the sensor).
  After 3 failures in a row it retries every 30 s (`camera` state `failed`); it never reboots the board by itself.
  `/av` clients get a `camera` EVENT.
- **The F0 "no frames until reset" fault** was the camera driver's stop: it frees its DMA channel but leaves the
  channel selected to the camera with its descriptor list armed. When the next start got another channel (the
  SD card's SPI bus or a microphone channel had come and gone in between), two channels followed the camera and
  no frame arrived again until a reset. The firmware clears such a leftover channel before every start and after
  every stop (`cam` shows `dma=<channel>`). `test dmafix off` brings the old behaviour back for a test. The
  microphone's channel is also made once at start and kept.
- **Thermal guard.** 65 C: the frame rate cap is halved. 70 C: the camera pauses (streams stay open with sound;
  a recording stops). Below 62 C it resumes. Reported in `/status`, as `NC thermal` lines and `/av` EVENTs.
- **Memory.** Wi-Fi and lwIP buffers live in PSRAM; at least 55 KB internal RAM stayed free in every mode tested
  (F0: 3 to 8 KB while streaming).

## F1 measurements

Board: XIAO ESP32S3 Sense, OV3660, heat sink, U.FL antenna, Wi-Fi RSSI about -46 dBm, room temperature. XGA
q12, `fps_cap` 20 (the default), 60 s per mode unless noted. "Min internal RAM" is the lowest free internal heap
during the mode (`mem mark` before it).

| Mode | Frames/s at the client | Mbit/s | Frames lost | Sound | Min internal RAM | Max chip temp |
|------|-----------------------|--------|-------------|-------|------------------|---------------|
| Idle, Wi-Fi joined | - | - | - | - | 130 KB | 46 C |
| XGA `/stream` (MJPEG) | 18.6 | 4.5 | 0 | - | 100 KB | 55 C |
| HD `/stream` (MJPEG) | 16.0 | 7.4 | 0 | - | 100 KB | 59 C |
| XGA `/av`, picture and sound | 18.1 | 4.5 | 0 | 0 samples lost | 100 KB | 59 C |
| XGA recording with sound | 18.5 (in the file) | 0.57 MB/s to the card | 0 | 0 lost | 63 KB | 51 C |
| XGA `/av` while recording XGA | 18.7 (stream), 18.5 (file) | 4.6 + 0.57 MB/s | 0 | 0 lost | 55 KB | 61 C |
| 10-minute soak, XGA `/av` | 19.4 | 4.8 | 0 (15 of 11600 skipped for a newer one) | 0 lost | 95 KB | 63 C |

- With `/av`, a frame reaches the PC about 60-70 ms after its capture (median; 98 ms at the 95th percentile) and
  sound 15-25 ms after its first sample. The sound clock matches 16000 samples per second to within 0.1 ppm
  (chunk times within 10 us), and the camera's clock and the PC's differ by about 10 ppm.
- The camera makes about 27.8 frames per second at XGA and 17.4 at HD; the default cap of 20 gives 18-19.
- F0 for comparison: 3 to 8 KB internal RAM free while streaming; 63 C after a 10-minute HD stream.

## Tests

```powershell
python tools\run_native_tests.py                       # the pure C code in src/core (gcc, clang or zig cc)
python -m unittest discover -s tools -p "test_*.py"    # the Python tools
python tools\check_cam.py --host <camera> --token-file <file> [--mdns]   # endpoint checks on a board
python tools\av_client.py --host <camera> --token-file <file> --secs 60 # pulls /av, checks sound and picture timing
```

## Security notes

- No credentials in the source, the repository or the binary. Networks are typed over USB and kept in NVS (not
  encrypted).
- The token is 128 random bits made on the board at the first start (the hardware random source, with its
  extra entropy source switched on before Wi-Fi starts) and kept in NVS. It is given over the network only by `POST /pair` while the BOOT button's
  60-second window is open, once. `token new` replaces it.
- There is no TLS: anyone on the same network who can see the traffic can read the token and the pictures. Use a
  network you trust, or the camera's own network.
- A token in a URL (`?t=`) lands in browser history and logs.
- The LED is on whenever a stream or a recording runs.

## Licence

MIT (see `LICENSE`). The dependencies keep theirs: ESP-IDF, `esp32-camera` and `mdns` are Apache-2.0.
