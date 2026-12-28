# SplatQuest native clients

Native C++ OpenXR + Vulkan splat viewers sharing one code base:

- **Quest 3**: standalone APK (`build/SplatQuest.apk`), arm64 NativeActivity.
- **Steam Frame**: Linux arm64 binary for Steam Linux Runtime 3.0 (sniper), in `build/frame/`.

They read the same files as the web app (`.ply` 3DGS, `.spz`, `.splat`) with no size cap other
than memory, and stream them from disk or from `serve.py` over HTTP.

## How it renders

- **Loading.** The whole file is parsed into 32 bytes per splat: position, colour and opacity,
  rotation as snorm16 and scale as half floats. The loader runs on its own thread with a
  progress bar.
- **Sorting.** A worker thread re-sorts continuously from the head position. It drops splats
  behind you or under about a third of a pixel, then keeps the *Splat budget* biggest
  on-screen splats. Those are ordered back to front with a 16-bit counting sort.
- **Drawing.** Each splat is an instanced quad. The vertex shader projects the 3D covariance
  (the standard 3DGS EWA projection), and the fragment shader blends premultiplied Gaussians.
- **Colour.** Rendering goes to an sRGB swapchain through a UNORM view, so splats blend in
  sRGB as they were trained.
- **Projection.** A compute pass projects each splat once per eye (the standard 3DGS EWA
  projection) into a 24-byte screen-space record. The vertex shader only reads that record,
  which matters on tiling GPUs because they re-run the vertex shader for every tile a quad touches.
- **Quad size.** Quads are sized by opacity (out to alpha 1/255, at most √8 σ) and capped at a
  maximum on-screen radius.
- **Foveation and clocks.** `XR_FB_foveation` (Vulkan fragment density maps) and sustained-high
  CPU/GPU levels are used where the runtime offers them.
- **Limits.** Only spherical harmonics band 0 (base colour) is used. Compressed SuperSplat
  `.ply` files are not supported yet.

## Performance (Quest 3)

Cost is dominated by splats that cover a lot of the screen. Measured on the 1.49M-splat Room
scan, viewed from inside the room at 85% of the recommended resolution:

| Radius cap | Frame rate |
|---|---|
| 512 px | about 25 fps |
| 128 px | about 35 fps |
| 64 px | about 68 fps |

Splat count matters much less, and foveation made no measurable difference.

**Auto quality** (on by default) handles this:

- While frames are missed, it shrinks the radius cap (down to 96 px), then the splat budget
  (down to 250k).
- When there's headroom, it restores both.

On the Room scan this gives about 60 fps at the Quest's 90 Hz. The app requests 72 Hz, but
the Quest kept 90 Hz in testing. Turn Auto quality off in the menu for full quality at a lower
frame rate.

Measure a launch with:

```bash
tools/quest_perf.sh /sdcard/Download/scan.ply resolution=0.85 foveation=2
```

This launches the app with those settings overrides (passed as intent extras) and prints the
app's and the compositor's frame rates.

## Together: shared rooms and avatars

The laptop runs `serve.py`, which is the room server for the native clients:

```bash
python3 -I serve.py --dir ~/Splats
```

It holds and serves:

- **Scenes:** `.ply`, `.spz` and `.splat` files in `--dir`.
- **Avatar library:** `.glb` and `.vrm` files in `--dir/avatars`, offered to every client.

It also provides:

- **Room relay:** at `/relay`; see `relay.py` for the wire format.
- **Avatar store:** for models uploaded from headsets, at `/avatars/<hash>`.
- **LAN discovery:** it answers a UDP broadcast on port 8089, so headsets find it on their
  own. Over USB, `adb reverse tcp:8080 tcp:8080` also works.

**In VR:**

- Open the menu's **Together** section and pick **Create a room**, or join one of the listed
  rooms.
- Everyone in a room sees everyone else's avatar and name tag.
- Opening a scan opens it for everyone. Each person loads it from their own headset or from the
  server, by file name.
- **Scans the server lacks get uploaded.** If the scan isn't on the server, the person who
  opened it (headset or web app) uploads it there, then announces it again so everyone
  else loads it. The server never overwrites an existing file.
- **One shared floor.** The scan's floor height (the estimate plus any **Set floor** /
  **Floor height** correction) travels with the scene announcement, and everyone adopts it.
  In walk mode that puts the same scan floor on each person's real floor, as their headset
  tracks it. Every avatar's feet stand on it, unless the person is flying far above it.
- **Voice chat (microphone)** turns your mic on. Voice runs at 16 kHz in 20 ms frames,
  mu-law encoded (16 kB/s while you talk), with a silence gate. It uses the platform's voice
  preset for echo cancellation, and everyone's voice comes from their avatar's head
  (distance falloff and panning). A green light next to a name tag shows who is talking.
- **The web app joins the same rooms** when it's opened from the laptop server
  (`http://localhost:8080` over `adb reverse` on a Quest, or any browser on the LAN). It
  connects over WebSocket (`/relay-ws`) and shares poses, scenes and voice with the native
  clients. Opened from GitHub Pages it keeps its own peer-to-peer rooms.
- Poses go out at 20 Hz in scene coordinates, so people line up in the scan however each of
  them moved or scaled it.

**Avatars:**

- **Avatar** cycles through Simple, any `.glb`/`.vrm` on the headset (scan folders and their
  `avatars/` subfolders), and the server library (shown as `[PC] name`).
- Your model is uploaded to the server by content hash and downloaded by everyone else.
- **Rigged humanoids** get full-body IK. Bones come from VRM 0.x/1.0 metadata or from
  Mixamo, Ready Player Me or VRoid bone names. The head and neck follow the headset, the spine
  bends toward it, the arms reach the controllers with two-bone IK, and the hands take the
  controller orientation. The feet stay planted and step when you move away, and the hips drop
  when you crouch.
- **VRM helper bones** follow too (`VRMC_node_constraint`: roll, aim and rotation).
- **Other models** move as one rigid piece, scaled to your height.
- **Show my body** draws your own avatar with its head region (head, hat, hair) hidden.
- **Eye height** (stand up and press) scales your avatar to you.

**Basketball:** "Basketball" in the menu spawns a size-7 ball in front of you.

- Grab it with either grip and let go to throw it; it leaves with your hand's speed.
- It bounces off the scan itself. Opaque splats are indexed in a grid as oriented discs or
  blobs, from their rotation and scale, so walls, furniture and the shared floor all stop it.
- It rolls, spins and settles.
- In a room, whoever last touched it runs its physics and sends its state at 20 Hz. The server
  replays the latest state to people who join later. The web app shows it but can't grab it.

**Occlusion:** avatars and controllers are drawn first and write depth; the splats then
depth-test against them. Scan geometry in front of someone hides them, and splats behind an
avatar are skipped.

**Floor level:**

- **Set floor:** point at the scan's floor and pull the trigger. The scan moves so that point
  sits on your real floor.
- **Floor height:** fine-tunes it in 1 cm steps with the stick.
- The correction is saved per scan and applied in walk mode on every load.

**Limits:**

- The web app shows GLB/VRM users as its simple avatar; the native clients show web users the
  same way.

`tools/room_bot.py` is a test peer: it walks in a circle, can upload an avatar, and can
announce a scene.

```bash
python3 -I tools/room_bot.py --room test --avatar Soldier.glb --scene Room.ply --floor -0.82
```

## Files

| Device | Folders scanned |
|---|---|
| Quest | `/sdcard/Download/GaussianSplats`, `/sdcard/Download`, `/sdcard/Splats`, `/sdcard/Android/data/io.github.benjamincbenet.splatquest/files` |
| Frame | `~/Splats`, `<app folder>/splats`, `~/Downloads` |

Files can also come from the PC:

- Set `server=http://<pc>:8080` in the settings file, or run `splatquest --server http://<pc>:8080` on the Frame.
- `serve.py` files then show up as `[PC] …`.

On the Quest, reading Download needs **All files access**. Use either:

- the menu's *Allow access to all files* entry, or
- this command:

```bash
adb shell appops set --uid io.github.benjamincbenet.splatquest MANAGE_EXTERNAL_STORAGE allow
```

## Controls

**Menu** (opens at start; B/Y or Menu toggles it):

- Point with a controller and pull the trigger, or use the stick up/down and A.
- Stick left/right changes the selected setting.

**Fly** (left stick click toggles Walk):

- Left stick moves.
- Right stick turns and moves up or down.
- Hold either trigger to go faster.

**Walk:**

- Your real floor is the scan's floor.
- Right stick snap-turns.
- The left stick glides.
- *Walk speed* multiplies your physical steps.

**Both modes:**

- One grip drags the scene.
- Two grips rotate it, and in Fly mode also scale it.
- A/X resets the view.

## Mirror and accessories

**Mirror** (menu) places a mirror in front of you, standing on the scan's floor. Grip it to move
it. It shows avatars, accessories and the basketball, not the scan: reflecting splats would need
a second sort and projection per eye. Only you see your mirror.

**Accessories** (menu) lists a few built-in items plus every `.glb` / `.vrm` in an `accessories`
folder, on the headset (e.g. `/sdcard/Splats/accessories`) or on the server.

- Trigger puts an item on or takes it off. Stick left/right changes where it goes: head, face,
  neck, back or either hand.
- Worn items get Size, Up / down, Forward / back and Turn rows. The fit is saved.
- Everyone in the room with this version sees what you wear, up to 8 items each.
- Draco and meshopt compressed files aren't supported.

To add models from a PC browser, open `http://localhost:8080/upload.html` while `serve.py` runs.

## Without the server

`serve.py` is optional. When it can't be reached the app keeps running with the scans and models
on the headset, plus a saved copy of any server avatar or accessory you use. It looks for the
server again in the background while the menu is open, follows it to a new address, and rejoins
the room you were in. `splatquest --net-test` (Linux build) checks the timeouts.

## Build

The shaders are checked in as SPIR-V in `src/gen/`. Run `tools/compile_shaders.sh` after
editing `shaders/`.

**Quest** (Android SDK + NDK, no Gradle):

```bash
tools/build_android.sh
```

```bash
adb install -r build/SplatQuest.apk
```

Open a file on launch:

```bash
adb shell am start -n io.github.benjamincbenet.splatquest/android.app.NativeActivity -e file /sdcard/Download/scan.ply
```

**Steam Frame:**

```bash
tools/build_frame.sh
```

This builds in Valve's sniper arm64 SDK image under qemu-user and bundles the OpenXR loader in
`lib/`. To install it on a Frame in developer mode in one step:

```bash
tools/install_frame.py --host frame
```

The script:

- **Pairs once:** it registers an SSH key with the Frame's devkit service, so open
  Settings > Developer > **Pair new host** the first time.
- **Copies the app** to `~/devkit-game/SplatQuest`.
- **Adds a "SplatQuest" VR shortcut** to the Steam library, under Non-Steam.

The binary runs directly on SteamOS, so no runtime container is needed. Tested on a Frame:
SteamVR OpenXR, Turnip Adreno 750, Frame controller profile, foveation, 72 Hz.

Or deploy by hand:

1. Turn on Developer Mode on the Frame and pair it in the **SteamOS Devkit Client**.
2. Use **Title Upload** with these fields:
   - Local Folder: `build/frame`
   - Start Command: `splatquest`
   - Runtime: **Steam Linux Runtime 3.0 ARM64 (Sniper)**
3. Put scans in `build/frame/splats/` before uploading, or copy them to `~/Splats` over ssh:

```bash
scp scan.ply steamos@frame:Splats/
```

The Frame controller uses `XR_VALVE_frame_controller_interaction`
(`/interaction_profiles/valve/frame_controller_valve`), with Touch and Index bindings as
fallbacks.

**Renderer check without a headset** (lavapipe in a container):

```bash
podman build -t splatquest-x64test -f tools/Containerfile.x64test tools
```

```bash
podman run --rm -v $PWD:/src:Z -v ~/Splats:/splats:ro,Z -w /src splatquest-x64test sh -c 'cmake -S . -B build/x64 -G Ninja && ninja -C build/x64 splatquest && LD_LIBRARY_PATH=build/x64/third_party/OpenXR-SDK/src/loader build/x64/splatquest --render-test /splats/scan.ply build/out.ppm'
```

## Third-party

| Component | Where | License |
|---|---|---|
| OpenXR SDK 1.1.65 (headers and loader) | `third_party/OpenXR-SDK` | Apache-2.0 |
| Khronos OpenXR loader for Android | `third_party/openxr-android` | Apache-2.0 |
| miniaudio 0.11.22 (voice I/O) | `third_party/miniaudio` | public domain / MIT-0 |
| cgltf 1.15 (glTF/GLB parsing) | `third_party/cgltf` | MIT |
| stb_image (PNG/JPEG avatar textures) | `third_party/stb` | public domain / MIT |
| stb_truetype | `third_party/stb` | public domain / MIT, used only by `tools/bake_font.c` |
| DejaVu Sans glyphs | baked into `src/font_atlas.h` | Bitstream Vera license |
