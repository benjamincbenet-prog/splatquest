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
- **Limits.** Only spherical harmonics band 0 (base colour) is used. Compressed SuperSplat
  `.ply` files are not supported yet.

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
`lib/`. To deploy:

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
| stb_truetype | `third_party/stb` | public domain / MIT, used only by `tools/bake_font.c` |
| DejaVu Sans glyphs | baked into `src/font_atlas.h` | Bitstream Vera license |
