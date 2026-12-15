#!/usr/bin/env python3
"""Endpoint checks against a running camera (report 066, B132).

    python tools/check_cam.py --host 192.168.1.57 [--token-file FILE] [--mdns] [--quick]

The token comes from VHSNETCAM_TOKEN or --token-file (its first line) and is
never printed. Checks: the token rule (401, then 429), /info, /status,
/controls (a write and its undo), /settings (validation, nothing changed),
/pair outside the window (403), a snapshot, /stream, /av (HELLO first, a
second stream gets 409), and with --mdns the _vhs-cam._tcp answer. Prints one
line per check and exits 1 if any failed. The camera's settings are left as
they were. Only standard-library Python.
"""
import argparse
import json
import os
import socket
import struct
import sys
import time
import urllib.error
import urllib.request

import vhsav

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print(f"{'PASS' if ok else 'FAIL'}  {name}{('  ' + detail) if detail else ''}", flush=True)
    return ok


class Cam:
    def __init__(self, host, token, timeout=10):
        self.host = host
        self.token = token
        self.timeout = timeout

    def req(self, path, method="GET", body=None, auth=True, headers=None):
        h = dict(headers or {})
        if auth:
            h["Authorization"] = "Bearer " + self.token
        data = None
        if body is not None:
            data = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        r = urllib.request.Request(f"http://{self.host}{path}", data=data, method=method, headers=h)
        try:
            with urllib.request.urlopen(r, timeout=self.timeout) as resp:
                return resp.status, dict(resp.headers), resp.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers), e.read()

    def json(self, path, method="GET", body=None, auth=True):
        st, _, raw = self.req(path, method, body, auth)
        try:
            return st, json.loads(raw.decode())
        except ValueError:
            return st, None


def check_auth(cam):
    st, _, _ = cam.req("/", auth=False)
    check("GET / without the token answers", st == 200)
    time.sleep(1.1)
    st, js = cam.json("/info", auth=False)
    check("GET /info without the token is 401", st == 401, f"status {st}")
    st, js = cam.json("/info", auth=False)
    check("a second failed attempt within 1 s is 429", st == 429, f"status {st}")
    time.sleep(1.1)
    bad = Cam(cam.host, "0" * 32)
    st, _ = bad.json("/status")
    check("a wrong token is 401", st == 401, f"status {st}")
    time.sleep(1.1)


def check_info(cam):
    st, info = cam.json("/info")
    ok = st == 200 and info and info.get("sensor") and info.get("sizes")
    check("GET /info", ok, f"sensor={info.get('sensor') if info else None} fw={info.get('fw') if info else None}")
    if info:
        names = [s["name"] for s in info["sizes"]]
        check("/info lists XGA and HD with their rates", "XGA" in names and "HD" in names, ",".join(names))
        check("/info has audio facts", info.get("audio", {}).get("rate") in (16000, 32000))
    st, status = cam.json("/status")
    check("GET /status", st == 200 and status and "camera" in status and "memory" in status,
          f"thermal={status.get('thermal') if status else None} temp={status.get('temp') if status else None}")
    return info


def check_controls(cam):
    st, js = cam.json("/controls")
    ok = st == 200 and js and isinstance(js.get("controls"), list)
    check("GET /controls", ok, f"{len(js['controls']) if ok else 0} controls")
    if not ok:
        return
    by = {c["id"]: c for c in js["controls"]}
    for need in ("brightness", "vflip", "hmirror", "awb", "aec"):
        check(f"/controls has {need}", need in by)
    if "vflip" in by:
        old = by["vflip"]["value"]
        st, js2 = cam.json("/controls", "POST", {"vflip": 1 - old})
        new = {c["id"]: c for c in js2["controls"]}["vflip"]["value"] if st == 200 and js2 else None
        check("POST /controls changes vflip", new == 1 - old, f"{old} -> {new}")
        st, js3 = cam.json("/controls", "POST", {"vflip": old})
        back = {c["id"]: c for c in js3["controls"]}["vflip"]["value"] if st == 200 and js3 else None
        check("POST /controls puts it back", back == old)
    st, js = cam.json("/controls", "POST", {"brightness": 99})
    check("an out-of-range value is 400", st == 400, f"{js.get('error') if js else st}")
    st, js = cam.json("/controls", "POST", {"nope": 1})
    check("an unknown control is 400", st == 400, f"{js.get('error') if js else st}")


def check_settings(cam):
    st, cur = cam.json("/settings")
    check("GET /settings", st == 200 and cur and "fps_cap" in cur, f"mode={cur.get('mode') if cur else None}")
    if not cur:
        return
    st, js = cam.json("/settings", "POST", {"fps_cap": cur["fps_cap"], "quality": cur["quality"]})
    check("POST /settings with the same values", st == 200 and js and not js.get("restart_needed"))
    st, js = cam.json("/settings", "POST", {"quality": 99})
    check("a bad quality is 400", st == 400)
    st, js = cam.json("/settings", "POST", {"ssid": "x", "password": "y"})
    check("Wi-Fi networks over HTTP are refused", st == 400 and js and js.get("error") == "usb_only")
    st, js = cam.json("/settings", "POST", {"ap_address": "8.8.8.1"})
    check("a public AP address is refused", st == 400)


def check_pair(cam):
    st, js = cam.json("/pair", "POST", {}, auth=False)
    check("POST /pair outside the window is 403", st == 403 and js and "token" not in js, f"status {st}")
    time.sleep(1.1)


def check_snapshot(cam, size=None):
    path = "/snapshot.jpg" + (f"?size={size}" if size else "")
    t0 = time.time()
    st, hdr, body = cam.req(path)
    dims = vhsav.jpeg_dims(body) if st == 200 else None
    check(f"GET {path}", st == 200 and vhsav.jpeg_whole(body) and dims is not None,
          f"{dims} {len(body) // 1024} KB in {time.time() - t0:.2f} s")
    return body if st == 200 else None


def check_stream(cam, secs=3.0):
    s = socket.create_connection((cam.host, 80), timeout=5)
    s.sendall(f"GET /stream HTTP/1.1\r\nHost: {cam.host}\r\nAuthorization: Bearer {cam.token}\r\n\r\n".encode())
    t0 = time.time()
    buf = b""
    while time.time() - t0 < secs:
        chunk = s.recv(65536)
        if not chunk:
            break
        buf += chunk
    s.close()
    head = buf[:400].decode("latin-1")
    frames = buf.count(b"Content-Type: image/jpeg")
    check("GET /stream is multipart MJPEG", "multipart/x-mixed-replace" in head and frames >= 5,
          f"{frames} frames in {secs:.0f} s")


def av_open(cam, query="video=1&audio=1"):
    s = socket.create_connection((cam.host, 80), timeout=5)
    s.sendall(f"GET /av?{query} HTTP/1.1\r\nHost: {cam.host}\r\nAuthorization: Bearer {cam.token}\r\n\r\n".encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
    head, _, rest = buf.partition(b"\r\n\r\n")
    return s, head.decode("latin-1"), rest


def check_av(cam, secs=5.0):
    s, head, rest = av_open(cam)
    ok_head = head.startswith("HTTP/1.1 200") and "application/x-vhs-av" in head
    check("GET /av answers application/x-vhs-av", ok_head, head.split("\r\n")[0])
    if not ok_head:
        s.close()
        return
    # A second stream while this one runs: 409.
    st, _, body = cam.req("/stream")
    check("a second stream gets 409", st == 409, f"status {st}")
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
    t0 = time.monotonic()
    try:
        while time.monotonic() - t0 < secs:
            r = vhsav.read_record(read, time.monotonic)
            if r is None:
                break
            an.add(r)
    except (OSError, vhsav.ProtocolError) as e:
        check("the /av stream reads cleanly", False, str(e))
    s.close()
    sm = an.summary()
    check("/av starts with HELLO", an.hello is not None)
    check("/av has JPEG, PCM, CLOCK and STATS records",
          all(sm["records"].get(k, 0) > 0 for k in ("JPEG", "PCM", "CLOCK", "STATS")), json.dumps(sm["records"]))
    check("/av has no sequence or position problems", not sm["problems"], "; ".join(sm["problems"][:3]))
    if "video" in sm:
        check("/av frames are whole JPEGs", sm["video"]["not_whole"] == 0,
              f"fps={sm['video']['fps']} kb_avg={sm['video']['kb_avg']}")


def mdns_query(name="_vhs-cam._tcp.local", timeout=3.0):
    """One-shot mDNS PTR query; returns the instance names answered."""
    qname = b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\x00"
    pkt = struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + qname + struct.pack(">HH", 12, 0x8001)   # PTR, QU
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.settimeout(0.5)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
    s.sendto(pkt, ("224.0.0.251", 5353))
    found = []
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            data, addr = s.recvfrom(4096)
        except socket.timeout:
            continue
        if b"_vhs-cam" in data:
            found.append(addr[0])
    s.close()
    return sorted(set(found))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--token-file")
    ap.add_argument("--mdns", action="store_true")
    ap.add_argument("--quick", action="store_true", help="skip the stream checks")
    a = ap.parse_args(argv)
    token = ""
    if a.token_file:
        with open(a.token_file, encoding="utf-8") as f:
            token = f.readline().strip()
    token = token or os.environ.get("VHSNETCAM_TOKEN", "").strip()
    if not token:
        ap.error("no token: set VHSNETCAM_TOKEN or give --token-file")
    cam = Cam(a.host, token)
    check_auth(cam)
    check_info(cam)
    check_controls(cam)
    check_settings(cam)
    check_pair(cam)
    check_snapshot(cam)
    if not a.quick:
        check_stream(cam)
        time.sleep(0.5)
        check_av(cam)
        time.sleep(1.0)
        check_snapshot(cam, "QXGA")
    if a.mdns:
        found = mdns_query()
        check("mDNS answers _vhs-cam._tcp", bool(found), ",".join(found))
    failed = [n for n, ok in RESULTS if not ok]
    print(f"{len(RESULTS) - len(failed)} of {len(RESULTS)} checks passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
