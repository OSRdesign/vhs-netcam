# vhs-netcam

Network camera firmware for [VHS](https://github.com/OSRdesign/cyberdeck-zero-apps/tree/main/apps/vhs), the
CyberdeckZero video app, on a **Seeed XIAO ESP32S3 Sense**.

**This is step F0: a probe firmware.** It is not the camera yet. It measures, on the real board, what the plan
left open, and prints the results over USB serial:

- the camera's JPEG frame rate and frame size for each picture size, JPEG quality and XCLK;
- memory use (internal RAM and PSRAM) at each step;
- the chip's temperature over time;
- Wi-Fi throughput: an MJPEG-over-HTTP stream, a raw TCP send to a listener on the deck, and an HTTP "blast";
- the PDM microphone: level, DC offset, the real sample rate, overruns.

Every result is one line, `F0 <kind> key=value ...`, so a saved console log turns into tables with
`tools/f0_table.py`.

## Hardware

| Part | Notes |
|------|-------|
| Seeed XIAO ESP32S3 Sense | 8 MB flash, 8 MB octal PSRAM; camera board with the OV3660 (the OV5640 and OV2640 are detected too) |
| U.FL antenna | **Fit it.** The Wi-Fi numbers mean little without it |
| Heat sink | Fit it for the temperature runs |
| USB-C data cable | Power, flashing and the console |

Pins (`src/config.h`): camera as Seeed's map (XCLK 10, SDA 40, SCL 39, D0-D7 15 17 18 16 14 12 11 48, VSYNC 38,
HREF 47, PCLK 13); PDM microphone clock 42, data 41; LED 21 (lit when low), on while the camera runs.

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
release (55.03.39, for example) swaps the toolchain, esptool and SCons for its own versions when it builds, and
this project swaps them back on its next build (a few minutes). Never run two `pio` commands at once, uploads
included: they delete each other's tools half way.

The first build downloads the pinned platform, ESP-IDF 5.5.6, the toolchain and the camera component
(about 1.5 GB); it took 45 minutes here, downloads and full compile. After a change in `src/` a build takes about
2 minutes.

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

The build also writes a merged image for 0x0, `.pio\build\xiao_esp32s3_sense\firmware.factory.bin` (bootloader,
partition table, OTA data and app). Published `release/` images come with F1.

## Console

```powershell
pio device monitor -p COM7
```

Opening the monitor does not reset the board (`monitor_dtr = 0`, `monitor_rts = 0`); type `info` to see where it
is. `Ctrl+C` leaves the monitor. To keep a log for the tables, add `-f log2file`; the monitor writes
`platformio-device-monitor-*.log` in the project folder (`.gitignore` keeps it out of git):

```powershell
pio device monitor -p COM7 -f direct -f log2file
```

Type `help` for the commands:

| Command | Does |
|---------|------|
| `info` | firmware, Wi-Fi state, address, signal, temperature, memory, the stream URLs with the token |
| `wifi add` | store the home network (see below) |
| `wifi forget`, `wifi ps none\|min`, `wifi` | erase it; Wi-Fi power save (`none` is the probe's default); state |
| `sweep [secs=10] [xclk=20] [sizes=all] [q=10,12,15] [fb=2] [warm=1000]` | frame rate for every size x quality x XCLK |
| `soak [min=10] [size=HD] [q=12] [xclk=20] [every=5]` | camera running; a line every `every` seconds with fps and temperature |
| `mic [secs=5] [rate=16000]` | microphone level each second (`secs=0`: until `stop`); runs beside the camera |
| `tcp host=<deck address> [port=5001] [secs=10]` | send to a TCP listener on the deck |
| `stats every=<s>` / `stats off` | a status line (temperature, memory, signal) every few seconds |
| `mem`, `stop`, `reboot` | memory line; end what runs; restart |
| `sd mount [khz=20000] [mode=spi\|sdmmc]`, `sd info`, `sd ls [/]`, `sd umount` | the microSD card (see below) |
| `sdbench [mib=8] [bs=4096,16384,32768,65536] [src=int\|psram\|both] [read=1]` | sequential write and read speed, per call size and source buffer |
| `rec [secs=300] [size=HD] [q=12] [xclk=20] [fps=0] [mic=1] [rate=16000] [bs=32768] [ring=2048] [sync=5] [wsrc=int\|psram]` | record JPEG frames and the microphone to the card |
| `sdsum <file>`, `sdrm <file>\|all` | SHA-256 of a probe file (read back from the card); delete probe files |

Sizes: `QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA` (or `1280x720`), or `all`.

### Wi-Fi set-up (the network name and password are never shown, stored in git or logged)

The firmware has no network compiled in. Type it once; it is kept in the board's flash (NVS) and survives
restarts and re-flashing of the app (`pio run -t erase` or `wifi forget` removes it).

```
> wifi add
Typing is not shown at the next two prompts. Enter alone cancels.
Network name (SSID):          <- type the network name, Enter (nothing appears)
Name: 9 characters.
Password:                     <- type the password, Enter (nothing appears)
Saved. Joining the network: wait for the wifi line that says connected.
F0 wifi state=connecting
F0 wifi state=connected ip=192.168.1.57 rssi=-54 ch=6 join_ms=2380 ps=none
F0 http ip=192.168.1.57 token=...
  Stream:   http://192.168.1.57/stream?t=...&size=SVGA&q=12
```

- The board does not echo either prompt, so neither appears on screen or in a monitor log. Use a terminal without
  local echo (`pio device monitor` has none; in PuTTY leave "Local echo" on Auto/off).
- Never put the password in a command line, a script, a file or a chat. `tools/f0_table.py` refuses to send `wifi`
  commands for that reason.
- The camera needs a **2.4 GHz** network (the ESP32-S3 has no 5 GHz). WPA2 and WPA3 personal work; open networks
  are not accepted by the prompt.
- If it fails, the line says why: `hint=network_not_found:...` (name, 2.4 GHz, antenna) or `hint=check_password`.
  It retries by itself; `wifi add` again to correct it.

### HTTP endpoints (after Wi-Fi is up)

Each needs the **per-boot token** printed by `info` (`?t=<token>`, or `Authorization: Bearer <token>`), and only
LAN addresses are served. The token changes at every start. It is a probe safeguard, not the final pairing.

| URL | Does |
|-----|------|
| `/stream?t=..&size=SVGA&q=12[&xclk=20][&fps=0][&secs=0]` | MJPEG (`multipart/x-mixed-replace`) for a browser, VLC or `curl`; `fps` caps the rate, `secs` ends it; prints `F0 stream` every 5 s and `F0 stream_end` |
| `/snapshot.jpg?t=..&size=UXGA&q=12` | one JPEG |
| `/blast?t=..&secs=10` | filler bytes as fast as possible (throughput without the camera) |

| `/sd/list?t=..` | the probe folder on the card, JSON |
| `/sd/get?t=..&f=rec-0001.vrec` | one probe file, with `Content-Length`; `Range: bytes=N-` resumes (`206`) |
| `POST /sd/del?t=..&f=rec-0001.vrec` | delete one probe file (`f=all`: every one) |

One camera user at a time: a stream, snapshot, sweep, soak or recording gets `409` while another runs.

### microSD recording probe

The Sense board's card slot is wired for SPI: SCK 7, MISO 8, MOSI 9, **CS 21 (the user LED's pin)**. While the
card is mounted the LED belongs to the card (it flickers with card traffic) and is no camera light.

- `sd mount` mounts the card at 20 MHz. It **never formats**: a card without a FAT file system is reported
  (`hint=no_fat_filesystem_not_formatting`) and left alone. FAT32 (SDHC) cards were tested; exFAT is not built in.
- The probe writes only inside `/vhs-netcam-probe/`, and only the names it makes (`rec-NNNN.vrec`, `bench.bin`);
  `sd ls /` lists the root's names and sizes without opening anything.
- `rec` writes one `.vrec` file: a 64-byte header, then records of a 24-byte header (type `JPEG`/`PCM `/`END `,
  size, capture time in microseconds, sequence, aux) and the payload. The layout is in `src/rec.h`. The camera
  loop copies each frame into a 2 MB PSRAM ring; a writer task copies 32 KB at a time into an internal DMA buffer
  and writes it to the card, so a slow card write costs ring space, not frames. `F0 rec` lines every 5 s;
  `F0 rec_end`, `F0 rec_end2` and `F0 rec_sum` (the SHA-256 of what was written) at the end. Recording stops by
  itself above 70 C.
- Fetch a recording over Wi-Fi and check it:
  ```powershell
  python tools\vrec_fetch.py --host <camera> --token <token> list
  python tools\vrec_fetch.py --host <camera> --token <token> get rec-0001.vrec --sha256 <sha from rec_sum or sdsum>
  ```
- Turn it into a video (ffmpeg on the PATH, or in WSL, for the seek index and for MP4; the MKV itself is written
  in Python):
  ```powershell
  python tools\vrec_convert.py rec-0001.vrec --info      # frames, gaps, audio, the END totals
  python tools\vrec_convert.py rec-0001.vrec             # rec-0001.mkv: MJPEG + PCM, no re-encoding
  python tools\vrec_convert.py rec-0001.vrec --mp4       # rec-0001.mp4: H.264 + AAC
  ```
- `sd mount mode=sdmmc` tries the S3's SD host in 1-bit mode on the same pins. A card that was used in SPI mode
  since power-up only answers SPI: unplug the board first.

## The F0 measurements (about 30 minutes with the owner)

Open the monitor with `-f log2file`, then:

1. **Start:** `info` (sensor not yet started; memory at boot), then `wifi add` once.
2. **Frame rates** (about 6 min): `sweep`. Every size, qualities 10, 12 and 15, XCLK 20 MHz, 10 s each.
3. **XCLK** (about 4 min): `sweep xclk=10,16,24 q=12 secs=5`.
4. **Microphone:** `mic secs=10`, talk and clap near the board for a few seconds, then stay quiet.
5. **Raw TCP to the deck:** on the deck `nc -l 5001 > /dev/null` (traditional netcat: `nc -l -p 5001 > /dev/null`),
   then on the console `tcp host=<deck address> secs=10`.
6. **MJPEG stream to the deck**, without decoding cost on the deck:
   `curl -s -o /dev/null "http://<camera>/stream?t=<token>&size=HD&q=12&secs=30"`; repeat with `size=SVGA` and
   `size=UXGA`. Also once in a browser on the PC to see the picture. For camera and microphone together, start
   `mic secs=0` first, then `stop` at the end.
7. **Heat:** `soak min=10` (camera only), or a 10-minute stream (`&secs=600`) with `stats every=30`.
8. **Tables:**
   ```powershell
   python tools\f0_table.py platformio-device-monitor-XXXX.log          # plain text
   python tools\f0_table.py platformio-device-monitor-XXXX.log --md     # Markdown for the report
   python tools\f0_table.py platformio-device-monitor-XXXX.log --csv f0-csv
   ```

`tools/f0_table.py` can also capture by itself (close the monitor first; it needs pyserial, which PlatformIO's
Python has):

```powershell
& $env:USERPROFILE\.platformio\penv\Scripts\python.exe tools\f0_table.py --port COM7 --send sweep --until sweep_end --log f0-sweep.log
```

### What the lines mean

| Kind | Key fields |
|------|-----------|
| `boot` | `fw`, `idf`, `rev`, `flash_mb`, `psram_mb`, `id` (MAC tail), `reset`, `temp` |
| `sensor` | `ok`, `sensor`, `pid`, `max` (largest size), `init_ms`, memory after the start |
| `fps` | `fps` (frames per wall second), `fps_ts` (from the frames' own timestamps), `kb_avg/min/max` (KiB per JPEG), `mbps` (the stream's bit rate at that fps), `iv_ms/iv_sd/iv_max` (frame interval, its spread, the longest), `bad` (not a whole JPEG), `wrong` (wrong size), `fails` (no frame), `temp`, `heap_int`, `psram` (KiB free) |
| `mic` / `mic_end` | `got` (samples that second), `rate_meas`, `rms_dbfs` (DC removed; a full-scale sine is -3.0), `peak_dbfs`, `dc`, `clipped`, `ovf` (DMA overruns), `rd_err` |
| `tcp`, `blast` (+ `_sec`) | `mbps`, `bytes`, `reason`, `rssi`, `ch`, `ps` |
| `stream` / `stream_end` | `fps`, `mbps`, `kb_avg`, `grab_ms` (waiting for a frame), `send_ms` / `send_max` (sending one), `rssi`, `temp` |
| `soak` / `soak_end` | `t`, `fps`, `temp` / `temp_first`, `temp_last`, `temp_max` |
| `mem` | `heap_int`, `heap_int_min` (lowest since boot), `heap_int_big` (largest block), `psram*` (KiB) |
| `wifi` | `state`, `reason`, `hint`, `ip`, `rssi`, `ch`, `join_ms` |

`temp` is the chip's internal sensor (the die), not the case.

## Tests

```powershell
python tools\run_native_tests.py                       # the pure C code in src/core (gcc, clang or zig cc)
python -m unittest discover -s tools -p "test_*.py"    # tools/f0_table.py
```

## Security notes

- No credentials in the source, the repository or the binary. The network is typed over USB and kept in NVS
  (not encrypted: anyone with the board and a USB cable can read the flash).
- The probe's HTTP server answers LAN addresses only and needs the per-boot token; there is no TLS. A token in a URL
  lands in browser history: it dies at the next restart.
- The LED is on whenever the camera runs.

## Licence

MIT (see `LICENSE`). The dependencies keep theirs: ESP-IDF and `esp32-camera` are Apache-2.0.
