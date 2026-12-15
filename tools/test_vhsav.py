#!/usr/bin/env python3
import json
import struct
import unittest

import vhsav


def jpeg(w=1024, h=768, fill=100):
    sof = bytes([0xFF, 0xC0, 0x00, 0x11, 0x08, h >> 8, h & 255, w >> 8, w & 255, 3,
                 1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1])
    return b"\xff\xd8" + sof + b"\xff\xda\x00\x02" + bytes(fill) + b"\xff\xd9"


def stream(secs=5, fps=20, rate=16000, block=512, jitter_us=0, lost_at=None, base_us=1_000_000,
           video_delay_us=0, audio_delay_us=0, net_ms=3.0, clock_ppm=0.0):
    """A synthetic /av stream: records with arrival times (PC seconds)."""
    recs = []
    seq = {}

    def add(t, payload, t_us, flags=0, arrival=None):
        s = seq.get(t, 0)
        seq[t] = s + 1
        recs.append(vhsav.Record(t, flags, s, t_us, payload, arrival))

    hello = {"proto": 1, "audio": {"on": True, "rate": rate}, "video": {"on": True}}
    pc0 = 5000.0
    to_pc = lambda dev_us: pc0 + dev_us / 1e6 * (1 + clock_ppm / 1e6)
    add(vhsav.HELLO, json.dumps(hello).encode(), base_us, arrival=to_pc(base_us) + net_ms / 1000)
    events = []
    t = base_us
    pos = 0
    while t < base_us + secs * 1e6:
        n = block
        if lost_at is not None and pos == lost_at:
            pos += 240   # a lost DMA buffer, counted
            flags = vhsav.FLAG_LOST
        else:
            flags = 0
        t_first = base_us + pos * 1e6 / rate + audio_delay_us
        sent = base_us + (pos + n) * 1e6 / rate
        events.append((sent, vhsav.PCM, vhsav.pcm_payload(pos, [0] * n), int(t_first), flags))
        pos += n
        t = sent
    k = 0
    while True:
        cap = base_us + k * 1e6 / fps
        if cap >= base_us + secs * 1e6:
            break
        sent = cap + 40000 + (jitter_us if k % 2 else 0)
        events.append((sent, vhsav.JPEG, jpeg(), int(cap + video_delay_us), 0))
        k += 1
    for c in range(1, int(secs)):
        events.append((base_us + c * 1e6, vhsav.CLOCK, b"", int(base_us + c * 1e6), 0))
    events.sort(key=lambda e: e[0])
    for sent, typ, payload, t_us, flags in events:
        add(typ, payload, t_us, flags, arrival=to_pc(sent) + net_ms / 1000)
    return recs


class RecordTest(unittest.TestCase):
    def test_round_trip(self):
        raw = vhsav.encode(vhsav.PCM, vhsav.pcm_payload(7, [1, -2, 3]), seq=4, t_us=123, flags=1)
        self.assertEqual(len(raw), 24 + 8 + 6)
        self.assertEqual(raw[:4], b"VHS1")
        recs = list(vhsav.iter_records(raw))
        self.assertEqual(len(recs), 1)
        r = recs[0]
        self.assertEqual((r.type, r.flags, r.seq, r.t_us), (vhsav.PCM, 1, 4, 123))
        pos, samples = r.pcm()
        self.assertEqual(pos, 7)
        self.assertEqual(struct.unpack("<3h", samples), (1, -2, 3))

    def test_longer_header_is_skipped(self):
        payload = b"{}"
        hdr = vhsav.HDR.pack(b"VHS1", vhsav.STATS, 0, 32, len(payload), 0, 9)
        recs = list(vhsav.iter_records(hdr + bytes(8) + payload))
        self.assertEqual(recs[0].payload, payload)

    def test_bad_magic_and_cut(self):
        with self.assertRaises(vhsav.ProtocolError):
            list(vhsav.iter_records(b"XHS1" + bytes(20)))
        raw = vhsav.encode(vhsav.JPEG, jpeg())
        with self.assertRaises(vhsav.ProtocolError):
            list(vhsav.iter_records(raw[:-3]))

    def test_jpeg_dims(self):
        self.assertEqual(vhsav.jpeg_dims(jpeg(1280, 720)), (1280, 720))
        self.assertIsNone(vhsav.jpeg_dims(b"\x00\x01"))
        self.assertTrue(vhsav.jpeg_whole(jpeg()))
        self.assertFalse(vhsav.jpeg_whole(jpeg()[:-2]))


class AnalyzerTest(unittest.TestCase):
    def run_stream(self, **kw):
        an = vhsav.Analyzer()
        for r in stream(**kw):
            an.add(r)
        return an.summary()

    def test_clean_stream(self):
        s = self.run_stream(secs=10)
        self.assertEqual(s["problems"], [])
        self.assertAlmostEqual(s["video"]["fps"], 20.0, places=1)
        self.assertEqual(s["video"]["sizes"], ["1024x768"])
        self.assertEqual(s["audio"]["missing_samples"], 0)
        self.assertAlmostEqual(s["audio"]["ppm"], 0.0, delta=1.0)
        self.assertLess(s["audio"]["residual_max_us"], 2)
        self.assertEqual(s["clock"]["records"], 9)
        sync = s["sync"]
        # Video arrives 40 ms after capture; sound right after its last sample.
        self.assertAlmostEqual(sync["video_age_ms_min"], 40.0, delta=1.0)
        self.assertAlmostEqual(sync["audio_age_ms_min"], 0.0, delta=1.0)
        self.assertEqual(sync["future_stamps"], 0)

    def test_lost_samples_are_flagged(self):
        s = self.run_stream(secs=3, lost_at=512 * 10)
        self.assertEqual(s["problems"], [])
        self.assertEqual(s["audio"]["missing_samples"], 240)
        self.assertEqual(s["audio"]["lost_flags"], 1)

    def test_audio_stamped_late_shows(self):
        # Sound stamps 80 ms late: its age at arrival becomes negative (future).
        s = self.run_stream(secs=5, audio_delay_us=80000)
        self.assertLess(s["sync"]["audio_age_ms_min"], -70)
        self.assertGreater(s["sync"]["future_stamps"], 0)

    def test_clock_drift(self):
        s = self.run_stream(secs=60, clock_ppm=50.0)
        self.assertAlmostEqual(s["clock"]["drift_ppm_vs_pc"], 50.0, delta=2.0)

    def test_sequence_gap_and_time_back(self):
        recs = stream(secs=2)
        jpeg_idx = [i for i, r in enumerate(recs) if r.type == vhsav.JPEG]
        del recs[jpeg_idx[3]]
        recs[jpeg_idx[6]].t_us = 0
        an = vhsav.Analyzer()
        for r in recs:
            an.add(r)
        probs = " ".join(an.summary()["problems"])
        self.assertIn("JPEG seq", probs)
        self.assertIn("time went back", probs)

    def test_first_record_must_be_hello(self):
        an = vhsav.Analyzer()
        an.add(vhsav.Record(vhsav.CLOCK, 0, 0, 5, b"", 1.0))
        self.assertIn("not HELLO", an.summary()["problems"][0])


if __name__ == "__main__":
    unittest.main()
