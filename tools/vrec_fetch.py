#!/usr/bin/env python3
"""Fetch recordings from the camera's microSD card over Wi-Fi (the /sd endpoints).

    python tools/vrec_fetch.py --host 192.168.1.57 --token TOKEN list
    python tools/vrec_fetch.py --host 192.168.1.57 --token TOKEN get rec-0001.vrec [--sha256 HEX] [--out DIR]
    python tools/vrec_fetch.py --host 192.168.1.57 --token TOKEN del rec-0001.vrec

The token is the pairing token (POST /pair, or the console's `token show`);
set VHSNETCAM_TOKEN. It is sent in an Authorization header, not in the URL.
`get` resumes a partial download (HTTP Range), then prints the size, the speed
and the SHA-256; with --sha256 (from the console's `sdsum` or `NC rec_sum`) it
also says whether they match. Only standard-library Python.
"""
import argparse
import hashlib
import json
import os
import sys
import time
import urllib.error
import urllib.request


def request(a, path, method="GET", headers=None):
    h = {"Authorization": "Bearer " + a.token}
    h.update(headers or {})
    req = urllib.request.Request(f"http://{a.host}{path}", method=method, headers=h)
    return urllib.request.urlopen(req, timeout=a.timeout)


def cmd_list(a):
    with request(a, "/sd/list") as r:
        data = json.load(r)
    for f in data.get("files", []):
        print(f"{f['name']}  {f['size']} bytes{'  (recording)' if f.get('recording') else ''}")
    print(f"free {data.get('free_mb')} MB of {data.get('total_mb')} MB")
    return 0


def cmd_get(a):
    os.makedirs(a.out, exist_ok=True)
    dest = os.path.join(a.out, a.name)
    part = dest + ".part"
    have = os.path.getsize(part) if os.path.exists(part) else 0
    headers = {"Range": f"bytes={have}-"} if have else {}
    t0 = time.time()
    got = 0
    total = None
    try:
        with request(a, f"/sd/get?f={a.name}", headers=headers) as r:
            if have and r.status != 206:
                have = 0          # the server sent the whole file
            cr = r.headers.get("Content-Range")
            if cr and "/" in cr:
                total = int(cr.rsplit("/", 1)[1])
            elif r.headers.get("Content-Length"):
                total = have + int(r.headers["Content-Length"])
            with open(part, "ab" if have else "wb") as f:
                while True:
                    chunk = r.read(65536)
                    if not chunk:
                        break
                    f.write(chunk)
                    got += len(chunk)
    except urllib.error.HTTPError as e:
        print(f"error: HTTP {e.code} {e.read().decode(errors='replace').strip()}", file=sys.stderr)
        return 1
    except (OSError, urllib.error.URLError) as e:
        print(f"error: {e} (run again to resume from {have + got} bytes)", file=sys.stderr)
        return 1
    secs = time.time() - t0
    size = os.path.getsize(part)
    if total is not None and size != total:
        print(f"error: {size} of {total} bytes; run again to resume", file=sys.stderr)
        return 1
    os.replace(part, dest)
    h = hashlib.sha256()
    with open(dest, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    digest = h.hexdigest()
    mbps = got / secs / 1e6 if secs > 0 else 0
    print(json.dumps({"file": dest, "bytes": size, "fetched": got, "resumed_from": have,
                      "secs": round(secs, 2), "MBps": round(mbps, 3), "Mbit_s": round(mbps * 8, 2),
                      "sha256": digest,
                      "sha256_match": (digest == a.sha256.lower()) if a.sha256 else None}))
    return 0 if not a.sha256 or digest == a.sha256.lower() else 3


def cmd_del(a):
    try:
        with request(a, f"/sd/del?f={a.name}", method="POST") as r:
            print(r.read().decode().strip())
    except urllib.error.HTTPError as e:
        print(f"error: HTTP {e.code} {e.read().decode(errors='replace').strip()}", file=sys.stderr)
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--token", default=os.environ.get("VHSNETCAM_TOKEN"))
    ap.add_argument("--timeout", type=float, default=30)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    g = sub.add_parser("get")
    g.add_argument("name")
    g.add_argument("--out", default=".")
    g.add_argument("--sha256")
    d = sub.add_parser("del")
    d.add_argument("name")
    a = ap.parse_args(argv)
    if not a.token:
        ap.error("--token (or VHSNETCAM_TOKEN) is needed: type token show on the serial console")
    return {"list": cmd_list, "get": cmd_get, "del": cmd_del}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
