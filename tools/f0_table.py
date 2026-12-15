#!/usr/bin/env python3
"""Turns the console's serial output into tables (the F0 probe's "F0" lines and
the firmware's "NC" lines).

The firmware prints one line per measurement:
    F0 <kind> key=value key=value ...
This tool reads those lines from a saved console log (or captures them from the
serial port) and prints tables: frame rates per size / quality / XCLK, the
microphone, throughput, the temperature trend, memory and Wi-Fi events.

    python tools/f0_table.py f0.txt                 # plain-text tables
    python tools/f0_table.py f0.txt --md            # Markdown, for a report
    python tools/f0_table.py f0.txt --csv out_dir   # one CSV per kind
    python tools/f0_table.py --port COM7 --send "sweep" --until sweep_end --log f0.txt

The capture mode only listens, apart from the --send commands. It refuses to
send any "wifi" command: the network name and password are typed by hand in a
serial terminal and never pass through this tool.
"""
import argparse
import csv
import re
import sys
import time
from pathlib import Path

# Anywhere in the line: a line can follow typed characters that had no newline yet.
LINE_RE = re.compile(r"(?:F0|NC) ([a-z_]+)((?: [A-Za-z_][A-Za-z0-9_]*=\S*)*)\s*$")
SIZE_ORDER = ["QVGA", "VGA", "SVGA", "XGA", "HD", "SXGA", "UXGA", "FHD", "QXGA"]
HIDDEN_KINDS = {"http"}          # carries the per-boot token
HIDDEN_KEYS = {"token"}


def convert(value):
    if value == "-":
        return None
    for cast in (int, float):
        try:
            return cast(value)
        except ValueError:
            pass
    return value


def parse_line(line):
    """Returns (kind, {key: value}) for an F0 line, else None."""
    m = LINE_RE.search(line.rstrip("\r\n"))
    if not m:
        return None
    fields = {}
    for word in m.group(2).split():
        key, _, value = word.partition("=")
        fields[key] = convert(value)
    return m.group(1), fields


def parse_lines(lines):
    """Groups parsed lines by kind, keeping their order."""
    out = {}
    for line in lines:
        parsed = parse_line(line)
        if parsed:
            kind, fields = parsed
            out.setdefault(kind, []).append(fields)
    return out


def fmt(value):
    if value is None:
        return "-"
    if isinstance(value, float):
        return f"{value:.2f}".rstrip("0").rstrip(".") if abs(value) < 1e6 else f"{value:.0f}"
    return str(value)


def render(headers, rows, markdown=False):
    cells = [[fmt(v) for v in row] for row in rows]
    if markdown:
        lines = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
        lines += ["| " + " | ".join(r) + " |" for r in cells]
        return "\n".join(lines)
    widths = [max(len(h), *(len(r[i]) for r in cells)) if cells else len(h) for i, h in enumerate(headers)]
    lines = ["  ".join(h.ljust(w) for h, w in zip(headers, widths)),
             "  ".join("-" * w for w in widths)]
    for raw, row in zip(rows, cells):
        # numbers right, text left
        lines.append("  ".join(c.rjust(w) if v is None or isinstance(v, (int, float)) else c.ljust(w)
                               for v, c, w in zip(raw, row, widths)).rstrip())
    return "\n".join(lines)


def keys_of(rows):
    keys = []
    for row in rows:
        for k in row:
            if k not in keys and k not in HIDDEN_KEYS:
                keys.append(k)
    return keys


def generic_table(rows, markdown=False, keys=None):
    keys = keys or keys_of(rows)
    return render(keys, [[row.get(k) for k in keys] for row in rows], markdown)


def size_rank(name):
    return SIZE_ORDER.index(name) if name in SIZE_ORDER else len(SIZE_ORDER)


def fps_pivots(rows, markdown=False):
    """One table per XCLK and frame-buffer count: sizes down, qualities across,
    each cell "fps / average KB"."""
    measured = [r for r in rows if "fps" in r and "skip" not in r]
    out = []
    groups = sorted({(r.get("xclk"), r.get("fb")) for r in measured}, key=lambda g: (g[0] or 0, g[1] or 0))
    for xclk, fb in groups:
        sel = [r for r in measured if r.get("xclk") == xclk and r.get("fb") == fb]
        qs = sorted({r.get("q") for r in sel})
        sizes = sorted({r.get("size") for r in sel}, key=size_rank)
        table_rows = []
        for size in sizes:
            first = next(r for r in sel if r.get("size") == size)
            row = [size, f"{first.get('w')}x{first.get('h')}"]
            for q in qs:
                hit = [r for r in sel if r.get("size") == size and r.get("q") == q]
                row.append(f"{fmt(hit[-1].get('fps'))} / {fmt(hit[-1].get('kb_avg'))}" if hit else "")
            table_rows.append(row)
        title = f"Frame rate / average JPEG KB, XCLK {fmt(xclk)} MHz, {fmt(fb)} frame buffers"
        out.append(title + "\n" + render(["size", "pixels"] + [f"q={fmt(q)}" for q in qs], table_rows, markdown))
    return "\n\n".join(out)


SECTIONS = [
    # (title, kinds, columns or None for all)
    ("Boot", ["boot"], None),
    ("Sensor starts", ["sensor"], None),
    ("Frame-rate runs (all columns)", ["fps"],
     ["xclk", "size", "q", "fb", "secs", "frames", "fps", "fps_ts", "kb_avg", "kb_min", "kb_max", "mbps",
      "iv_ms", "iv_sd", "iv_max", "bad", "wrong", "fails", "skip", "temp", "heap_int", "psram"]),
    ("Sweeps", ["sweep_end"], None),
    ("Microphone, each second", ["mic"], None),
    ("Microphone, whole runs", ["mic_end"], None),
    ("Raw TCP to a listener, each second", ["tcp_sec"], None),
    ("Raw TCP to a listener", ["tcp"], None),
    ("HTTP blast, each second", ["blast_sec"], None),
    ("HTTP blast", ["blast"], None),
    ("MJPEG stream starts", ["stream_start"], None),
    ("MJPEG stream, each report", ["stream"], None),
    ("MJPEG streams, whole", ["stream_end"], None),
    ("Snapshots", ["snapshot"], None),
    ("Soak (temperature trend)", ["soak"], None),
    ("Soak, whole", ["soak_end"], None),
    ("Status lines", ["stat"], None),
    ("Memory", ["mem"], None),
    ("Wi-Fi", ["wifi"], None),
    ("Info", ["info"], None),
    ("Errors", ["err"], None),
]


def report(groups, markdown=False):
    parts = []
    if groups.get("fps"):
        parts.append(("Frame rates", fps_pivots(groups["fps"], markdown)))
    known = set()
    for title, kinds, cols in SECTIONS:
        known.update(kinds)
        rows = [r for k in kinds for r in groups.get(k, [])]
        if rows:
            parts.append((title, generic_table(rows, markdown, [c for c in cols if any(c in r for r in rows)]
                                               if cols else None)))
    for kind, rows in groups.items():
        if kind not in known and kind not in HIDDEN_KINDS:
            parts.append((f"Other: {kind}", generic_table(rows, markdown)))
    head = "## " if markdown else "== "
    return "\n\n".join(f"{head}{t}\n\n{body}" if markdown else f"{head}{t}\n{body}" for t, body in parts) + "\n"


def write_csv(groups, out_dir):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    for kind, rows in groups.items():
        if kind in HIDDEN_KINDS:
            continue
        keys = keys_of(rows)
        with open(out_dir / f"f0_{kind}.csv", "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(keys)
            for row in rows:
                w.writerow(["" if row.get(k) is None else row.get(k) for k in keys])


def check_send(commands):
    for c in commands:
        if c.strip().lower().startswith("wifi"):
            raise SystemExit("Refused: type wifi commands by hand in a serial terminal (pio device monitor).")


def capture(port, baud, sends, until, timeout, log_path):
    try:
        import serial  # pyserial, part of PlatformIO's Python
    except ImportError:
        raise SystemExit("pyserial is missing: run this with PlatformIO's Python, or pip install pyserial")
    lines = []
    log = open(log_path, "a", encoding="utf-8") if log_path else None
    deadline = time.monotonic() + timeout if timeout else None
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.5
    # Keep DTR and RTS low: on the chip's USB Serial/JTAG port some DTR/RTS
    # changes reset the chip, which would end a running measurement.
    ser.dtr = False
    ser.rts = False
    ser.open()
    with ser:
        for c in sends:
            ser.write((c + "\r\n").encode("utf-8"))
            time.sleep(0.3)
        buf = b""
        try:
            while deadline is None or time.monotonic() < deadline:
                buf += ser.read(4096)
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode("utf-8", "replace").rstrip("\r")
                    print(line, flush=True)
                    lines.append(line)
                    if log:
                        log.write(line + "\n")
                        log.flush()
                    parsed = parse_line(line)
                    if until and parsed and parsed[0] == until:
                        return lines
        except KeyboardInterrupt:
            pass
        finally:
            if log:
                log.close()
    return lines


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="*", help="saved console logs ('-' for stdin)")
    ap.add_argument("--md", action="store_true", help="Markdown tables")
    ap.add_argument("--csv", metavar="DIR", help="also write one CSV per line kind into DIR")
    ap.add_argument("--port", help="capture from this serial port instead (e.g. COM7)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--send", action="append", default=[], metavar="CMD",
                    help="a console command to send first (repeatable; never wifi)")
    ap.add_argument("--until", metavar="KIND", help="stop capturing after this line kind (e.g. sweep_end)")
    ap.add_argument("--timeout", type=float, default=0, help="stop capturing after this many seconds")
    ap.add_argument("--log", metavar="FILE", help="append the captured lines to FILE")
    args = ap.parse_args(argv)

    lines = []
    if args.port:
        check_send(args.send)
        lines = capture(args.port, args.baud, args.send, args.until, args.timeout, args.log)
    elif not args.logs:
        ap.error("give a log file, '-' for stdin, or --port")
    for name in args.logs:
        if name == "-":
            lines += sys.stdin.read().splitlines()
        else:
            lines += Path(name).read_text(encoding="utf-8", errors="replace").splitlines()

    groups = parse_lines(lines)
    if not groups:
        print("No F0 lines found.", file=sys.stderr)
        return 1
    print(report(groups, args.md))
    if args.csv:
        write_csv(groups, args.csv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
