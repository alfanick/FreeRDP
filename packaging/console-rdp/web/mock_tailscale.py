#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fixture for the foreground CLI. All listeners and destinations are loopback."""

import asyncio
import json
import os
from pathlib import Path
import signal
import ssl
import sys
from urllib.parse import urlsplit

root = Path(os.environ["FIXTURE"])
state = root / "mapping"
saved = {"TCP": {"443": {"HTTPS": True}}} if (root / "busy").exists() else {}
args = sys.argv[1:]


async def proxy():
    public = args[0] == "funnel"
    port = "10000" if public else "443"
    assert args[:2] == ["funnel" if public else "serve", "--https=" + port]
    upstream = urlsplit(args[2])
    assert (
        len(args) == 3
        and upstream.hostname == "127.0.0.1"
        and upstream.scheme == "http"
    )
    host = "demo.test:" + port
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(root / "cert", root / "key")

    async def pipe(reader, writer):
        try:
            while block := await reader.read(65536):
                writer.write(block)
                await writer.drain()
        except ConnectionError:
            pass
        finally:
            writer.close()

    async def handle(reader, writer):
        r, w = await asyncio.open_connection("127.0.0.1", upstream.port)
        await asyncio.gather(pipe(reader, w), pipe(r, writer))

    done = asyncio.Event()
    asyncio.get_running_loop().add_signal_handler(signal.SIGTERM, done.set)
    async with await asyncio.start_server(handle, "127.0.0.1", 0, ssl=tls) as server:
        (root / "port").write_text(str(server.sockets[0].getsockname()[1]))
        config = {
            "TCP": {port: {"HTTPS": True}},
            "Web": {host: {"Handlers": {"/": {"Proxy": args[2]}}}},
            "AllowFunnel": {host: public},
        }
        tmp = root / "mapping.tmp"
        tmp.write_text(json.dumps({**saved, "Foreground": {"temporary": config}}))
        tmp.replace(state)
        await done.wait()
        state.unlink()


if args == ["status", "--self", "--peers=false", "--json"]:
    print(
        json.dumps(
            {
                "BackendState": "Running",
                "CertDomains": ["demo.test"],
                "Self": {
                    "DNSName": "demo.test.",
                    "TailscaleIPs": ["100.64.0.1"],
                    "CapMap": {"https": [], "funnel": []},
                },
            }
        )
    )
elif args == ["serve", "status", "--json"]:
    print(state.read_text() if state.exists() else json.dumps(saved))
else:
    asyncio.run(proxy())
