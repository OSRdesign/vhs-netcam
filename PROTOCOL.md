# The /av stream, version 1

`GET /av` carries picture, sound and the camera's clock in one TCP connection, so a deck can play them in step
and know how late each part arrives. `tools/vhsav.py` is a reference reader (standard-library Python), and
`tools/av_client.py` pulls a stream and checks it.

## Request

```
GET /av?size=XGA&q=12&fps=0&video=1&audio=1 HTTP/1.1
Authorization: Bearer <token>
```

| Option | Default | Meaning |
|--------|---------|---------|
| `size` | the stored size (XGA) | `QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA` |
| `q` | the stored quality (12) | JPEG quality 4 (best) to 63 |
| `fps` | 0 | a lower frame rate cap for this client, 0 to 30 (0: the camera's `fps_cap`) |
| `video`, `audio` | 1, 1 | 0 leaves that part out |

Refusals are JSON with a status: `409 busy` (another stream runs), `409 camera_busy` (a recording uses another
size or quality), `409 recording_too_large` (a recording above XGA runs), `400 size` / `q` / `fps` (bad
option), `400 size_unsupported`, `503 low_memory`,
`503 no_camera`, `401`/`429` (token).

## Response

```
HTTP/1.1 200 OK
Content-Type: application/x-vhs-av; version=1
Cache-Control: no-store
Connection: close
```

Then records until the camera or the client closes the connection. There is no chunked encoding and no length.

## Records

Each record is a 24-byte little-endian header and a payload:

| Offset | Type | Field |
|--------|------|-------|
| 0 | `char[4]` | magic `VHS1` |
| 4 | `u8` | type |
| 5 | `u8` | flags |
| 6 | `u16` | header length, 24 (a reader skips any bytes past 24, for later versions) |
| 8 | `u32` | payload length (a reader refuses more than 4 MiB) |
| 12 | `u32` | sequence number, counted per type from 0 |
| 16 | `u64` | time, microseconds since the camera started (`esp_timer`, one clock for everything) |

| Type | Name | Payload | Time |
|------|------|---------|------|
| 1 | HELLO | JSON, the stream's facts; always the first record | sending |
| 2 | JPEG | one JPEG frame | the frame's capture (the camera driver's frame-start stamp, minus `video_bias_us`) |
| 3 | PCM | `u64` sample position, then signed 16-bit little-endian mono samples | the first sample |
| 4 | CLOCK | none | sending, once a second |
| 5 | STATS | JSON, once a second | sending |
| 6 | EVENT | JSON, something changed | sending |
| 7 | END | JSON `{"reason": ...}`; the last record when the camera ends the stream | sending |

Flags: JPEG `0x01` = the first frame after a size change (or a start). PCM `0x01` = samples were lost before
this chunk (the position then jumps by the number lost).

A reader ignores record types it does not know.

### Picture

Only the newest frame is sent: when the network is slower than the camera, frames are skipped (counted in STATS
`skipped`), never queued. Sound is sent before pictures.

### Sound

16000 samples per second by default (`mic_rate` 16000 or 32000), mono, 512 samples per chunk. The sample position
counts every sample since the microphone started, lost ones included, so `position / rate` is a sound clock with
no drift from the timestamps. The time of a chunk comes from that position and the microphone's DMA completion
times (a minimum filter: the earliest the position could have been captured), so chunk times are spaced
by `512 / rate` seconds, with corrections of a few microseconds.

### Keeping picture and sound in step

Picture and sound times are on the same camera clock: play the frame whose time matches the sound's time. CLOCK
records let a deck measure the offset and drift between the camera's clock and its own; `av_client.py` reports
both, and how old picture and sound are when they arrive (on the F1 board about 60 ms for a frame and 17 ms for
sound, median). `video_bias_us` (a setting) shifts the picture times if a deck finds a constant offset.

### HELLO

```json
{"proto":1,"id":"a1b2c3","name":"VHS camera b2c3","fw":"0.1.0","sensor":"OV3660","boot_id":"...",
 "video":{"on":true,"size":"XGA","w":1024,"h":768,"quality":12,"fps_cap":20,"fps_max":27.8,"video_bias_us":0},
 "audio":{"on":true,"rate":16000,"channels":1,"format":"S16LE","block":512},
 "clock":{"unit":"us","source":"esp_timer","now":123456789}}
```

`boot_id` changes at every start of the camera: times from different boots are not comparable.

### STATS

`up`, `rssi`, `frames`, `skipped`, `fps`, `mbps` (this stream), `camera` (state), `cam_fps`, `cam_dropped`,
`audio_chunks`, `audio_dropped`, `audio_lost_samples`, `queue`, `heap_int`, `heap_int_low`, `psram`, `temp`,
`thermal`, `recording`.

### EVENT

| `event` | Fields |
|---------|--------|
| `size` | `size`, `w`, `h`, `quality` |
| `control` | `id`, `value` (a picture control changed) |
| `thermal` | `state` (`ok`, `throttled`, `paused`), `temp` |
| `camera` | `state` (`restarting` with `reason` `no_frames`, then `running`) |
| `recording` | `state` (`started` with `name`, `stopped` with `reason`) |

### END reasons

`stop` (the console's `stop`), `token_changed`, `reboot`. A stream that ends because the client went away
(`client_gone` on the console) has no END record.

## MJPEG

`GET /stream` sends the same frames as `multipart/x-mixed-replace;boundary=...` parts with `Content-Type:
image/jpeg` and `Content-Length`, for browsers and VLC. It has no sound and no times.
