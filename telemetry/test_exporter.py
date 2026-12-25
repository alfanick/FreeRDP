#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the compiled endpoint and a real private Prometheus scrape."""
import argparse
import contextlib
import http.client
import importlib.util
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock
from urllib.parse import urlencode

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("management", ROOT / "packaging/console-rdp/runtime/telemetry.py")
management = importlib.util.module_from_spec(spec)
spec.loader.exec_module(management)


def free_port(family=socket.AF_INET):
    with socket.socket(family) as sock:
        sock.bind(("::1" if family == socket.AF_INET6 else "127.0.0.1", 0))
        return sock.getsockname()[1]


def sample():
    return dict(v=1, active=1, uptime_ms=40000, sample_ms=time.monotonic_ns() // 1_000_000, sessions=3, disconnects=2, session_ms=1122,
                input="XTest", desktop="X11", transport="TCP", codec="Progressive", encoder="software",
                quality="auto", udp_state="client_zero_flags", udp_client_flags=0, udp_server_flags=513,
                requested_codec="auto", negotiated_codec="tiles", fallback_reason="client_unsupported",
                ack_hist=list(range(14)), ack_sum_ms=3344, encode_hist=[1]*14, encode_sum_ms=1,
                frames=1, fps=34, hardware=False, rtt_ms=14, limit_kbps=100000, tcp_sent=4294967297,
                udp_sent=0, capture_width=3840, surface_height=2756,
                dynamic_listening=1, dynamic_session=1, dynamic_exact=1, dynamic_grace=0,
                dynamic_resizes=3, dynamic_fallbacks=1, dynamic_restore_failures=0,
                dynamic_requested_width=2752, dynamic_requested_height=1976, dynamic_resize_ms=213,
                devices=dict(speaker_format=0xa106, speaker_bytes=321, speaker_active=1,
                             camera_front_frames=3, camera_front_hw=0, camera_front_bytes=1024,
                             camera_front_active=1, input_keyboard=12, drive_read_bytes=42, drive_write_bytes=21,
                             clipboard_to_client=7))


def wait_for(check, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if value := check():
                return value
        except OSError:
            pass
        time.sleep(.05)
    raise AssertionError("Timed out waiting for " + str(check))


def fetch(port, target="/metrics", method="GET", host="127.0.0.1"):
    conn = http.client.HTTPConnection(host, port, timeout=2)
    try:
        conn.request(method, target)
        response = conn.getresponse()
        return response.status, response.getheader("Content-Type"), response.read().decode()
    finally:
        conn.close()


@contextlib.contextmanager
def process(command, **kwargs):
    child = subprocess.Popen(command, **kwargs)
    try:
        yield child
    finally:
        if child.poll() is None:
            child.terminate()
            child.wait(10)


class Telemetry(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cfg = self.root / ".config/console-rdp"
        self.cfg.mkdir(parents=True, mode=0o700)
        self.sock = self.root / "console-rdp-telemetry.sock"
        self.env = dict(os.environ, HOME=tmp.name, XDG_RUNTIME_DIR=tmp.name,
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + tmp.name + "/no-bus")
        self.env.pop("NOTIFY_SOCKET", None)
        self.port = free_port()
        self.bind = f"127.0.0.1:{self.port}"
        self.config("telemetry.conf", f"BIND={self.bind}\n")

    def config(self, name, text):
        (self.cfg / name).write_text(text)
        (self.cfg / name).chmod(0o600)

    def send(self, obj):
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.sendto(obj if isinstance(obj, bytes) else json.dumps(obj).encode(), str(self.sock))

    def start(self):
        return process([ARGS.binary], env=self.env)

    def metrics(self, text):
        def check():
            status, content, body = fetch(self.port)
            self.assertEqual(status, 200)
            self.assertIn("version=0.0.4", content)
            return body if text in body else None
        return wait_for(check)

    def test_http_and_lifecycle(self):
        with self.start():
            wait_for(self.sock.exists)
            self.assertEqual(self.sock.stat().st_mode & 0o777, 0o600)
            self.assertIn('state="unhealthy"', self.metrics("console_rdp_server_up 0"))
            self.assertEqual(fetch(self.port, "/healthz")[2], "ok\n")
            self.assertEqual(fetch(self.port, "/control")[0], 404)
            self.assertEqual(fetch(self.port, "/metrics", "POST")[0], 405)
            self.assertEqual(fetch(self.port, "/metrics", "HEAD")[2], "")
            for data in (b"broken", b"x"*8193, dict(sample(), ack_hist=[]), dict(sample(), v=2)):
                self.send(data)
            self.metrics("console_rdp_exporter_collection_errors_total 4")
            self.send(sample())
            with socket.create_connection(("127.0.0.1", self.port)) as slow:
                slow.sendall(b"GET /metrics HTTP/1.1\r\n")
                body = self.metrics("console_rdp_sessions_active 1")
            for line in ('console_rdp_transmitted_bytes_total{transport="tcp"} 4294967297',
                         'console_rdp_component_bytes_total{component="drive",name="redirected",direction="from_client"} 42',
                         'console_rdp_frame_ack_seconds_bucket{le="+Inf"} 13',
                         'console_rdp_frame_ack_seconds_sum 3.344', 'console_rdp_frame_ack_seconds_count 13',
                         'console_rdp_graphics_info{codec="progressive",encoder="software",quality="auto"} 1',
                         'console_rdp_udp_info{state="client_zero_flags"} 1', 'console_rdp_round_trip_time_seconds 0.014',
                         'console_rdp_dynamic_requested_width_pixels 2752', 'console_rdp_dynamic_exact 1',
                         'console_rdp_dynamic_resize_duration_seconds 0.213',
                         'console_rdp_dynamic_resizes_total 3', 'console_rdp_dynamic_fallbacks_total 1',
                         'console_rdp_dynamic_restore_failures_total 0',
                         'console_rdp_bandwidth_limit_bytes_per_second 12500000'):
                self.assertIn(line+"\n", body)
            subprocess.run([ARGS.promtool, "check", "metrics"], input=body, text=True, check=True)
            self.send(dict(sample(), codec='secret"\nattack 1', desktop="secret", transport="secret", sessions=4))
            self.assertNotIn("secret", self.metrics("console_rdp_sessions_total 4"))
            self.send(dict(sample(), active=0, disconnects=3))
            idle = self.metrics("console_rdp_sessions_active 0")
            self.assertNotIn("console_rdp_session_info", idle)
            self.assertNotIn("component_active", idle)
            self.assertIn("console_rdp_sessions_total 3", idle)
            self.assertIn("console_rdp_frame_ack_seconds_count 13", idle)
            self.send(dict(sample(), sample_ms=1))
            self.metrics("console_rdp_exporter_collection_errors_total 5")
            # A delayed datagram must not overwrite a newer sample.
            self.assertIn("console_rdp_sessions_active 0", fetch(self.port)[2])
            time.sleep(10.1)
            self.assertNotIn("console_rdp_sessions_active", self.metrics("console_rdp_server_up 0"))
        self.assertFalse(self.sock.exists())

    def test_address_change_and_port_conflict(self):
        with self.start() as child:
            wait_for(self.sock.exists)
            with self.start() as conflicting:
                self.assertNotEqual(conflicting.wait(4), 0)
            self.assertEqual(fetch(self.port)[0], 200)
            self.config("telemetry.conf", "BIND=auto\n")
            self.config("network.conf", "INTERFACE=missingXYZ\nADDRESS=auto4\nPORT=3389\nMONITOR=0\n")
            self.assertNotEqual(child.wait(7), 0)
        with self.start() as child:
            self.assertNotEqual(child.wait(5), 0)
        self.assertFalse(self.sock.exists())

    def test_crash_recovery(self):
        with self.start() as child:
            wait_for(self.sock.exists)
            child.kill()
            child.wait(5)
        self.assertTrue(self.sock.exists())
        with self.start():
            self.metrics("console_rdp_server_up 0")
            self.send(sample())
            self.metrics("console_rdp_sessions_active 1")
        self.assertFalse(self.sock.exists())

    def test_automatic(self):
        self.config("telemetry.conf", "BIND=auto\n")
        self.config("network.conf", "INTERFACE=lo\nADDRESS=auto4\nPORT=3389\nMONITOR=0\n")
        with self.start():
            wait_for(self.sock.exists)
            self.assertEqual(fetch(9339)[0], 200)
        self.config("network.conf", "INTERFACE=lo\nADDRESS=auto4\nPORT=9339\nMONITOR=0\n")
        with self.start() as child:
            self.assertNotEqual(child.wait(5), 0)

    def test_ipv6(self):
        try:
            port = free_port(socket.AF_INET6)
        except OSError:
            self.skipTest("no IPv6 loopback")
        self.config("telemetry.conf", f"BIND=[::1]:{port}\n")
        with self.start():
            wait_for(self.sock.exists)
            self.assertEqual(fetch(port, host="::1")[0], 200)

    def test_cli(self):
        for bind in ("0.0.0.0:9339", "[::]:9339", "127.0.0.1:80", "[fd00::8]:65535"):
            self.assertEqual(management.address(bind)[0], bind)
        for unsafe in ("host:123", ":80", "::1:9339", "0.0.0.0:0", "127.0.0.1:65536", "127.0.0.1:1\n"):
            with self.assertRaises(ValueError):
                management.address(unsafe)
        calls = []

        def manager(*args):
            calls.append(args)
            if args[0] == "restart":
                raise management.setup.SetupError("address in use")
            return "UnitFileState=enabled\nActiveState=active\nStatusText=http://127.0.0.1:9339/metrics"

        with mock.patch.object(management.setup, "packaged_telemetry", return_value=True) as packaged, \
             mock.patch.object(management, "CONFIG", self.cfg / "telemetry.conf"), \
             mock.patch.object(management.setup, "CONFIG", self.cfg), mock.patch.object(management, "manager", manager):
            packaged.return_value = False
            with self.assertRaises(management.setup.SetupError):
                management.enable("127.0.0.1:2")
            with self.assertRaises(management.setup.SetupError):
                management.disable()
            self.assertEqual(calls, [("daemon-reload",)] * 2)
            packaged.return_value = True
            with mock.patch.object(management.setup, "NIX_PACKAGE", True), \
                 mock.patch.object(management.setup, "enable_nix_telemetry", side_effect=management.setup.SetupError):
                with self.assertRaises(management.setup.SetupError):
                    management.enable("127.0.0.1:2")
            self.assertFalse(any(call[0] in ("stop", "disable", "restart") for call in calls))
            self.assertEqual(management.status()["bind"], self.bind)
            with self.assertRaises(management.setup.SetupError):
                management.enable("127.0.0.1:2")
            self.assertEqual(management.status()["bind"], self.bind)
            self.assertIn(("start", management.UNIT), calls)
            management.disable()
            self.assertFalse(management.CONFIG.exists())
            self.assertTrue(all("console-rdp.service" not in call for call in calls))

    def test_documented_queries(self):
        doc = (ROOT / "telemetry/observability.md").read_text()
        config = self.root / "prometheus.yml"
        config.write_text(doc.split("```yaml\n", 1)[1].split("```", 1)[0])
        subprocess.run([ARGS.promtool, "check", "config", config], check=True)
        hub = json.loads(doc.split("```json\n", 1)[1].split("```", 1)[0])
        expressions = [hub["health_query"], *hub["metrics"].values(),
                       *re.findall(r"```promql\n(.*?)\n```", doc, re.S)]
        rules = [{"record": f"test_query_{i}", "expr": expr} for i, expr in enumerate(expressions)]
        path = self.root / "queries.yml"
        path.write_text(json.dumps({"groups": [{"name": "guide", "rules": rules}]}))
        subprocess.run([ARGS.promtool, "check", "rules", path], check=True)

    def test_real_scrape(self):
        port = free_port()
        config = self.root / "prometheus.yml"
        config.write_text(f"""global:
  scrape_interval: 1s
  scrape_timeout: 900ms
scrape_configs:
  - job_name: console-rdp
    static_configs:
      - targets: ['127.0.0.1:{self.port}']
        labels:
          service: console-rdp
          host: desktop
          site: lab
""")
        subprocess.run([ARGS.promtool, "check", "config", config], check=True)
        with self.start(), process([ARGS.prometheus, f"--config.file={config}",
                                    f"--storage.tsdb.path={self.root}/tsdb",
                                    f"--web.listen-address=127.0.0.1:{port}", "--log.level=error"]):
            wait_for(self.sock.exists)

            def check():
                self.send(sample())
                query = 'console_rdp_frames_per_second{service="console-rdp",host="desktop",site="lab"}'
                code, _, body = fetch(port, "/api/v1/query?" + urlencode(dict(query=query)))
                if code == 200:
                    results = json.loads(body)["data"]["result"]
                    return results and results[0]["value"][1] == "34"
                return False
            wait_for(check, 25)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--promtool", default="promtool")
    parser.add_argument("--prometheus", default="prometheus")
    ARGS = parser.parse_args()
    ARGS.binary = ARGS.binary.resolve()
    unittest.main(argv=sys.argv[:1], verbosity=2)
