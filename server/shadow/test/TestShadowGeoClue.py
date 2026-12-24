#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run with python3 TestShadowGeoClue.py on Linux. Both peers are synthetic."""

import json
import os
import select
import socket
import subprocess
import sys
import tempfile
import unittest
from contextlib import contextmanager
from functools import reduce
from operator import xor
from pathlib import Path

ADAPTER = Path(__file__).resolve().parents[1] / "tools" / "rdp-geoclue"


def fix(lat=12.34, lng=56.78, accuracy=9):
    data = {"location": {"lat": lat, "lng": lng}, "accuracy": accuracy}
    return json.dumps(data).encode() + b"\n"


class TestShadowGeoClue(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(directory.cleanup)
        self.runtime = Path(directory.name)
        self.path = self.runtime / "freerdp-location.sock"
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(self.server.close)
        self.server.settimeout(3)

    def listen(self, mode=0o600):
        self.server.bind(str(self.path))
        self.path.chmod(mode)
        self.server.listen(1)

    @contextmanager
    def reader(self, uid=None):
        # A socket on stdin mirrors StandardInput=socket in the service.
        peer, stdin = socket.socketpair()
        with (
            peer,
            stdin,
            subprocess.Popen(
                [
                    sys.executable,
                    "-I",
                    ADAPTER,
                    str(os.geteuid() if uid is None else uid),
                ],
                env={"XDG_RUNTIME_DIR": str(self.runtime)},
                stdin=stdin,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            ) as process,
        ):
            stdin.close()
            peer.settimeout(2)
            try:
                yield peer
            finally:
                peer.close()
                try:
                    output = process.communicate(timeout=2)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.communicate()
                    self.fail("Adapter did not stop on GeoClue disconnect")
                self.assertEqual(process.returncode, 0)
                self.assertEqual(output, (b"", b""))

    def check_sentence(self, peer, coordinates, hdop):
        with peer.makefile("rb") as stream:
            sentence = stream.readline(83)
        self.assertLessEqual(len(sentence), 82)
        self.assertRegex(
            sentence, rb"^\$GPGGA,([01]\d|2[0-3])[0-5]\d[0-5]\d,.*\*[0-9A-F]{2}\r\n$"
        )
        body, checksum = sentence[1:-2].split(b"*")
        self.assertEqual(int(checksum, 16), reduce(xor, body))
        self.assertEqual(
            body.decode().split(",", 2)[2], f"{coordinates},1,,{hdop},,,,,,"
        )

    def test_synthetic_fixes(self):
        self.listen()
        for line, coordinates, hdop in (
            (fix(), "1220.400000,N,05646.800000,E", 10),
            (fix(-0.5, -123.75, 1), "0030.000000,S,12345.000000,W", 2),
            (fix(89.999999999, 180, 3), "9000.000000,N,18000.000000,E", 5),
            (fix(0, 0, 100), "0000.000000,N,00000.000000,E", 20),
            (fix(1, 2, None), "0100.000000,N,00200.000000,E", 25),
        ):
            with self.subTest(line=line), self.reader() as peer:
                with self.server.accept()[0] as client:
                    client.sendall(line)
                    self.check_sentence(peer, coordinates, hdop)

    def test_stop_during_pending_request(self):
        self.listen()
        with self.reader():
            client, _ = self.server.accept()
            self.addCleanup(client.close)
        client.settimeout(1)
        self.assertEqual(client.recv(1), b"")

    def test_session_appears_after_reader(self):
        with self.reader() as peer:
            self.assertFalse(select.select([peer], [], [], 0.2)[0])
            self.listen()
            with self.server.accept()[0] as client:
                client.sendall(fix())
                self.check_sentence(peer, "1220.400000,N,05646.800000,E", 10)

    def test_invalid_or_unavailable_fix(self):
        self.listen()
        for line in (
            b"",
            b"not JSON\n",
            b"{}\n",
            fix().rstrip(),
            b" " * 256 + fix(),
            fix(lat=91),
            fix(lng=-181),
            fix(accuracy=-1),
            fix(accuracy=float("nan")),
        ):
            with self.subTest(line=line), self.reader() as peer:
                with self.server.accept()[0] as client:
                    client.sendall(line)
                self.assertFalse(select.select([peer, self.server], [], [], 0.1)[0])

    def test_unauthorized_reader(self):
        self.listen()
        with self.reader(os.geteuid() + 1) as peer:
            self.assertEqual(peer.recv(1), b"")
            self.assertFalse(select.select([self.server], [], [], 0)[0])

    def test_unprotected_socket(self):
        self.listen(0o666)
        with self.reader() as peer:
            self.assertFalse(select.select([peer, self.server], [], [], 0.2)[0])

    def test_private_check(self):
        self.listen()
        for line, expected in ((fix(), 0), (b"", 1), (fix(lat=91), 1)):
            with (
                self.subTest(line=line),
                subprocess.Popen(
                    [
                        sys.executable,
                        "-I",
                        ADAPTER.with_name("rdp-location"),
                        "--check",
                    ],
                    env={"XDG_RUNTIME_DIR": str(self.runtime)},
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                ) as process,
            ):
                with self.server.accept()[0] as client:
                    client.sendall(line)
                out, err = process.communicate(timeout=3)
                self.assertEqual(process.returncode, expected)
                self.assertNotIn(b"56.78", out + err)
                if expected == 0:
                    self.assertEqual(out, b"RDP location fix received.\n")
                    self.assertFalse(err)
                else:
                    self.assertFalse(out)
                    self.assertTrue(err)


if __name__ == "__main__":
    unittest.main()
