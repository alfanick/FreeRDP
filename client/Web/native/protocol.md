# Native viewer protocol v1

The relay opens a connected Unix stream socket on descriptor 3 of a new
`web-native` worker for each viewer. The worker opens one NLA connection to
a certificate-pinned Shadow server on IPv4 loopback. Browser-facing security
and transport belong to the relay. Device support is negotiated per connection.

All integers are little endian. Each record has a 32-bit payload length
excluding that length field. Read the ordered stream across arbitrary chunk
boundaries. The relay adds the prefix to the browser's 8-byte input messages.
Commands and frames may span many transport chunks.

## Relay initialization

The first record is private to the relay and worker. Its first byte is 0
for version 1. A flags byte follows, then three 16-bit values for initial
width, height and port. Four NUL-terminated ASCII strings follow, in order,
for `127.0.0.1`, user, password and the hexadecimal SHA-256 certificate
fingerprint. Maximum payload length is 1024 bytes. Never forward this record
to the viewer.

Flag values 1, 2 and 4 enable AVC420, HEVC420 and raw Progressive respectively.
They can be combined. Progressive with native decoding and compressed
opaque RGBA updates is the fallback. Flag 8 requests browser redirection.
Flag 16 adds AVC camera input when redirection is enabled.

## Browser devices

When flag 8 is set the relay passes three additional Unix stream sockets
to the worker. Each socket uses the same little-endian 32-bit length prefix.
The message itself has an 8-bit opcode, a 32-bit generation or transfer ID
and a payload. A browser WebSocket message carries one such record without
the length prefix. The first WebSocket message must be the session ID as
text. Only one connection per socket per session is accepted. WASM calls
the shared handlers directly through a bounded queue.

| FD | WebSocket path | Browser to RDP endpoint | Endpoint to browser |
| --- | --- | --- | --- |
| 4 | `/api/devices/audio` | 1 listen, 2 mute, 6 microphone packet, 7 stop | 3 speaker packet, 4 microphone requested, 5 cancelled |
| 5 | `/api/devices/camera` | 18 frame with sequence number, 19 pause | 16 start with codec, 17 stop, 20 cumulative ACK and keyframe request |
| 6 | `/api/devices/transfer` | 33 offer data, 34 request formats, 37 cancel, 50 location fix | 32 clipboard formats, 35 data, 36 accepted, 38 failed, 39 unavailable, 48 location requested, 49 cancelled |

Opus packets are at most 1275 bytes. A camera access unit is bounded at
2 MiB and the encoder waits for credit after six outstanding frames.
Clipboard bundles use three 32-bit lengths followed by text, HTML and PNG
data in that order. The total record limit for transfer payloads is 10 MiB.
A fix contains two little-endian binary64 values and a signed 32-bit altitude.
It is accepted once for the current location request. Payloads stay out of
statistics and diagnostics.

## Viewer input

Each message is four unsigned 16-bit values, `type, flags, x, y`.

| Type | Flags | x | y |
| --- | --- | --- | --- |
| 1 pointer | RDP pointer flags | desktop x | desktop y |
| 2 scan code | 0x100 extended, 0x8000 release | scan code | 0 |
| 3 Unicode | 0x8000 release | UTF-16 unit | 0 |
| 4 resize | 0 | width, even | height |
| 5 presented | decode queue in 64-byte blocks | low half of frame ID | high half |
| 6 disconnect | 0 | 0 | 0 |

Dimensions are 200–8192 pixels each with at most 16,777,216 pixels in total.
The worker tracks pressed keys and buttons for release on disconnect.

At presentation ACK time, count the payload bytes of complete drawing
commands (opcodes 2–6 and 11) still waiting to be dispatched in the browser.
Exclude length prefixes, partial records, the command being processed,
decoded surfaces, cursor updates and control messages. Round down to whole
64-byte blocks and cap at 65,535 blocks. Zero is compatible with earlier
viewers and means no reportable backlog.

The worker converts each snapshot back to bytes for the matching
[`RDPGFX_FRAME_ACKNOWLEDGE_PDU.queueDepth`](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/0241e258-77ef-4a58-b426-5039ed6296ce).
It never adds network buffers or earlier snapshots. The maximum value is
4,194,240 bytes, well below the RDP suspend-acknowledgement sentinel.

For viewer sessions, `/api/stats` includes `key_presses`. It counts valid type 2
and 3 press records after the relay writes them to the worker socket. Repeats
and individual UTF-16 units each count once. At disconnect the worker prints
one total for presses accepted by FreeRDP while input was active. Neither
counter proves a desktop application received the input. Diagnostics include
no key values, characters or individual event times.

## Worker output

Payloads start with one opcode byte. All remaining numeric fields are
unsigned 16-bit unless specified. Coordinates are desktop pixels. Rectangles
use exclusive right and bottom edges. The maximum packet is 68 MiB.

| Opcode | Fields |
| --- | --- |
| 1 create desktop | width, height |
| 2 AVC420, 3 HEVC420 | x, y, width, height, rect count, that many (left, top, right, bottom) rectangles, original Annex B bytes |
| 4 pixels | x, y, width, height, zlib-wrapped DEFLATE of RGBA rows with no stride padding |
| 5 copy | source x, source y, width, height, destination x, destination y |
| 6 fill | x, y, width, height, then four RGBA bytes |
| 7 cursor | width, height, hotspot x, hotspot y, uncompressed RGBA bytes. Width 0 hides, 65535 restores the default arrow |
| 8 end frame | frame ID (32-bit) |
| 9 connected | no other fields |
| 10 error | UTF-8 text |
| 11 Progressive | surface ID, width, height, frame ID (32-bit), original Progressive payload |

Recreate the decoder state on every opcode 1, including equal-size surface
replacements. Composite in command order. Source and destination of a copy
can overlap. Apply video only to its dirty rectangles. Return one ordered
presentation acknowledgement per end-frame ID after drawing. The worker
forwards only matching acknowledgements to RDP and bounds the queue at
256 outstanding frames. Input and cursor updates may occur between frames.

## Isolated regression check

Build the native worker with `bash client/Web/build-host.sh` and the X11
[reference server](../bench/native.md). With those dependencies available,
including OpenSSL and Xvfb, run from the repository root.

```bash
python3 -B client/Web/native/test_worker.py build-web/native/baseline
```

The check uses a private network namespace, an authenticated Xvfb display,
temporary certificates and disposable credentials. It validates the pin,
keyboard and pointer events, queue depth reported by Shadow, both
Progressive paths and H.264. Pass `--hevc` to also require an HEVC-capable server.

## Desktop color regression check

The worker forwards the encoder's original Annex B payloads. Before WebCodecs
decodes them, both web paths mark Console RDP's 8-bit 4:2:0 sequence headers
as full-range BT.709 with the sRGB transfer function. This preserves near-black
and near-white desktop shades even when a video encoder omits the range or
declares TV levels. The coded slices stay unchanged.

Build the tiles bundle, follow the Playwright instructions in
[`atomic.cjs`](../bench/atomic.cjs) and run the following from the repository root.

```bash
python3 -B client/Web/native/test_worker.py build-web/native/baseline --hevc --charts build-web/colors
node client/Web/bench/colors.cjs build-web/colors chromium webkit
```

Add `--vaapi` to the first command to request hardware encoding with
software fallback. These fixtures contain only the generated 24-bit and
30-bit X11 charts and synthetic input updates. The browser check compares
canvas samples with the X11 source, checks for clipped grayscale steps and
reports unsupported decoder combinations separately. No desktop session or
listening HTTP server is needed.
