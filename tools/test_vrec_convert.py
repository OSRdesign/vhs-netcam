"""Tests for vrec_convert.py on a synthetic recording (no ffmpeg needed)."""
import os
import struct
import tempfile
import unittest

import vrec_convert as vc


def make_vrec(path, frames=10, iv_us=57000, skip_at=None, audio_chunks=20, cut=False, end=True):
    hdr = vc.HDR.pack(vc.MAGIC, 64, 1, 1280, 720, 12, 20, 0, 16000, 1, 16, 1000, b"0.0.2-test", 0)
    out = bytearray(hdr)
    recs = []
    t = 2_000_000
    for i in range(frames):
        if skip_at is not None and i == skip_at:
            t += iv_us * 2            # two sensor frames missed
        jpeg = b"\xff\xd8" + bytes([i]) * (100 + i) + b"\xff\xd9"
        recs.append((t, vc.REC.pack(b"JPEG", len(jpeg), t, i, (1280 << 16) | 720) + jpeg))
        t += iv_us
    ta = 2_010_000
    for i in range(audio_chunks):
        pcm = struct.pack("<512h", *([i] * 512))
        recs.append((ta, vc.REC.pack(b"PCM ", len(pcm), ta, i, 512) + pcm))
        ta += 32000
    for _, b in sorted(recs, key=lambda x: x[0]):
        out += b
    if end:
        text = b"frames=%d drop_v=0" % frames
        out += vc.REC.pack(b"END ", len(text), t, 0, 0) + text
    if cut:
        out += vc.REC.pack(b"JPEG", 5000, t, 99, 0) + b"\xff\xd8partial"
    with open(path, "wb") as f:
        f.write(out)


def walk(buf, pos, end, counts):
    """Counts EBML element ids (a tiny reader for the test)."""
    while pos < end:
        b = buf[pos]
        ilen = 1 if b & 0x80 else 2 if b & 0x40 else 3 if b & 0x20 else 4
        eid = int.from_bytes(buf[pos:pos + ilen], "big")
        pos += ilen
        b = buf[pos]
        slen = next(n for n in range(1, 9) if b & (0x80 >> (n - 1)))
        size = int.from_bytes(buf[pos:pos + slen], "big") & ((1 << (7 * slen)) - 1)
        pos += slen
        counts[eid] = counts.get(eid, 0) + 1
        if eid in (0x18538067, 0x1F43B675, 0x1654AE6B, 0xAE):
            walk(buf, pos, pos + size, counts)
        pos += size
    return counts


class VrecTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.path = os.path.join(self.dir, "rec-0001.vrec")

    def test_parse_and_stats(self):
        make_vrec(self.path, frames=10, skip_at=5)
        header, recs, end_text, problems = vc.read_vrec(self.path)
        self.assertEqual(header["width"], 1280)
        self.assertEqual(header["audio_rate"], 16000)
        self.assertEqual(problems, [])
        st = vc.stats(header, recs, end_text, problems, self.path)
        self.assertEqual(st["frames"], 10)
        self.assertEqual(st["video"]["sensor_frames_skipped"], 2)
        self.assertEqual(st["video"]["iv_base_ms"], 57.0)
        self.assertEqual(st["audio"]["samples"], 20 * 512)
        self.assertEqual(st["audio"]["time_jumps_over_20ms"], 0)
        self.assertEqual(st["end"]["frames"], "10")

    def test_truncated_file(self):
        make_vrec(self.path, frames=4, end=False, cut=True)
        header, recs, end_text, problems = vc.read_vrec(self.path)
        self.assertEqual(sum(1 for r in recs if r[0] == b"JPEG"), 4)
        self.assertTrue(any("cut JPEG" in p for p in problems))
        self.assertTrue(any("no END" in p for p in problems))

    def test_mkv_structure(self):
        make_vrec(self.path, frames=12, audio_chunks=25)
        header, recs, _, _ = vc.read_vrec(self.path)
        out = os.path.join(self.dir, "out.mkv")
        made = vc.write_mkv(self.path, header, recs, out)
        self.assertEqual(made["video_frames"], 12)
        self.assertTrue(made["audio"])
        buf = open(out, "rb").read()
        self.assertEqual(buf[:4], b"\x1a\x45\xdf\xa3")
        counts = walk(buf, 0, len(buf), {})
        self.assertEqual(counts[0xA3], 12 + 25)       # SimpleBlocks
        self.assertEqual(counts[0xAE], 2)             # two tracks
        self.assertEqual(counts[0x18538067], 1)       # the segment, with its size patched

    def test_not_a_recording(self):
        with open(self.path, "wb") as f:
            f.write(b"garbage" * 20)
        with self.assertRaises(vc.VrecError):
            vc.read_vrec(self.path)


if __name__ == "__main__":
    unittest.main()
