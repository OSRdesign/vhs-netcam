#!/usr/bin/env python3
"""The /av stream's records (PROTOCOL.md): a parser and a checker.

A record is a 24-byte little-endian header and a payload:
    magic "VHS1", u8 type, u8 flags, u16 header length, u32 payload length,
    u32 sequence (per type), u64 device time in microseconds.
Types: 1 HELLO (JSON), 2 JPEG, 3 PCM (u64 sample position + S16LE samples),
4 CLOCK (no payload), 5 STATS (JSON), 6 EVENT (JSON), 7 END (JSON).

`Analyzer` takes records with their arrival time on the PC and checks what a
client relies on: sequence numbers without gaps, rising device times, sound
positions without holes, the sound's clock against the device clock, the
device clock against the PC's, and how old picture and sound are when they
arrive (the same mapping must hold for both, or the two drift apart).
Only standard-library Python.
"""
import json
import statistics
import struct

MAGIC = b"VHS1"
HDR = struct.Struct("<4sBBHIIQ")
HDR_LEN = 24
MAX_PAYLOAD = 4 * 1024 * 1024

HELLO, JPEG, PCM, CLOCK, STATS, EVENT, END = 1, 2, 3, 4, 5, 6, 7
NAMES = {HELLO: "HELLO", JPEG: "JPEG", PCM: "PCM", CLOCK: "CLOCK", STATS: "STATS", EVENT: "EVENT", END: "END"}
FLAG_SIZE_CHANGED = 0x01
FLAG_LOST = 0x01


class ProtocolError(Exception):
    pass


class Record:
    __slots__ = ("type", "flags", "seq", "t_us", "payload", "arrival")

    def __init__(self, rtype, flags, seq, t_us, payload, arrival=None):
        self.type = rtype
        self.flags = flags
        self.seq = seq
        self.t_us = t_us
        self.payload = payload
        self.arrival = arrival

    def json(self):
        return json.loads(self.payload.decode("utf-8"))

    def pcm(self):
        """(position, samples as bytes) of a PCM record."""
        if len(self.payload) < 8 or (len(self.payload) - 8) % 2:
            raise ProtocolError("bad PCM payload length %d" % len(self.payload))
        return struct.unpack_from("<Q", self.payload)[0], self.payload[8:]


def encode(rtype, payload=b"", seq=0, t_us=0, flags=0):
    """One record as bytes (for tests and the fake camera)."""
    return HDR.pack(MAGIC, rtype, flags, HDR_LEN, len(payload), seq, t_us) + payload


def pcm_payload(pos, samples):
    if isinstance(samples, (list, tuple)):
        samples = struct.pack("<%dh" % len(samples), *samples)
    return struct.pack("<Q", pos) + samples


def read_exact(read, n):
    """n bytes from read(k), or b"" at a clean end. Raises on a cut record."""
    parts = []
    got = 0
    while got < n:
        chunk = read(n - got)
        if not chunk:
            if got == 0:
                return b""
            raise ProtocolError("the stream ended inside a record (%d of %d bytes)" % (got, n))
        parts.append(chunk)
        got += len(chunk)
    return b"".join(parts)


def read_record(read, clock=None):
    """The next Record from read(k), or None at the end of the stream."""
    head = read_exact(read, HDR_LEN)
    if not head:
        return None
    magic, rtype, flags, hlen, plen, seq, t_us = HDR.unpack(head)
    if magic != MAGIC:
        raise ProtocolError("bad magic %r" % magic)
    if hlen < HDR_LEN:
        raise ProtocolError("header length %d" % hlen)
    if plen > MAX_PAYLOAD:
        raise ProtocolError("payload length %d" % plen)
    if hlen > HDR_LEN:
        read_exact(read, hlen - HDR_LEN)   # a longer header from a newer camera
    payload = read_exact(read, plen) if plen else b""
    if plen and len(payload) != plen:
        raise ProtocolError("cut payload")
    return Record(rtype, flags, seq, t_us, payload, clock() if clock else None)


def iter_records(data):
    """Records from bytes (a saved stream)."""
    pos = 0

    def read(n):
        nonlocal pos
        chunk = data[pos:pos + n]
        pos += len(chunk)
        return chunk

    while True:
        r = read_record(read)
        if r is None:
            return
        yield r


def jpeg_dims(buf):
    """(width, height) from a JPEG's frame header, or None."""
    if len(buf) < 4 or buf[0] != 0xFF or buf[1] != 0xD8:
        return None
    i = 2
    while i + 4 <= min(len(buf), 65536):
        if buf[i] != 0xFF:
            return None
        m = buf[i + 1]
        if m == 0xFF:
            i += 1
            continue
        if m in (0xD8, 0x01) or 0xD0 <= m <= 0xD7:
            i += 2
            continue
        seg = (buf[i + 2] << 8) | buf[i + 3]
        if m in (0xC0, 0xC1, 0xC2) and i + 9 <= len(buf):
            return (buf[i + 7] << 8) | buf[i + 8], (buf[i + 5] << 8) | buf[i + 6]
        if m in (0xDA, 0xD9):
            return None
        i += 2 + seg
    return None


def jpeg_whole(buf):
    return len(buf) > 4 and buf[:2] == b"\xff\xd8" and buf.rstrip(b"\x00")[-2:] == b"\xff\xd9"


def _pct(values, p):
    if not values:
        return None
    s = sorted(values)
    k = min(len(s) - 1, max(0, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


def _fit(xs, ys):
    """Least-squares slope and intercept."""
    n = len(xs)
    if n < 2:
        return None, None
    mx = sum(xs) / n
    my = sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    if sxx == 0:
        return None, None
    slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    return slope, my - slope * mx


class Analyzer:
    """Collects records (with arrival times in seconds) and sums them up."""

    def __init__(self):
        self.count = {}
        self.bytes = 0
        self.problems = []
        self.hello = None
        self.end = None
        self.events = []
        self.stats = []
        self.next_seq = {}
        self.last_t = {}
        self.frames = []        # (t_us, arrival, bytes, whole, dims, flags)
        self.pcm = []           # (pos, n, t_us, arrival, lost)
        self.clocks = []        # (t_us, arrival)
        self.rate = None
        self.first_arrival = None
        self.last_arrival = None

    def problem(self, text):
        if len(self.problems) < 50:
            self.problems.append(text)

    def add(self, r):
        self.count[r.type] = self.count.get(r.type, 0) + 1
        self.bytes += HDR_LEN + len(r.payload)
        if r.arrival is not None:
            if self.first_arrival is None:
                self.first_arrival = r.arrival
            self.last_arrival = r.arrival
        if sum(self.count.values()) == 1 and r.type != HELLO:
            self.problem("the first record is %s, not HELLO" % NAMES.get(r.type, r.type))
        want = self.next_seq.get(r.type, 0)
        if r.seq != want:
            self.problem("%s seq %d, expected %d" % (NAMES.get(r.type, r.type), r.seq, want))
        self.next_seq[r.type] = r.seq + 1
        # Device times rise within each type (CLOCK, PCM and JPEG are each in order).
        if r.type in (JPEG, PCM, CLOCK):
            last = self.last_t.get(r.type)
            if last is not None and r.t_us < last:
                self.problem("%s time went back by %d us" % (NAMES[r.type], last - r.t_us))
            self.last_t[r.type] = r.t_us
        if r.type == HELLO:
            self.hello = r.json()
            audio = self.hello.get("audio") or {}
            if audio.get("on"):
                self.rate = audio.get("rate")
        elif r.type == JPEG:
            self.frames.append((r.t_us, r.arrival, len(r.payload), jpeg_whole(r.payload), jpeg_dims(r.payload),
                                r.flags))
        elif r.type == PCM:
            pos, samples = r.pcm()
            n = len(samples) // 2
            if self.pcm:
                ppos, pn = self.pcm[-1][0], self.pcm[-1][1]
                if pos != ppos + pn and not (r.flags & FLAG_LOST):
                    self.problem("PCM position %d, expected %d, without the lost flag" % (pos, ppos + pn))
                if pos < ppos + pn:
                    self.problem("PCM position went back (%d < %d)" % (pos, ppos + pn))
            self.pcm.append((pos, n, r.t_us, r.arrival, bool(r.flags & FLAG_LOST)))
        elif r.type == CLOCK:
            self.clocks.append((r.t_us, r.arrival))
        elif r.type == STATS:
            self.stats.append(r.json())
        elif r.type == EVENT:
            self.events.append(r.json())
        elif r.type == END:
            self.end = r.json()

    # ---- the summary --------------------------------------------------------

    def offset(self):
        """PC seconds minus device seconds, from the least-delayed CLOCK record."""
        pairs = [(t, a) for t, a in self.clocks if a is not None]
        if not pairs:
            return None
        return min(a - t / 1e6 for t, a in pairs)

    def clock_drift_ppm(self):
        """The device clock against the PC's, from the CLOCK records' lower hull (a fit)."""
        pairs = [(t / 1e6, a) for t, a in self.clocks if a is not None]
        if len(pairs) < 10:
            return None
        # Per 10 s window, the least-delayed record; then a line through them.
        pairs.sort()
        t0 = pairs[0][0]
        best = {}
        for t, a in pairs:
            k = int((t - t0) // 10)
            if k not in best or a - t < best[k][1] - best[k][0]:
                best[k] = (t, a)
        pts = sorted(best.values())
        if len(pts) < 2:
            return None
        slope, _ = _fit([p[0] for p in pts], [p[1] for p in pts])
        return None if slope is None else (slope - 1.0) * 1e6

    def audio_clock(self):
        """The sound's clock against the device clock: measured rate, ppm, and
        how far each chunk's time sits from the straight line (us)."""
        if len(self.pcm) < 10 or not self.rate:
            return None
        xs = [p[0] for p in self.pcm]
        ys = [p[2] for p in self.pcm]
        slope, icpt = _fit(xs, ys)
        if slope is None or slope <= 0:
            return None
        resid = [abs(y - (slope * x + icpt)) for x, y in zip(xs, ys)]
        rate = 1e6 / slope
        return {"rate_measured": round(rate, 2), "ppm": round((rate / self.rate - 1) * 1e6, 1),
                "residual_max_us": round(max(resid), 1), "residual_p95_us": round(_pct(resid, 95), 1)}

    def summary(self):
        span = (self.last_arrival - self.first_arrival) if self.first_arrival is not None else 0
        s = {"records": {NAMES.get(k, str(k)): v for k, v in sorted(self.count.items())},
             "secs": round(span, 2),
             "mbps": round(self.bytes * 8 / span / 1e6, 2) if span > 0 else None,
             "problems": list(self.problems)}
        if self.hello is not None:
            s["hello"] = self.hello
        if self.frames:
            ts = [f[0] for f in self.frames]
            ivs = [(b - a) / 1000.0 for a, b in zip(ts, ts[1:])]
            dev_span = (ts[-1] - ts[0]) / 1e6 if len(ts) > 1 else 0
            kb = [f[2] / 1024.0 for f in self.frames]
            s["video"] = {
                "frames": len(self.frames),
                "fps": round((len(ts) - 1) / dev_span, 2) if dev_span > 0 else None,
                "kb_avg": round(sum(kb) / len(kb), 1),
                "kb_max": round(max(kb), 1),
                "interval_ms_median": round(statistics.median(ivs), 1) if ivs else None,
                "interval_ms_max": round(max(ivs), 1) if ivs else None,
                "not_whole": sum(1 for f in self.frames if not f[3]),
                "sizes": sorted({"%dx%d" % f[4] for f in self.frames if f[4]}),
            }
        if self.pcm:
            n = sum(p[1] for p in self.pcm)
            first, last = self.pcm[0], self.pcm[-1]
            covered = last[0] + last[1] - first[0]
            s["audio"] = {"chunks": len(self.pcm), "samples": n, "positions_covered": covered,
                          "missing_samples": covered - n, "lost_flags": sum(1 for p in self.pcm if p[4])}
            ac = self.audio_clock()
            if ac:
                s["audio"].update(ac)
        if self.clocks:
            ts = [c[0] for c in self.clocks]
            ivs = [(b - a) / 1e6 for a, b in zip(ts, ts[1:])]
            s["clock"] = {"records": len(self.clocks),
                          "interval_s_max": round(max(ivs), 3) if ivs else None,
                          "drift_ppm_vs_pc": (round(self.clock_drift_ppm(), 1)
                                              if self.clock_drift_ppm() is not None else None)}
        off = self.offset()
        if off is not None:
            # Age at arrival: how long after its device time a record reached the PC
            # (plus the smallest one-way delay, which the offset cannot see).
            vage = [(a - off - t / 1e6) * 1000 for t, a, *_ in self.frames if a is not None]
            aend = []
            for pos, n, t, a, _ in self.pcm:
                if a is not None and self.rate:
                    # The chunk's last sample is n / rate after its first.
                    aend.append((a - off - (t / 1e6 + n / self.rate)) * 1000)
            sync = {}
            if vage:
                sync["video_age_ms_median"] = round(statistics.median(vage), 1)
                sync["video_age_ms_p95"] = round(_pct(vage, 95), 1)
                sync["video_age_ms_min"] = round(min(vage), 1)
            if aend:
                sync["audio_age_ms_median"] = round(statistics.median(aend), 1)
                sync["audio_age_ms_p95"] = round(_pct(aend, 95), 1)
                sync["audio_age_ms_min"] = round(min(aend), 1)
            if vage and aend:
                # Both should be small and positive: a negative age means a time
                # stamped in the future; a large gap between the two minimums means
                # one stream's stamps are off against the other's.
                sync["min_age_gap_ms"] = round(min(vage) - min(aend), 1)
                sync["future_stamps"] = sum(1 for v in vage + aend if v < -5)
            s["sync"] = sync
        if self.stats:
            last = self.stats[-1]
            s["last_stats"] = last
            lows = [x.get("heap_int_low") for x in self.stats if isinstance(x.get("heap_int_low"), int)]
            if lows:
                s["heap_int_low_min"] = min(lows)
            temps = [x.get("temp") for x in self.stats if isinstance(x.get("temp"), (int, float))]
            if temps:
                s["temp_max"] = max(temps)
        if self.events:
            s["events"] = self.events[:20]
        if self.end is not None:
            s["end"] = self.end
        return s
