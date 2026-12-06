# SplatQuest

WebXR Gaussian splat viewer for Quest 3, built on three.js 0.180 + Spark 2.4
(vendored, no network needed). No file-size cap: the file is streamed into
Spark's wasm decoder, and an on-device LoD tree keeps ~500k splats on screen.

Live at **https://benjamincbenet-prog.github.io/splatquest/** (GitHub Pages, `main` branch root).

## Native clients

`native/` has C++ OpenXR + Vulkan versions of the viewer: a standalone Quest 3 APK and a
Linux arm64 build for Steam Frame. Same file formats, fly/walk modes and in-VR file menu. Their
shared rooms with GLB/VRM avatars (full-body IK) and voice run through `serve.py` on a
laptop, which also holds the scans and an avatar library. Open the web app from that server
(not GitHub Pages) and it joins the same rooms. See [native/README.md](native/README.md).

## Together

**Invite someone…** creates a room (e.g. `cedar-tide-417`) and an invite link
(`…/splatquest/?room=cedar-tide-417`). Anyone opening the link joins: each person
gets an avatar (head, body, hands, name tag) in the same spot of the scan.
Whoever opens a scene shares it; guests stream it straight from them, peer to peer,
and start decoding while it downloads. **Turn on voice** adds spatial voice chat.

Networking is WebRTC via Trystero 0.27 (vendored `vendor/trystero-nostr.mjs`, esm.sh
bundle). Public Nostr relays carry only the encrypted handshake (room code is the
password), so there is no server to run. Poses are sent in scene coordinates at 20 Hz,
so people line up even if each moved/scaled the scan differently. Peers behind
strict NATs may fail to connect (no TURN server configured).

`tools/peer-test.html?room=<code>&name=Bot[&share=/splats/file.ply]` is a headless
test peer that walks in a circle and can share or download a scene.

## Standalone (no PC)

```bash
python3 -I tools/bundle.py
adb -s 192.168.1.87:5555 push dist/splatquest.html /sdcard/Download/
```

In Quest Browser open `file:///sdcard/Download/splatquest.html` (bookmark it),
tap **Open splat file…**, pick a .ply/.spz/.splat/.ksplat/.sog, then **Enter VR**.

## Served from the PC

```bash
python3 -I serve.py --dir ~/Splats
```

Then `adb reverse tcp:8080 tcp:8080` and open `http://localhost:8080` on the
Quest; files in `--dir` show up under "On the server".

## Controls (VR)

Left stick moves, right stick turns / flies up-down, trigger = fast. One grip
drags the scene, two grips scale + rotate. A/X resets, B/Y exits.

## Measured on Quest 3 (Browser 157)

`Room-2026-12-02.ply` (370 MB, 1,494,341 splats, SH3): 19 s from local file,
~30 s over adb reverse. 2.2M-node LoD tree, 500k drawn.

`tools/make_test_ply.py` writes synthetic full-SH .ply files of any size.
