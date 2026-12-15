#!/usr/bin/env python3
"""Pulls the camera's /av stream for a while and checks it (tools/vhsav.py).

    python tools/av_client.py --host 192.168.1.57 --secs 60 [--size XGA] [--q 12]
           [--video 1] [--audio 1] [--fps 0] [--save stream.vhsav] [--every 10]

The token comes from VHSNETCAM_TOKEN or --token-file (its first line); it goes
in an Authorization header and is never printed. Prints a progress line every
--every seconds and a JSON summary at the end: frames per second, Mbit/s,
sequence gaps, sound continuity, the sound's and the device's clocks, and how
old picture and sound are when they arrive. Exit code 0 when no problem was
found. Only standard-library Python.
"""
import argparse
import json
import os
import socket
import sys
import time

import vhsav


def read_token(a):
    if a.token_file:
        with open(a.token_file, encoding="utf-8") as f:
            return f.readline().strip()
    return os.environ.get("VHSNETCAM_TOKEN", "").strip()


def open_av(host, port, path, token, timeout):
    """Sends the request; returns (socket, status, headers, first body bytes)."""
    s = socket.create_connection((host, port), timeout=timeout)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    req = (f"GET {path} HTTP/1.1\r\nHost: {host}\r\nAuthorization: Bearer {token}\r\n"
           f"Connection: close\r\n\r\n").encode()
    s.sendall(req)
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
        if len(buf) > 65536:
            break
    head, _, rest = buf.partition(b"\r\n\r\n")
    lines = head.decode("latin-1").split("\r\n")
    parts = lines[0].split(" ", 2) if lines else []
    status = int(parts[1]) if len(parts) > 1 and parts[1].isdigit() else 0
    headers = {}
    for line in lines[1:]:
        k, _, v = line.partition(":")
        headers[k.strip().lower()] = v.strip()
    return s, status, headers, rest


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--token-file")
    ap.add_argument("--secs", type=float, default=30)
    ap.add_argument("--size")
    ap.add_argument("--q", type=int)
    ap.add_argument("--fps", type=int)
    ap.add_argument("--video", type=int, default=1)
    ap.add_argument("--audio", type=int, default=1)
    ap.add_argument("--save", help="write the raw records to this file")
    ap.add_argument("--every", type=float, default=10)
    ap.add_argument("--json", help="write the summary to this file too")
    a = ap.parse_args(argv)
    token = read_token(a)
    if not token:
        ap.error("no token: set VHSNETCAM_TOKEN or give --token-file")
    q = [f"video={a.video}", f"audio={a.audio}"]
    if a.size:
        q.append(f"size={a.size}")
    if a.q is not None:
        q.append(f"q={a.q}")
    if a.fps is not None:
        q.append(f"fps={a.fps}")
    path = "/av?" + "&".join(q)
    t_start = time.monotonic()
    s, status, headers, rest = open_av(a.host, a.port, path, token, 5)
    token = None
    if status != 200:
        body = rest
        try:
            s.settimeout(2)
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                body += chunk
        except OSError:
            pass
        print(json.dumps({"status": status, "body": body.decode(errors="replace")[:300]}))
        return 2
    s.settimeout(5)
    pending = bytearray(rest)

    def read(n):
        while len(pending) < n:
            chunk = s.recv(65536)
            if not chunk:
                break
            pending.extend(chunk)
        out = bytes(pending[:n])
        del pending[:n]
        return out

    an = vhsav.Analyzer()
    save = open(a.save, "wb") if a.save else None
    next_print = time.monotonic() + a.every
    last_count = 0
    last_bytes = 0
    last_t = time.monotonic()
    err = None
    try:
        while time.monotonic() - t_start < a.secs:
            r = vhsav.read_record(read, time.monotonic)
            if r is None:
                err = "the camera closed the stream"
                break
            an.add(r)
            if save:
                save.write(vhsav.encode(r.type, r.payload, r.seq, r.t_us, r.flags))
            now = time.monotonic()
            if now >= next_print:
                frames = an.count.get(vhsav.JPEG, 0)
                st = an.stats[-1] if an.stats else {}
                print(f"[{now - t_start:6.1f}s] fps={(frames - last_count) / (now - last_t):5.2f} "
                      f"mbps={(an.bytes - last_bytes) * 8 / (now - last_t) / 1e6:5.2f} "
                      f"pcm={an.count.get(vhsav.PCM, 0)} temp={st.get('temp')} heap_int={st.get('heap_int')} "
                      f"camera={st.get('camera')} thermal={st.get('thermal')}", flush=True)
                last_count, last_bytes, last_t = frames, an.bytes, now
                next_print += a.every
    except (OSError, vhsav.ProtocolError) as e:
        err = str(e)
    finally:
        s.close()
        if save:
            save.close()
    summary = an.summary()
    summary["request"] = path
    if err:
        summary["error"] = err
    text = json.dumps(summary, indent=1)
    print(text)
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            f.write(text)
    return 1 if summary["problems"] or err else 0


if __name__ == "__main__":
    sys.exit(main())
