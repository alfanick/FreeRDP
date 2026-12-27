"""Precompress every page dependency and report the combined cold download."""

import gzip
import sys
from pathlib import Path
import brotli

root = Path(sys.argv[1])
totals = {"Viewer": [0, 0, 0], "Full WASM": [0, 0, 0]}
print(f"{'Browser asset':<24} {'raw':>10} {'gzip':>10} {'brotli':>10}")
for path in sorted(root.iterdir()):
    if path.suffix in (".br", ".gz") or not path.is_file():
        continue
    data = path.read_bytes()
    gz = gzip.compress(data, mtime=0)
    br = brotli.compress(data, quality=11)
    path.with_name(path.name + ".gz").write_bytes(gz)
    path.with_name(path.name + ".br").write_bytes(br)
    sizes = list(map(len, [data, gz, br]))
    for mode, total in totals.items():
        if mode == "Viewer" and path.name.startswith("freerdp."):
            continue
        if mode == "Full WASM" and (path.name == "viewer.js" or path.name.startswith("tiles.")):
            continue
        totals[mode] = [x + y for x, y in zip(total, sizes)]
    print(f"{path.name:<24}", *(f"{v:>10,d}" for v in sizes))
for mode, total in totals.items():
    print(f"{mode:<24}", *(f"{v:>10,d}" for v in total))
    if total[-1] > 2**21:
        raise SystemExit(f"{mode} exceeds 2 MiB compressed")
