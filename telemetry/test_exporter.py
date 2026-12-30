#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the compiled endpoint and a real private Prometheus scrape."""
import argparse
import contextlib
import http.client
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import runpy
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


def speaker_sample():
    snap = sample()
    d = snap["devices"]
    d.update(speaker_bps=128000, speaker_queue_frames=1440, speaker_protected=1,
             speaker_recovery=0, speaker_confirmation_age_ms=1625,
             speaker_drop_frames=480, speaker_hole_frames=48,
             speaker_errors=3, speaker_protected_ms=1500, speaker_recoveries=5,
             speaker_throttle_ms=200, speaker_late=4, speaker_changes=2,
             speaker_normal_ms=1300, speaker_reduced_ms=920, speaker_emergency_ms=0)
    for key in ("speaker_wait", "speaker_gap", "speaker_confirm"):
        # The sound thread increments disjoint bins. The exported histogram
        # must be cumulative and include observations beyond the final bound.
        d.update({f"{key}_{i}": 0 for i in range(14)})
        d[key + "_0"] = 3
        d[key + "_7"] = 1
        d[key + "_13"] = 1
        d[key + "_sum_ms"] = 3053
    return snap


def pen_sample():
    snap = speaker_sample()
    d = snap["devices"]
    d.update(input_pen=231, pen_contacts=219, pen_strokes=4, pen_pressures=218,
             pen_changes=96, pen_frames=102, pen_tiles=203, pen_bytes=12346)
    for key, index, elapsed in (("pen_capture", 2, 5), ("pen_frame", 4, 14), ("pen_ack", 6, 29)):
        for i in range(14):
            d[f"{key}_{i}"] = 100 if i == index else 0
        d[key + "_sum_ms"] = 100 * elapsed
    return snap


def scheduler_sample():
    snap = pen_sample()
    snap.update(scheduler_enabled=True, scheduler_pressure=2, scheduler_recovering=True,
                scheduler_eligible_cpus=4, scheduler_physical_cores=2, scheduler_quota_milli=1500,
                scheduler_cpu_weight=100, scheduler_worker_limit=1, scheduler_role_mask=3,
                scheduler_psi_ppm=125000, scheduler_graphics_us=1500000, scheduler_graphics_passes=123,
                scheduler_worker_queue_us=9500, scheduler_worker_jobs=400, scheduler_cpu_us=530,
                scheduler_throttles=7, scheduler_throttled_us=1250, scheduler_healthy_us=2000000,
                scheduler_busy_us=900000, scheduler_contended_us=600000, scheduler_saturated_us=0,
                scheduler_runqueue_actions=2, scheduler_quota_actions=1, scheduler_stall_actions=3,
                scheduler_recover_actions=5, scheduler_peer_cpu_us=352000, scheduler_peer_runnable_us=5300,
                scheduler_peer_dispatches=629, scheduler_peer_lock_us=240, scheduler_peer_drain_us=19800,
                scheduler_audio_cpu_us=86000, scheduler_audio_runnable_us=1200, scheduler_audio_dispatches=60,
                scheduler_audio_lock_us=4999, scheduler_audio_drain_us=4000)
    return snap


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
            for data in (b"broken", b"x"*16385, dict(sample(), ack_hist=[]), dict(sample(), v=2)):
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

    def test_predictive(self):
        tcp = dict(samples=300, rate_samples=26, resets=1, rejected=2, base_ms=24,
                   queue_ms=40, safe_kbps=8000, bandwidth_kbps=12000, forecast_ms=50,
                   horizon_ms=125, gain=250000, rate_gain=410000, confidence=710000,
                   delay=40000000, jitter=6000000, residual=-12000000, trend=-73000000,
                   uncertainty=23000000, variance=529000000, process=10000000,
                   noise=76000000, age_ms=70, rate_age_ms=300, rate_residual=-75000,
                   rate_variance=10000, rate_uncertainty=100000, rate_process=100,
                   rate_noise=25000)
        snap = dict(sample(), predictive_mode="auto", predictive_effective="high",
                    predictive_filter="kalman", predictive_activity="typing",
                    predictive_tcp=tcp, predictive_udp=dict(tcp, base_ms=32),
                    predictive_pressure=1, predictive_active=1, predictive_budget_us=500000,
                    predictive_interval_ms=50, video_fps=15, video_scale=2,
                    analysis_us=7300, filter_us=700, predictive_us=8000, process_us=5000000,
                    pending_text=7, pending_image=37, interactive_bytes=4500, analysis_tiles=40,
                    pointer_frames=234,
                    exhaustions=2, cpu_backoffs=1, congestion_backoffs=3)
        snap["devices"].update(drive_limited=1, camera_limited=1)
        for event in ("input", "analysis", "detail", "response"):
            snap[event + "_hist"] = list(range(14))
            snap[event + "_sum_ms"] = 2345
        with self.start():
            wait_for(self.sock.exists)
            for obj in (dict(snap, predictive_tcp=dict(tcp, variance=-1)),
                        dict(snap, predictive_udp=[]), dict(snap, response_hist=[4, 1] * 7),
                        dict(snap, analysis_hist=None), dict(snap, input_sum_ms=None),
                        dict(snap, predictive_udp=dict(tcp, samples="secret"))):
                self.send(obj)
            self.metrics("console_rdp_exporter_collection_errors_total 6")
            self.send(snap)
            body = self.metrics("console_rdp_predictive_active 1")
            for line in ('info{configured="auto",effective="high"} 1',
                         'filter_info{algorithm="kalman"} 1', 'activity{activity="typing"} 1',
                         'cpu_budget_ratio 0.5', 'cpu_seconds_total 0.008000',
                         'component_cpu_seconds_total{component="filter"} 0.000700',
                         'backoffs_total{reason="congestion"} 3',
                         'base_rtt_seconds{transport="udp"} 0.032',
                         'safe_bandwidth_bytes_per_second{transport="tcp"} 1000000',
                         'filter_gain{transport="tcp",filter="bandwidth"} 0.41',
                         'filter_sample_age_seconds{transport="udp",filter="delay"} 0.07',
                         'filter_residual_seconds{transport="tcp"} -0.012',
                         'filter_variance_seconds_squared{transport="tcp"} 0.000529',
                         'delay_trend{transport="tcp"} -0.073',
                         'log_rate_residual{transport="tcp"} -0.075',
                         'throttled{component="drive"} 1', 'pending_tiles{component="text"} 7',
                         'pointer_frames_total 234', 'video_detail_ratio 0.5',
                         'interactive_ack_seconds_sum 2.345',
                         'input_to_frame_seconds_count 13', 'refinement_seconds_count 13',
                         'analysis_seconds_bucket{le="+Inf"} 13'):
                self.assertIn("console_rdp_predictive_" + line + "\n", body)
            subprocess.run([ARGS.promtool, "check", "metrics"], input=body, text=True, check=True)
            self.send(dict(snap, active=0))
            idle = self.metrics("console_rdp_sessions_active 0")
            self.assertNotIn("console_rdp_predictive_info", idle)
            self.assertNotIn("console_rdp_predictive_queue_delay_seconds", idle)
            self.assertIn('console_rdp_predictive_filter_samples_total{transport="tcp",filter="delay"} 300', idle)
            self.assertIn("console_rdp_predictive_input_to_frame_seconds_count 13", idle)
            self.send(dict(snap, sessions=4, predictive_mode="secret", predictive_activity="secret"))
            self.assertNotIn("secret", self.metrics("console_rdp_sessions_total 4"))

    def test_scheduler(self):
        with self.start():
            wait_for(self.sock.exists)
            self.send(sample())
            self.assertNotIn("console_rdp_scheduler_", self.metrics("console_rdp_sessions_active 1"))
            snap = scheduler_sample()
            for invalid in (dict(scheduler_enabled=1), dict(scheduler_worker_jobs=-1),
                            dict(scheduler_audio_cpu_us=True), dict(scheduler_peer_dispatches="secret"),
                            dict(scheduler_role_mask=[]), dict(scheduler_pressure=4),
                            dict(scheduler_psi_ppm=1000001)):
                self.send(dict(snap, **invalid))
            self.metrics("console_rdp_exporter_collection_errors_total 7")
            self.send(snap)
            body = self.metrics("console_rdp_scheduler_enabled 1")
            for line in ("pressure 2", "recovering 1", "eligible_cpus 4", "physical_cores 2",
                         "quota_cores 1.5", "cpu_weight 100", "cpu_pressure_ratio 0.125", "worker_limit 1",
                         "throttles_total 7", "throttled_seconds_total 0.001250", "cpu_seconds_total 0.000530",
                         "worker_queue_seconds_total 0.009500", "worker_jobs_total 400",
                         "graphics_seconds_total 1.500000", "graphics_passes_total 123",
                         'pressure_seconds_total{state="contended"} 0.600000',
                         'actions_total{reason="recover"} 5', 'actions_total{reason="quota"} 1',
                         'schedstat_available{role="audio"} 1', 'schedstat_available{role="capture"} 0',
                         'thread_cpu_seconds_total{role="peer"} 0.352000',
                         'runnable_wait_seconds_total{role="audio"} 0.001200',
                         'dispatches_total{role="audio"} 60',
                         'channel_lock_wait_seconds_total{role="audio"} 0.004999',
                         'channel_drain_seconds_total{role="peer"} 0.019800'):
                self.assertIn("console_rdp_scheduler_" + line + "\n", body)
            self.assertNotIn('scheduler_dispatches_total{role="capture"}', body)
            subprocess.run([ARGS.promtool, "check", "metrics"], input=body, text=True, check=True)
            self.send(dict(snap, active=0, disconnects=3))
            idle = self.metrics("console_rdp_sessions_active 0")
            for name in ("enabled", "worker_limit", "quota_cores", "schedstat_available", "cpu_pressure_ratio"):
                self.assertNotIn("console_rdp_scheduler_" + name, idle)
            self.assertIn('console_rdp_scheduler_dispatches_total{role="peer"} 629', idle)
            self.assertIn('console_rdp_scheduler_actions_total{reason="runqueue"} 2', idle)
            self.send(dict(sample(), scheduler_enabled=False))
            off = self.metrics("console_rdp_scheduler_enabled 0")
            for name in ("quota_cores", "cpu_pressure_ratio", "throttles_total"):
                self.assertNotIn("console_rdp_scheduler_" + name, off)

    def test_scheduler_status(self):
        show = runpy.run_path(str(ROOT / "server/shadow/tools/rdpctl"))["show"]
        status = dict(scheduler_sample(), target_fps=30, target_kbps=12000, sent_kbps=10000,
                      queued_bytes=0, pending_frames=1, pending_tiles=2, ack_ms=33,
                      speaker_format=0, mic_format=0, camera_bytes=0, gfx_version=1, wire_codec_id=1)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show(status)
        self.assertIn("CPU scheduling contended (recovering)", out.getvalue())
        self.assertIn("quota 1.5 CPUs", out.getvalue())
        self.assertIn("graphics worker limit 1", out.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show(dict(status, scheduler_eligible_cpus=1, scheduler_worker_limit=0, scheduler_quota_milli=0))
        self.assertIn("1 eligible CPU   graphics worker limit unrestricted", out.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show(dict(status, scheduler_enabled=False))
        self.assertIn("CPU scheduling inactive", out.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show({k: v for k, v in status.items() if not k.startswith("scheduler_")})
        self.assertNotIn("CPU scheduling", out.getvalue())

    def test_pen_status(self):
        show = runpy.run_path(str(ROOT / "server/shadow/tools/rdpctl"))["show"]
        status = dict(scheduler_sample(), target_fps=30, target_kbps=12000, sent_kbps=10000,
                      queued_bytes=0, pending_frames=1, pending_tiles=2, ack_ms=33,
                      speaker_format=0, mic_format=0, camera_bytes=0, gfx_version=1, wire_codec_id=1,
                      input_pen=2, pen_strokes=1, pen_pressure_varies=False, pen_pressure_samples=0,
                      pen_frames=1, pen_tiles=4, pen_frame_samples=0, pen_ack_samples=0)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show(status)
        self.assertIn("Pen reports 2   strokes 1   pressure unavailable", out.getvalue())
        self.assertNotIn("p95 to", out.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            show(dict(status, pen_pressure_samples=2, pen_pressure_varies=True, pen_frame_samples=1,
                      pen_ack_samples=1, pen_capture_p95_ms=4, pen_frame_p95_ms=7, pen_ack_p95_ms=15))
        self.assertIn("pressure varying", out.getvalue())
        self.assertIn("p95 to capture 4 ms, frame 7 ms   p95 to ACK 15 ms", out.getvalue())

    def test_pen(self):
        with self.start():
            wait_for(self.sock.exists)
            self.send(sample())
            self.assertNotIn("console_rdp_pen_", self.metrics("console_rdp_sessions_active 1"))
            snap = pen_sample()
            for invalid in (dict(pen_frame_0=1), dict(pen_ack_sum_ms=3),
                            dict(snap["devices"], pen_capture_2=-1)):
                self.send(dict(snap, devices=invalid))
            self.metrics("console_rdp_exporter_collection_errors_total 3")
            self.send(snap)
            body = self.metrics("console_rdp_pen_strokes_total 4")
            for line in ("contact_samples_total 219", "pressure_samples_total 218",
                         "pressure_changes_total 96", "priority_frames_total 102",
                         "priority_tiles_total 203", "priority_bytes_total 12346",
                         'input_to_capture_seconds_bucket{le="0.005"} 100',
                         'input_to_frame_seconds_bucket{le="0.01"} 0',
                         'input_to_frame_seconds_bucket{le="0.016"} 100',
                         "input_to_frame_seconds_sum 1.400", "input_to_ack_seconds_count 100"):
                self.assertIn("console_rdp_pen_" + line + "\n", body)
            subprocess.run([ARGS.promtool, "check", "metrics"], input=body, text=True, check=True)
            self.send(dict(snap, active=0, disconnects=3))
            idle = self.metrics("console_rdp_sessions_active 0")
            self.assertIn("console_rdp_pen_strokes_total 4", idle)
            self.assertIn("console_rdp_pen_input_to_ack_seconds_count 100", idle)

    def test_speaker(self):
        with self.start():
            wait_for(self.sock.exists)
            self.send(sample())
            self.assertNotIn("console_rdp_speaker_", self.metrics("console_rdp_sessions_active 1"))
            snap = speaker_sample()
            for invalid in (
                dict(snap["devices"], speaker_wait_0=-1),
                dict(snap["devices"], speaker_gap_sum_ms=True),
                dict(snap["devices"], speaker_confirm_1=2**64-1),
                dict(speaker_gap_0=1),
                dict(speaker_wait_sum_ms=1),
            ):
                self.send(dict(snap, devices=invalid))
            self.metrics("console_rdp_exporter_collection_errors_total 5")
            self.send(snap)
            body = self.metrics("console_rdp_speaker_protected 1")
            for line in ("queue_seconds 0.03", "target_bytes_per_second 16000", "recovery 0",
                         "confirmation_age_seconds 1.625",
                         "dropped_seconds_total 0.010000", "capture_hole_seconds_total 0.001000",
                         "errors_total 3", "protected_seconds_total 1.500000", "recoveries_total 5",
                         "video_throttle_seconds_total 0.200000", "late_total 4", "bitrate_changes_total 2",
                         'quality_seconds_total{tier="normal"} 1.300',
                         'quality_seconds_total{tier="reduced"} 0.920',
                         'quality_seconds_total{tier="emergency"} 0.000'):
                self.assertIn("console_rdp_speaker_" + line + "\n", body)
            for name in ("queue_wait", "submission_gap", "confirmation"):
                for suffix in ('bucket{le="0.001"} 3', 'bucket{le="0.033"} 3',
                               'bucket{le="0.05"} 4', 'bucket{le="+Inf"} 5',
                               'count 5', 'sum 3.053'):
                    self.assertIn(f"console_rdp_speaker_{name}_seconds_{suffix}\n", body)
            subprocess.run([ARGS.promtool, "check", "metrics"], input=body, text=True, check=True)
            self.send(dict(snap, active=0, disconnects=3))
            idle = self.metrics("console_rdp_sessions_active 0")
            for name in ("queue_seconds", "target_bytes_per_second", "protected", "recovery",
                         "confirmation_age_seconds"):
                self.assertNotIn(f"console_rdp_speaker_{name} ", idle)
            self.assertIn("console_rdp_speaker_late_total 4", idle)
            self.assertIn("console_rdp_speaker_submission_gap_seconds_count 5", idle)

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
                self.send(scheduler_sample())
                query = ('console_rdp_frames_per_second{service="console-rdp",host="desktop",site="lab"} '
                         'and (console_rdp_speaker_queue_wait_seconds_count == 5) '
                         'and (console_rdp_pen_input_to_frame_seconds_count == 100) '
                         'and (console_rdp_scheduler_quota_cores == 1.5)')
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
