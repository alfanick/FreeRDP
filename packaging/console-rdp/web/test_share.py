#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test a signed share bundle as a normal user. No real download or Tailscale CLI."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess as sp
import sys
import tarfile
import gzip
from tempfile import TemporaryDirectory
import time
import urllib.request

import websocket

here = Path(__file__).resolve().parent
bundle = Path(sys.argv[1]).resolve()


def wait(probe, process):
    for _ in range(300):
        if process.poll() is not None:
            raise RuntimeError(f"process exited early ({process.returncode})")
        result = probe()
        if result:
            return result
        time.sleep(0.1)
    raise TimeoutError("Timed out waiting for test application")


def paint(work, env, link, manual):
    # Chrome connects to the mock's random loopback port while retaining
    # the original HTTPS origin for the relay's host and WebSocket checks.
    port = (work / "port").read_text()
    profile = work / ("manual" if manual else "browser")
    flags = [
        "chromium",
        "--headless",
        "--no-first-run",
        "--disable-background-networking",
        "--no-proxy-server",
        "--ignore-certificate-errors",
        "--disable-dev-shm-usage",
        "--remote-debugging-port=0",
        f"--user-data-dir={profile}",
        f"--host-resolver-rules=MAP demo.test 127.0.0.1:{port}, MAP * ~NOTFOUND",
    ]
    if Path("/.dockerenv").exists() or Path("/run/.containerenv").exists():
        flags.append("--no-sandbox")
    chrome = sp.Popen(flags + ["about:blank"], env=env, stderr=sp.DEVNULL)
    try:
        dev = profile / "DevToolsActivePort"
        wait(dev.exists, chrome)
        endpoint = "http://127.0.0.1:" + dev.read_text().splitlines()[0]
        with urllib.request.urlopen(endpoint + "/json/list", timeout=5) as f:
            page = next(p for p in json.load(f) if p["type"] == "page")
        ws = websocket.create_connection(
            page["webSocketDebuggerUrl"], timeout=5, suppress_origin=True
        )

        def cdp(method, **params):
            ws.send(json.dumps({"id": 1, "method": method, "params": params}))
            while True:
                msg = json.loads(ws.recv())
                if msg.get("id") == 1:
                    return msg["result"]

        def js(code):
            return cdp("Runtime.evaluate", expression=code, returnByValue=True)["result"].get("value")

        base, words = link.split("#")
        cdp("Page.navigate", url=base if manual else link)
        if manual:
            wait(lambda: js("document.getElementById('join')?.hidden === false"), chrome)

            def submit(value):
                js(f"document.getElementById('words').value = {json.dumps(value)}; "
                   "document.getElementById('join').requestSubmit()")

            submit("invalid words for test")
            wait(lambda: js("document.getElementById('status').textContent.includes('incorrect')"), chrome)
            submit(words.replace("-", " ").upper())

        def stats():
            result = cdp(
                "Runtime.evaluate",
                expression="window.consoleRDPStats",
                returnByValue=True,
            )
            value = result["result"].get("value") or {}
            if value.get("paints", 0) > 0:
                return value

        frame = wait(stats, chrome)
        assert frame["viewer"] and frame["transport"] == "websocket"
        assert frame["mode"] == "auto" and js("location.href") == base
        assert js("document.getElementById('words').value") == ""
        print(
            "Browser painted a remote frame over WSS",
            frame["width"],
            frame["height"],
            flush=True,
        )
        ws.close()
    finally:
        chrome.terminate()
        chrome.wait(timeout=12)


def test(work):
    runtime = work / "run"
    tmp = work / "tmp"
    for d in [runtime, tmp, work / "gpg"]:
        d.mkdir(mode=0o700)
    env = dict(
        HOME=str(work),
        PATH=str(work) + ":" + os.environ["PATH"],
        FIXTURE=str(work),
        XDG_RUNTIME_DIR=str(runtime),
        TMPDIR=str(tmp),
        XDG_SESSION_TYPE="x11",
        GNUPGHOME=str(work / "gpg"),
        LANG="C.UTF-8",
    )
    # Keep host listeners out of the simulated node's port selection.
    ss = work / "ss"
    ss.write_text("#!/bin/sh\nexit 0\n")
    ss.chmod(0o700)
    # Exercise the baseline path even on an AVX-512 builder.
    loader_help = work / "ld.so"
    loader_help.write_text("#!/bin/sh\nexit 1\n")
    loader_help.chmod(0o700)
    cli = work / "tailscale"
    shutil.copy(here / "mock_tailscale.py", cli)
    cli.chmod(0o700)
    curl = work / "curl"
    curl.write_text("""#!/bin/bash
set -eu
echo batch >> "$FIXTURE/fetched"
while (( $# )); do
    if [[ $1 == -o ]]; then
        [[ $3 == https://github.com/alfanick/FreeRDP/releases/download/console-rdp-v*/"$2" ]]
        echo "$2" >> "$FIXTURE/fetched"
        cp "$FIXTURE/$2" "$2"
        shift 3
    else
        shift
    fi
done
""")
    curl.chmod(0o700)
    for name in ("curl", "tailscale"):
        assert shutil.which(name, path=env["PATH"]) == str(work / name)

    def run(*args):
        return sp.check_output(args, env=env, cwd=work, text=True)

    run(
        "openssl",
        "req",
        "-x509",
        "-nodes",
        "-newkey",
        "ec",
        "-pkeyopt",
        "ec_paramgen_curve:P-256",
        "-keyout",
        "key",
        "-out",
        "cert",
        "-subj",
        "/CN=demo.test",
        "-addext",
        "subjectAltName=DNS:demo.test,IP:127.0.0.1",
        "-days",
        "1",
    )
    run(
        "gpg",
        "--batch",
        "--passphrase",
        "",
        "--quick-generate-key",
        "Test <ci@example.invalid>",
        "ed25519",
        "sign",
        "1d",
    )
    fingerprint = next(
        x.split(":")[9]
        for x in run("gpg", "--with-colons", "--list-keys").splitlines()
        if x.startswith("fpr:")
    )
    (work / "signing-key.asc").write_text(
        run("gpg", "--armor", "--export", fingerprint)
    )
    script = re.sub(
        r"readonly fingerprint=[0-9A-F]+",
        "readonly fingerprint=" + fingerprint,
        (here.parents[2] / "share.sh").read_text(),
    )
    installed = work / "installed"
    installed.mkdir()
    script = script.replace(
        "readonly installed=/usr/lib", f"readonly installed={installed}"
    )
    (work / "share.sh").write_text(script)
    prefix = bundle.name.removesuffix("web.tar.xz")
    parts = sorted(bundle.parent.glob(prefix + "*.tar.xz"))
    for part in parts:
        shutil.copy(part, work / part.name)
    (work / "SHA256SUMS").write_text(
        "".join(
            f"{hashlib.sha256(part.read_bytes()).hexdigest()}  {part.name}\n"
            for part in parts
        )
    )
    run("gpg", "--batch", "--armor", "--detach-sign", "SHA256SUMS")
    local = work / bundle.name
    local.write_text("corrupt")
    xvfb = sp.Popen(
        ["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-screen", "0", "1024x768x24"],
        env=env,
        stdout=sp.PIPE,
        text=True,
    )
    try:
        number = xvfb.stdout.readline().strip()
        assert number.isdecimal()
        env["DISPLAY"] = ":" + number

        def check(ok, reason, *args):
            res = sp.run(
                ["bash", "share.sh", "--check", *args],
                env=env,
                cwd=work,
                capture_output=True,
                text=True,
                timeout=30,
            )
            assert (res.returncode == 0) == ok and reason in res.stderr, res.stderr
            assert not list(tmp.glob("console-rdp-share.*"))
            assert not (work / "mapping").exists()

        fetched = work / "fetched"
        address = "127.0.0.1:8443"
        check(False, "Use --public", "--funnel")
        check(False, "mutually exclusive", "--public", "--no-tailscale", address)
        check(False, "mutually exclusive", f"--no-tailscale={address}", "--public")
        check(False, "viewer-ws only", "--mode=udp", "--public")
        check(False, "viewer-ws only", "--no-tailscale", address, "--mode", "wasm")
        check(False, "--no-tailscale requires a value", "--no-tailscale")
        check(False, "only one", "--no-tailscale", address, f"--no-tailscale={address}")
        check(False, "require --no-tailscale", "--tls-cert", "cert", "--tls-key", "key")
        check(False, "Provide both", "--no-tailscale", address, "--tls-cert=cert")
        assert not fetched.exists(), "conflicting arguments triggered a download"
        check(False, "Bundle verification failed")
        shutil.copy(bundle, local)
        # A failed or corrupt second transfer must fail the whole batch.
        server = work / (prefix + "x11.tar.xz")
        server.unlink()
        check(False, "Cannot fetch")
        server.write_text("corrupt")
        check(False, "Bundle verification failed")
        shutil.copy(bundle.parent / server.name, server)
        sums = work / "SHA256SUMS"
        signed = sums.read_text()
        sums.write_text(signed + "tamper\n")
        check(False, "Invalid release signature")
        sums.write_text(signed)
        # XWayland also provides DISPLAY. A Wayland session must request
        # only the portal backend. Stop before needing a real grant.
        portal = work / (prefix + "portal.tar.xz")
        portal.write_text("corrupt")
        env["WAYLAND_DISPLAY"] = "wayland-0"
        env["XDG_SESSION_TYPE"] = "Wayland"
        fetched.write_text("")
        check(False, "Bundle verification failed")
        assert [p for p in fetched.read_text().splitlines() if p.endswith(".xz")] == [
            bundle.name, portal.name
        ]
        shutil.copy(bundle.parent / portal.name, portal)
        env["XDG_SESSION_TYPE"] = "x11"
        fetched.write_text("")
        check(True, "Checks passed")
        assert fetched.read_text().splitlines().count("batch") == 2
        assert [p for p in fetched.read_text().splitlines() if p.endswith(".xz")] == [
            bundle.name,
            prefix + "x11.tar.xz",
        ]
        del env["WAYLAND_DISPLAY"]
        cache = tmp / f"console-rdp-share-cache-{os.geteuid()}"
        assert cache.stat().st_mode & 0o777 == 0o700
        assert all(f.is_file() and not f.is_symlink() and not f.stat().st_mode & 0o077
                   for f in cache.iterdir())
        fetched.write_text("")
        check(True, "Checks passed")
        assert not fetched.read_text(), "warm launch still downloads components"
        # Direct HTTPS must skip both Tailscale checks and resolve any relative
        # TLS files in the caller's directory even for a downloaded launcher.
        cli.write_text('#!/bin/sh\ntouch "$FIXTURE/used-tailscale"\nexit 1\n')
        check(True, "Checks passed", "--no-tailscale", address)
        check(True, "Checks passed", f"--no-tailscale={address}", "--tls-cert", "cert", "--tls-key=key")
        assert not (work / "used-tailscale").exists()
        assert not fetched.read_text()
        shutil.copyfile(here / "mock_tailscale.py", cli)
        # The full RDP client is the only extra download for UDP.
        fetched.write_text("")
        check(True, "Checks passed", "--mode", "udp")
        assert [p for p in fetched.read_text().splitlines() if p.endswith(".xz")] == [
            prefix + "wasm.tar.xz",
        ]
        fetched.write_text("")
        check(True, "Checks passed", "--mode=udp")
        assert not fetched.read_text()
        # Never trust a cached bundle, signature or symlink. Only replace
        # the corrupt object or metadata set, never the symlink target.
        cached = cache / bundle.name
        cached.write_bytes(b"corrupt")
        check(True, "Checks passed")
        assert fetched.read_text().splitlines() == ["batch", bundle.name]
        assert cached.read_bytes() == bundle.read_bytes()
        cached.unlink()
        sentinel = work / "sentinel"
        sentinel.write_text("untouched")
        cached.symlink_to(sentinel)
        fetched.write_text("")
        check(True, "Checks passed")
        assert fetched.read_text().splitlines() == ["batch", bundle.name]
        assert not cached.is_symlink() and sentinel.read_text() == "untouched"
        metadata = ["batch", "signing-key.asc", "SHA256SUMS", "SHA256SUMS.asc"]
        manifest = next(cache.glob("*-SHA256SUMS"))
        for expired in (False, True):
            if expired:
                os.utime(manifest, (1, 1))
            else:
                manifest.write_bytes(b"invalid")
            fetched.write_text("")
            check(True, "Checks passed")
            assert fetched.read_text().splitlines() == metadata
        # A directory inherited from a different trust boundary is ignored.
        cache.chmod(0o755)
        fetched.write_text("")
        check(True, "Ignoring unsafe")
        assert bundle.name in fetched.read_text()
        cache.chmod(0o700)
        env["CONSOLE_RDP_SHARE_CACHE"] = "0"
        fetched.write_text("")
        check(True, "Checks passed")
        assert bundle.name in fetched.read_text()
        del env["CONSOLE_RDP_SHARE_CACHE"]
        v4 = work / (prefix + "x11-v4.tar.xz")
        if v4.exists():
            # Simulate a capable loader without executing its code on an
            # older test CPU. Bad optimized data must never be extracted.
            loader_help.write_text("#!/bin/sh\necho '  x86-64-v4 (supported, searched)'\n")
            v4.write_text("corrupt")
            fetched.write_text("")
            check(False, "Bundle verification failed")
            assert v4.name in fetched.read_text() and server.name not in fetched.read_text()
            shutil.copy(bundle.parent / v4.name, v4)
            loader_help.write_text("#!/bin/sh\nexit 1\n")
        # Missing a single small library must not also download libopus.
        small = next((p for p in parts if "-liburiparser.so." in p.name), None)
        if small:
            soname = small.name.removeprefix(prefix).removesuffix(".tar.xz")
            loader = work / "ldd"
            loader.write_text(
                f'#!/bin/bash\nif [[ $# == 2 && ! -e fallback/{soname} ]]; then echo "{soname} => not found"; '
                'else exec /usr/bin/ldd "$@"; fi\n'
            )
            loader.chmod(0o700)
            fetched.write_text("")
            check(True, "Checks passed")
            assert [p for p in fetched.read_text().splitlines() if "-lib" in p] == [
                small.name
            ]
            loader.unlink()
        # A matching core saves the server download. Changing its helper
        # invalidates that match, even if the product version did not change.
        with tarfile.open(work / (prefix + "x11.tar.xz")) as archive:
            archive.extractall(installed, filter="data")
        if v4.exists():
            # The installed package keeps both optimized and baseline ABIs.
            with tarfile.open(v4) as archive:
                for member in archive:
                    if member.isfile() and member.name.startswith("console-rdp/x11/lib/"):
                        member.name = "glibc-hwcaps/x86-64-v4/" + Path(member.name).name
                        archive.extract(member, installed / "console-rdp/x11/lib", filter="data")
        fetched.write_text("")
        (cache / bundle.name).unlink()
        (cache / server.name).unlink()
        check(True, "Reusing the matching installed server")
        assert [p for p in fetched.read_text().splitlines() if p.endswith(".xz")] == [
            bundle.name
        ]
        (installed / "console-rdp/console-rdp-setup.py").write_text("wrong revision")
        fetched.write_text("")
        check(True, "Checks passed")
        assert prefix + "x11.tar.xz" in fetched.read_text()
        for public in (False, True):
            if public:
                (work / "busy").touch()
            args = ["--public", "--fixed"] if public else ["--mode", "auto"]
            output = work / "stdout"
            with output.open("w") as out:
                proc = sp.Popen(
                    ["bash", "-s", "--", *args],
                    stdin=sp.PIPE,
                    stdout=out,
                    env=env,
                    cwd=work,
                    text=True,
                )
                proc.stdin.write(script)
                proc.stdin.close()
                try:
                    result = wait(
                        lambda: re.search(r"^URL (.+)$", output.read_text(), re.M), proc
                    )
                    link = result[1]
                    assert re.fullmatch(
                        r"https://demo\.test"
                        + (":10000" if public else "")
                        + r"/#[a-z]+(?:-[a-z]+){3}",
                        link,
                    )
                    paint(work, env, link, manual=public)
                finally:
                    proc.send_signal(signal.SIGTERM if public else signal.SIGINT)
                    proc.wait(timeout=45)
            assert not (work / "mapping").exists()
            assert not list(tmp.glob("console-rdp-share.*"))
            assert not list(runtime.glob("crdp-web-*"))
        # With both packages installed the bootstrap must skip curl entirely.
        for component in (bundle.name, prefix + "x11.tar.xz"):
            with tarfile.open(work / component) as archive:
                archive.extractall(installed, filter="data")
        for asset in (installed / "console-rdp-web/dist").glob("*.gz"):
            asset.with_suffix("").write_bytes(gzip.decompress(asset.read_bytes()))
        fetched.write_text("")
        check(True, "Checks passed")
        assert not fetched.read_text()
        assert not (work / ".config/console-rdp").exists()
        print(
            "Signed temporary share, tamper rejection, private/public modes and cleanup passed."
        )
    finally:
        xvfb.terminate()
        xvfb.wait(timeout=10)
        run("gpgconf", "--kill", "gpg-agent")


with TemporaryDirectory() as root:
    test(Path(root))
