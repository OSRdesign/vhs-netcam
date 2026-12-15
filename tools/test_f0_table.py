"""Tests for f0_table.py.  Run: python -m unittest discover -s tools -p "test_*.py" """
import io
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

import f0_table

SAMPLE = """\
vhs-netcam F0 probe 0.0.1-f0. Type help.
F0 boot fw=0.0.1-f0 proto=1 idf=v5.5.4 chip=esp32s3 rev=0.2 cores=2 cpu_mhz=240 flash_mb=8 psram_mb=8 id=1a2b3c reset=power_on temp=31.5 up=0
F0 mem tag=boot heap_int=301 heap_int_min=300 heap_int_big=200 psram=8100 psram_min=8100 psram_big=8000
I (1234) some_tag: an ESP-IDF log line
F0 wifi state=connected ip=192.168.1.50 rssi=-52 ch=6 join_ms=2100 ps=none
F0 http ip=192.168.1.50 token=0123456789abcdef0123456789abcdef
  Stream:   http://192.168.1.50/stream?t=0123456789abcdef0123456789abcdef&size=SVGA&q=12
> sweep sizes=VGA,HD q=10,12
F0 sensor xclk=20 fb=2 ok=1 sensor=OV3660 pid=3660 max=QXGA init_ms=420 heap_int=250 psram=6800
F0 fps xclk=20 size=HD w=1280 h=720 q=10 fb=2 secs=10.00 frames=120 fps=12.00 fps_ts=12.01 kb_avg=80.5 kb_min=70.0 kb_max=90.1 mbps=7.91 iv_ms=83.3 iv_sd=1.2 iv_max=90.0 bad=0 wrong=0 fails=0 temp=45.5 up=60 heap_int=240 psram=6700
F0 fps xclk=20 size=VGA w=640 h=480 q=10 fb=2 secs=10.00 frames=250 fps=25.00 fps_ts=25.0 kb_avg=30.0 kb_min=28.0 kb_max=33.0 mbps=6.14 iv_ms=40.0 iv_sd=0.5 iv_max=41.0 bad=0 wrong=0 fails=0 temp=44.0 up=40 heap_int=240 psram=6700
F0 fps xclk=20 size=VGA w=640 h=480 q=12 fb=2 secs=10.00 frames=250 fps=25.00 fps_ts=25.0 kb_avg=25.0 kb_min=23.0 kb_max=27.0 mbps=5.12 iv_ms=40.0 iv_sd=0.5 iv_max=41.0 bad=0 wrong=0 fails=0 temp=44.5 up=50 heap_int=240 psram=6700
F0 fps xclk=20 size=QXGA w=2048 h=1536 q=10 fb=2 skip=above_sensor_max
sweF0 fps xclk=16 size=HD w=1280 h=720 q=12 fb=2 secs=10.00 frames=100 fps=10.00 fps_ts=10.0 kb_avg=70.0 kb_min=60 kb_max=80 mbps=5.73 iv_ms=100 iv_sd=2 iv_max=110 bad=0 wrong=0 fails=0 temp=- up=70 heap_int=240 psram=6700
F0 sweep_end runs=4 secs=55.0 reason=done temp=46.0 up=75
F0 mic sec=1 rate=16000 got=16000 rms_dbfs=-52.3 peak_dbfs=-30.1 dc=-310.5 min=-1200 max=800 clipped=0 ovf=0 rd_err=0
F0 mic_end secs=5.00 rate=16000 samples=80000 rate_meas=16000.2 rms_dbfs=-51.0 peak_dbfs=-28.0 dc=-311.0 min=-1300 max=900 clipped=0 ovf=0 rd_err=0 temp=46.0
F0 tcp secs=10.01 bytes=20000000 mbps=15.98 reason=done rssi=-55 ch=6 ps=none temp=47.0 up=200
F0 soak t=5 size=HD q=12 xclk=20 fps=12.00 kb_avg=70.0 fails=0 temp=48.0 heap_int=240 psram=6700 rssi=-55
F0 err in=mic err=ESP_ERR_INVALID_STATE
"""


class ParseLine(unittest.TestCase):
    def test_plain_line(self):
        kind, f = f0_table.parse_line("F0 fps size=HD q=12 fps=14.99 temp=- note=x_y")
        self.assertEqual(kind, "fps")
        self.assertEqual(f, {"size": "HD", "q": 12, "fps": 14.99, "temp": None, "note": "x_y"})

    def test_line_after_typed_echo(self):
        parsed = f0_table.parse_line("sweF0 mic sec=1 rms_dbfs=-50.0\r\n")
        self.assertEqual(parsed, ("mic", {"sec": 1, "rms_dbfs": -50.0}))

    def test_kind_without_fields(self):
        self.assertEqual(f0_table.parse_line("F0 ping"), ("ping", {}))

    def test_not_f0(self):
        for line in ["", "I (12) wifi: hello", "F0", "F0 fps q 12", "  Stream: http://x/"]:
            self.assertIsNone(f0_table.parse_line(line), line)

    def test_negative_and_text_values(self):
        _, f = f0_table.parse_line("F0 wifi state=disconnected reason=201 hint=network_not_found:check_name rssi=-70")
        self.assertEqual(f["reason"], 201)
        self.assertEqual(f["rssi"], -70)
        self.assertEqual(f["hint"], "network_not_found:check_name")


class Report(unittest.TestCase):
    def setUp(self):
        self.groups = f0_table.parse_lines(SAMPLE.splitlines())

    def test_groups(self):
        self.assertEqual(len(self.groups["fps"]), 5)
        self.assertEqual(len(self.groups["mic"]), 1)
        self.assertIn("http", self.groups)

    def test_pivot(self):
        text = f0_table.fps_pivots(self.groups["fps"])
        self.assertIn("XCLK 16 MHz", text)
        self.assertIn("XCLK 20 MHz", text)
        lines = text.splitlines()
        # sizes in sensor order: VGA before HD; the skipped QXGA run is left out
        vga = next(i for i, l in enumerate(lines) if l.startswith("VGA"))
        hd = max(i for i, l in enumerate(lines) if l.startswith("HD"))
        self.assertLess(vga, hd)
        self.assertIn("25 / 30", lines[vga])
        self.assertIn("25 / 25", lines[vga])
        self.assertFalse(any(l.startswith("QXGA") for l in lines))

    def test_report_hides_the_token(self):
        text = f0_table.report(self.groups)
        self.assertNotIn("0123456789abcdef", text)
        self.assertIn("Frame rates", text)
        self.assertIn("Microphone, whole runs", text)
        self.assertIn("above_sensor_max", text)
        self.assertIn("ESP_ERR_INVALID_STATE", text)

    def test_markdown(self):
        text = f0_table.report(self.groups, markdown=True)
        self.assertIn("## Frame rates", text)
        self.assertIn("| size | pixels | q=10 | q=12 |", text)

    def test_csv(self):
        with tempfile.TemporaryDirectory() as d:
            f0_table.write_csv(self.groups, d)
            names = sorted(p.name for p in Path(d).iterdir())
            self.assertIn("f0_fps.csv", names)
            self.assertNotIn("f0_http.csv", names)
            head = (Path(d) / "f0_fps.csv").read_text(encoding="utf-8").splitlines()[0]
            self.assertTrue(head.startswith("xclk,size,w,h,q,fb"))

    def test_main_with_file(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "f0.txt"
            log.write_text(SAMPLE, encoding="utf-8")
            out = io.StringIO()
            with redirect_stdout(out):
                rc = f0_table.main([str(log)])
            self.assertEqual(rc, 0)
            self.assertIn("Soak (temperature trend)", out.getvalue())


class Safety(unittest.TestCase):
    def test_refuses_wifi_commands(self):
        for cmd in ["wifi add", "  WIFI forget", "wifi"]:
            with self.assertRaises(SystemExit):
                f0_table.check_send([cmd])
        f0_table.check_send(["sweep", "mic secs=5", "info"])


if __name__ == "__main__":
    unittest.main()
