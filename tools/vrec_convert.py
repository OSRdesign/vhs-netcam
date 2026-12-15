#!/usr/bin/env python3
"""Turn a vhs-netcam recording (.vrec, from the probe's `rec` command) into a
playable video.

    python tools/vrec_convert.py rec-0001.vrec            # rec-0001.mkv: MJPEG + PCM, no re-encoding
    python tools/vrec_convert.py rec-0001.vrec --mp4      # rec-0001.mp4: H.264 + AAC (needs ffmpeg)
    python tools/vrec_convert.py rec-0001.vrec --info     # statistics only (add --json for JSON)
    python tools/vrec_convert.py rec-0001.vrec --probe    # convert, then show ffprobe's view

The MKV is written here, in Python, with every frame at its own capture time
(the camera's frame rate varies) and the audio as 16-bit PCM. When ffmpeg is
found (on the PATH, or inside WSL as `wsl ffmpeg`), the MKV is passed through
`ffmpeg -c copy` once more to add a seek index; --mp4 re-encodes with it.

The .vrec format (little-endian, append-only):
  64-byte header: "VHSREC1\\0", u32 header size, u32 version, u16 width,
  u16 height, u8 quality, u8 xclk, u16 0, u32 audio rate (0: none),
  u16 channels, u16 bits, u64 start (us), char[16] firmware, u64 0.
  Records: char[4] type ("JPEG", "PCM ", "END "), u32 payload size,
  u64 time (us, the camera's clock), u32 sequence, u32 aux, then the payload.
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys

MAGIC = b"VHSREC1\x00"
HDR = struct.Struct("<8sIIHHBBHIHHQ16sQ")
REC = struct.Struct("<4sIQII")
assert HDR.size == 64 and REC.size == 24


class VrecError(Exception):
    pass


def read_vrec(path):
    """Header dict, record list and problems. Records hold the payload's offset, not the data."""
    size = os.path.getsize(path)
    recs = []
    problems = []
    end_text = None
    with open(path, "rb") as f:
        raw = f.read(HDR.size)
        if len(raw) < HDR.size or not raw.startswith(MAGIC):
            raise VrecError("not a vhs-netcam recording (no VHSREC1 header)")
        (_, hsize, version, w, h, q, xclk, _, rate, ch, bits, t0, fw, _) = HDR.unpack(raw)
        if version != 1:
            raise VrecError(f"version {version} is not known")
        header = {"width": w, "height": h, "quality": q, "xclk": xclk, "audio_rate": rate,
                  "channels": ch, "bits": bits, "start_us": t0,
                  "firmware": fw.split(b"\x00")[0].decode("ascii", "replace")}
        pos = hsize
        f.seek(pos)
        while pos < size:
            raw = f.read(REC.size)
            if len(raw) < REC.size:
                problems.append(f"cut record header at byte {pos}")
                break
            typ, length, t_us, seq, aux = REC.unpack(raw)
            if typ not in (b"JPEG", b"PCM ", b"END "):
                problems.append(f"unknown record type {typ!r} at byte {pos}: stopped")
                break
            if pos + REC.size + length > size:
                problems.append(f"cut {typ.decode().strip()} record at byte {pos}")
                break
            if typ == b"END ":
                end_text = f.read(length).decode("ascii", "replace")
            else:
                f.seek(length, os.SEEK_CUR)
                recs.append((typ, pos + REC.size, length, t_us, seq, aux))
            pos += REC.size + length
        if end_text is None:
            problems.append("no END record (the recording did not finish cleanly)")
    return header, recs, end_text, problems


def stats(header, recs, end_text, problems, path):
    vid = [r for r in recs if r[0] == b"JPEG"]
    aud = [r for r in recs if r[0] == b"PCM "]
    out = {"file": os.path.basename(path), "bytes": os.path.getsize(path), "header": header,
           "frames": len(vid), "problems": problems}
    if end_text:
        out["end"] = dict(kv.split("=", 1) for kv in end_text.split() if "=" in kv)
    if vid:
        ts = [r[3] for r in vid]
        span = (ts[-1] - ts[0]) / 1e6
        ivs = sorted(b - a for a, b in zip(ts, ts[1:]))
        base = ivs[len(ivs) // 10] if ivs else 0          # a low percentile: the sensor's own interval
        missed = sum(max(0, round(iv / base) - 1) for iv in ivs) if base else 0
        sizes = [r[2] for r in vid]
        seq = [r[4] for r in vid]
        out["video"] = {
            "duration_s": round(span, 3),
            "fps": round((len(vid) - 1) / span, 2) if span > 0 else 0,
            "kb_avg": round(sum(sizes) / len(sizes) / 1024, 1),
            "kb_max": round(max(sizes) / 1024, 1),
            "iv_base_ms": round(base / 1000, 1),
            "iv_avg_ms": round(sum(ivs) / len(ivs) / 1000, 1) if ivs else 0,
            "iv_max_ms": round(ivs[-1] / 1000, 1) if ivs else 0,
            "iv_over_250ms": sum(1 for iv in ivs if iv > 250000),
            "sensor_frames_skipped": missed,
            "seq_gaps": sum(1 for a, b in zip(seq, seq[1:]) if b != a + 1),
            "not_increasing": sum(1 for a, b in zip(ts, ts[1:]) if b <= a),
        }
    if aud:
        rate = header["audio_rate"] or 16000
        n = sum(r[5] for r in aud)
        span = (aud[-1][3] - aud[0][3]) / 1e6 + aud[-1][5] / rate
        seq = [r[4] for r in aud]
        jumps = 0
        for a, b in zip(aud, aud[1:]):
            expect = a[3] + a[5] * 1e6 / rate
            if abs(b[3] - expect) > 20000:
                jumps += 1
        out["audio"] = {
            "chunks": len(aud), "samples": n, "seconds_of_samples": round(n / rate, 3),
            "wall_span_s": round(span, 3),
            "rate_meas": round(n / span, 1) if span > 0 else 0,
            "seq_gaps": sum(1 for a, b in zip(seq, seq[1:]) if b != a + 1),
            "time_jumps_over_20ms": jumps,
        }
        if vid:
            out["audio"]["start_vs_video_ms"] = round((aud[0][3] - vid[0][3]) / 1000, 1)
    return out


# ---- Matroska writer ------------------------------------------------------------------

def _id(i):
    return i.to_bytes((i.bit_length() + 7) // 8, "big")


def _size(n):
    for length in range(1, 9):
        if n < (1 << (7 * length)) - 1:
            return ((1 << (7 * length)) | n).to_bytes(length, "big")
    raise ValueError("element too large")


def el(i, payload):
    return _id(i) + _size(len(payload)) + payload


def el_uint(i, v):
    return el(i, v.to_bytes(max(1, (v.bit_length() + 7) // 8), "big"))


def el_float(i, v):
    return el(i, struct.pack(">d", v))


def el_str(i, s):
    return el(i, s.encode("utf-8"))


def timeline(header, recs):
    """(ms, track, rec) for every record, sorted by time. Audio times follow the
    sample count (no jitter) and only jump where a chunk is missing."""
    rate = header["audio_rate"] or 16000
    vid = [r for r in recs if r[0] == b"JPEG"]
    aud = [r for r in recs if r[0] == b"PCM "]
    firsts = [x[0][3] for x in (vid, aud) if x]
    if not firsts:
        return []
    t0 = min(firsts)
    items = [((r[3] - t0) / 1000.0, 1, r) for r in vid]
    pred = None
    for r in aud:
        t = r[3]
        if pred is not None and abs(t - pred) <= 20000:
            t = pred
        items.append(((t - t0) / 1000.0, 2, r))
        pred = t + r[5] * 1e6 / rate
    items.sort(key=lambda x: (x[0], x[1]))
    return items


def write_mkv(src_path, header, recs, out_path):
    items = timeline(header, recs)
    has_audio = any(t == 2 for _, t, _ in items)
    vid_ts = [ms for ms, t, _ in items if t == 1]
    fps = (len(vid_ts) - 1) / ((vid_ts[-1] - vid_ts[0]) / 1000.0) if len(vid_ts) > 1 and vid_ts[-1] > vid_ts[0] else 15
    duration = max((ms for ms, _, _ in items), default=0.0) + 1000.0 / max(fps, 1)

    ebml = el(0x1A45DFA3, el_uint(0x4286, 1) + el_uint(0x42F7, 1) + el_uint(0x42F2, 4) + el_uint(0x42F3, 8)
              + el_str(0x4282, "matroska") + el_uint(0x4287, 4) + el_uint(0x4285, 2))
    info = el(0x1549A966, el_uint(0x2AD7B1, 1000000) + el_float(0x4489, duration)
              + el_str(0x4D80, "vrec_convert.py") + el_str(0x5741, "vhs-netcam " + header["firmware"]))
    video = el(0xAE, el_uint(0xD7, 1) + el_uint(0x73C5, 1) + el_uint(0x83, 1) + el_uint(0x9C, 0)
               + el_str(0x86, "V_MJPEG") + el_uint(0x23E383, int(1e9 / max(fps, 1)))
               + el(0xE0, el_uint(0xB0, header["width"]) + el_uint(0xBA, header["height"])))
    tracks_payload = video
    if has_audio:
        tracks_payload += el(0xAE, el_uint(0xD7, 2) + el_uint(0x73C5, 2) + el_uint(0x83, 2) + el_uint(0x9C, 0)
                             + el_str(0x86, "A_PCM/INT/LIT")
                             + el(0xE1, el_float(0xB5, float(header["audio_rate"]))
                                  + el_uint(0x9F, header["channels"] or 1) + el_uint(0x6264, header["bits"] or 16)))
    tracks = el(0x1654AE6B, tracks_payload)

    with open(src_path, "rb") as src, open(out_path, "wb") as out:
        out.write(ebml)
        out.write(_id(0x18538067) + b"\x01\xff\xff\xff\xff\xff\xff\xff")  # size patched at the end
        seg_start = out.tell()
        out.write(info)
        out.write(tracks)
        cluster = []
        cluster_ms = None
        cluster_bytes = 0

        def flush():
            nonlocal cluster, cluster_bytes
            if cluster:
                out.write(el(0x1F43B675, el_uint(0xE7, cluster_ms) + b"".join(cluster)))
            cluster = []
            cluster_bytes = 0

        for ms, track, r in items:
            t = int(round(ms))
            if cluster_ms is None or t - cluster_ms > 5000 or cluster_bytes > 4_000_000:
                flush()
                cluster_ms = t
            src.seek(r[1])
            data = src.read(r[2])
            block = bytes([0x80 | track]) + struct.pack(">hB", t - cluster_ms, 0x80) + data
            cluster.append(el(0xA3, block))
            cluster_bytes += len(block)
        flush()
        end = out.tell()
        out.seek(seg_start - 8)
        out.write(((1 << 56) | (end - seg_start)).to_bytes(8, "big"))
    return {"video_frames": len(vid_ts), "audio": has_audio, "duration_s": round(duration / 1000, 3),
            "fps_avg": round(fps, 2)}


# ---- ffmpeg -----------------------------------------------------------------------------

def find_tool(name):
    """['ffmpeg'] or ['wsl', '-e', 'ffmpeg'] (paths then need wslpath), or None."""
    p = shutil.which(name)
    if p:
        return [p], False
    if os.name == "nt" and shutil.which("wsl"):
        try:
            r = subprocess.run(["wsl", "-e", "sh", "-c", f"command -v {name}"], capture_output=True, timeout=60)
            if r.returncode == 0 and r.stdout.strip():
                return ["wsl", "-e", name], True
        except (OSError, subprocess.SubprocessError):
            pass
    return None, False


def tool_path(p, wsl):
    if not wsl:
        return p
    r = subprocess.run(["wsl", "-e", "wslpath", "-a", os.path.abspath(p).replace("\\", "/")],
                       capture_output=True, text=True, check=True)
    return r.stdout.strip()


def run_ffmpeg(args, wsl_paths):
    cmd, wsl = find_tool("ffmpeg")
    if not cmd:
        return None
    full = cmd + ["-hide_banner", "-loglevel", "error", "-y"]
    for a in args:
        full.append(tool_path(a[1:], wsl) if isinstance(a, str) and a.startswith("@") else a)
    r = subprocess.run(full, capture_output=True, text=True)
    if r.returncode != 0:
        raise VrecError("ffmpeg failed: " + r.stderr.strip()[-800:])
    return True


def ffprobe(path):
    cmd, wsl = find_tool("ffprobe")
    if not cmd:
        return None
    r = subprocess.run(cmd + ["-v", "error", "-count_frames", "-show_entries",
                              "stream=index,codec_type,codec_name,width,height,nb_read_frames,duration,"
                              "sample_rate,channels:format=duration,size,format_name",
                              "-of", "json", tool_path(path, wsl)], capture_output=True, text=True)
    if r.returncode != 0:
        raise VrecError("ffprobe failed: " + r.stderr.strip()[-800:])
    return json.loads(r.stdout)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("vrec")
    ap.add_argument("-o", "--out", help="output file (default: next to the input)")
    ap.add_argument("--mp4", action="store_true", help="H.264 + AAC in MP4 (needs ffmpeg)")
    ap.add_argument("--info", action="store_true", help="statistics only, no conversion")
    ap.add_argument("--json", action="store_true", help="print statistics as JSON")
    ap.add_argument("--probe", action="store_true", help="show ffprobe's view of the result")
    ap.add_argument("--raw", action="store_true", help="keep the MKV as written here (no ffmpeg pass)")
    a = ap.parse_args(argv)

    try:
        header, recs, end_text, problems = read_vrec(a.vrec)
    except (OSError, VrecError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    st = stats(header, recs, end_text, problems, a.vrec)
    if a.info:
        print(json.dumps(st, indent=1) if a.json else _pretty(st))
        return 0

    base = os.path.splitext(a.vrec)[0]
    out = a.out or base + (".mp4" if a.mp4 else ".mkv")
    tmp = out + ".part.mkv"
    try:
        made = write_mkv(a.vrec, header, recs, tmp)
        if a.raw and not a.mp4:
            os.replace(tmp, out)
            used = "python only"
        else:
            if a.mp4:
                args = ["-i", "@" + tmp, "-map", "0", "-c:v", "libx264", "-preset", "veryfast", "-crf", "20",
                        "-pix_fmt", "yuv420p", "-fps_mode", "passthrough", "-c:a", "aac", "-b:a", "96k",
                        "-movflags", "+faststart", "@" + out]
            else:
                args = ["-i", "@" + tmp, "-map", "0", "-c", "copy", "@" + out]
            if run_ffmpeg(args, True) is None:
                if a.mp4:
                    raise VrecError("ffmpeg not found (PATH or WSL): MP4 needs it; the MKV works without")
                os.replace(tmp, out)
                used = "python only (ffmpeg not found)"
            else:
                os.remove(tmp)
                used = "ffmpeg"
    except (OSError, VrecError, subprocess.SubprocessError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"{out}: {made['video_frames']} frames, {made['duration_s']} s, {made['fps_avg']} fps average, "
          f"audio {'yes' if made['audio'] else 'no'} ({used})")
    for p in problems:
        print("note:", p)
    if a.probe:
        try:
            pr = ffprobe(out)
        except VrecError as e:
            print(f"error: {e}", file=sys.stderr)
            return 1
        print(json.dumps(pr, indent=1) if pr else "ffprobe not found")
    return 0


def _pretty(st):
    lines = [f"{st['file']}: {st['bytes']} bytes, {st['header']['width']}x{st['header']['height']} "
             f"q{st['header']['quality']} xclk {st['header']['xclk']}, firmware {st['header']['firmware']}"]
    for k in ("video", "audio", "end"):
        if k in st:
            lines.append(f"{k}: " + ", ".join(f"{a}={b}" for a, b in st[k].items()))
    for p in st["problems"]:
        lines.append("problem: " + p)
    return "\n".join(lines)


if __name__ == "__main__":
    sys.exit(main())
