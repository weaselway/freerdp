# Building FreeRDP for weaselway (Nix)

This builds the Windows SDL3 client (`sdl-freerdp.exe`) that
`weaselway/bin/ww-start-viewer.sh` runs, for x86_64 and for Windows on ARM
(aarch64). It cross-compiles with the dev shells in [flake.nix](flake.nix).
Nothing is installed.

```sh
nix develop -c ./build-freerdp.sh          # x86_64, output in build/x86_64/
nix develop .#arm64 -c ./build-freerdp.sh  # aarch64, output in build/aarch64/
```

The same builds as packages, which is what CI and the weaselway image use:

```sh
nix build .#sdl-freerdp        # result/bin/sdl-freerdp.exe, SDL3.dll, SDL3_ttf.dll
nix build .#sdl-freerdp-arm64
```

Each output directory holds:

- `sdl-freerdp.exe`: statically linked, libc++ included; imports only
  Windows system DLLs (UCRT `api-ms-win-crt-*`) plus SDL
- `SDL3.dll`, `SDL3_ttf.dll`: copy these next to the exe

The cmake configuration lives in [build-freerdp.sh](build-freerdp.sh) and is
the only place the flags are kept. The dev shell sets `TARGET_ARCH`, which
picks the architecture. The script runs `cmake` only when
`build/freerdp-<arch>/okay` is missing, so to re-apply changed flags run
`rm -rf build/freerdp-<arch>`. Incremental rebuilds after that are just the
script again, or `cmake --build build/freerdp-<arch>`.

## How the Nix shell fits the script

- **Toolchain:** the prebuilt Linux release of
  [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), clang targeting
  **UCRT**, for both architectures. GCC has no `aarch64-w64-mingw32` target,
  and nixpkgs' LLVM one (`pkgsCross.ucrtAarch64`) fails to build its
  compiler-rt in nixos-26.05. Being prebuilt, llvm-mingw also needs no
  binary cache: no machine compiles a cross toolchain.
- **`source mingw-env`:** that is an Arch helper. The shell provides a small
  `mingw-env` on `PATH` that exports `CC`/`CXX`/`AR`/`RANLIB`/`RC` for the
  cross tools. llvm-mingw's `-gcc` and `-g++` names call clang.
- **SDL3 and SDL3_ttf:** the script takes the DLLs and import libraries out of
  the official VC development zips, which SDL builds with MSVC. The C ABI is
  the same, and the mingw tarballs have no aarch64 build.
- **OpenSSL:** MSYS2's packages from its LLVM environments, `clang64` and
  `clangarm64`, which link against UCRT too.
- **Downloads:** the script fetches SDL3, SDL3_ttf and OpenSSL itself into
  `build/`, so the shell only adds curl, tar, unzip, zstd and cacert. No
  nixpkgs Windows libraries are used.
- **wine:** only added on x86_64 hosts, since nixpkgs has no aarch64 wine64.

## Notes

- The `wwdisplay` channel (`channels/wwdisplay`, DVC `Weaselway::Display`)
  is weaselway's own: the client sends the physical refresh rate of the
  monitor its window is on, the highest with dynamic refresh rate or VRR,
  and weaselwayd gives the virtual display that rate. weaselwayd sends the
  session's sleep and idle inhibitors back, and the client holds them as
  Windows power requests (`client/SDL/SDL3/sdl_win32_power.cpp`). The
  channel also carries the VAIL messages (see below). The format is in
  `include/freerdp/channels/wwdisplay.h`.

- Windows stops the cursor at the edge of the screen, so the absolute mouse
  positions never push against the barriers a compositor puts there, such
  as GNOME's hot corner. While the cursor sits on the edge of a session
  window and Windows holds it there, the client reads the mouse's Raw Input
  and sends what moves past the edge as RDP relative mouse events
  (`client/SDL/SDL3/sdl_win32_edge_push.cpp`).

- With `/mouse:relative` the SDL3 client grabs the mouse in SDL's relative
  mode while a window has the focus, and the grab hotkey toggles it. The
  cursor stays visible: a 1x1 mouse rect holds it at the position the
  server reports. FreeRDP takes those reports only with `GrabMouse` set, so
  `/mouse:relative` sets it. While the mouse is not grabbed, a hint at the
  bottom of each window says how to grab it. The window can get the focus
  before the server's capabilities say that it takes relative motion, so the
  client checks the focus again once connected.

- With `/sdl-touchpad-raw` the SDL3 client forwards every touchpad contact,
  not only gestures of three or more fingers, and the server moves its
  pointer, taps and scrolls with them. While fingers are down the client
  holds the Windows cursor with a 1x1 `ClipCursor` (SDL's mouse rect while
  `/mouse:relative` has the mouse), drops the mouse input Windows makes of
  the touchpad, and follows the positions the server reports. It sets
  `GrabMouse` for that. Right Ctrl+Right Shift+T turns it off and on
  (`client/SDL/SDL3/sdl_win32_touchpad.cpp`).

- With `/sdl-draw-cursor` the SDL3 client draws the guest's cursor itself, on
  the Direct3D 11 presenter's swap chain, instead of handing the image to
  Windows. It asks weaselwayd with Weaselway::Display's `CURSOR_CAPS` and
  starts once the server sends the flags back. From then on the server sends
  `CURSOR_POSITION` on every move of the cursor plane, and the client hides
  the Windows cursor over its windows and draws the image there, scaled like
  the desktop. The cursor lands where the compositor put it, hotspot or not,
  so a compositor that leaves the plane's hotspot at 0,0 (niri) shows its
  cursor in the right place. The cost is latency: in absolute mode the
  cursor moves only after the guest has moved its plane. A position marked
  `FRAME_FOLLOWS` waits up to 20 ms for the frame of the same commit, so the
  cursor does not take the swap chain's slot from that frame. With
  `/mouse:relative` the hidden Windows cursor is still held at the reported
  position. Without the presenter, or in RemoteApp, the flag does nothing.

- `/hotkey-mod:<keys>` sets the modifier keys of the SDL3 client's hotkeys,
  Right Ctrl+Right Shift by default. It takes `lctrl`, `rctrl`, `lshift`,
  `rshift`, `lalt`, `ralt`, `lwin` and `rwin`, joined by `+`. Upstream reads
  the modifiers from `SDL_KeyModMask` in `sdl-freerdp.json`, but this build
  has no JSON library (`WITH_WINPR_JSON=OFF`), so the client ignores that
  file. The option takes no generic `ctrl`, because the hotkey check needs
  every listed key held (`client/SDL/SDL3/sdl_input.cpp`).

- The RDPEI client sends touch frames from a thread, at most every 20 ms,
  which Windows' 15.6 ms clock makes about 31 ms. `FlushTouch`, new in
  `RdpeiClientContext`, sends the contacts given so far as one frame right
  away. The SDL3 client calls it when its queue holds no more finger
  events. SDL queues all fingers of one `WM_TOUCH` message together, and
  the raw touchpad code all fingers of one report, so the server gets the
  touchscreen's or touchpad's report rate. The thread no longer spins while it
  waits out the 20 ms.

## Frames over VAIL

By default the client makes two GPU textures per window and shares them
with the WSL VM over VAIL. weaselwayd draws each frame into one of them, and
the client draws the window straight from that texture. Without VAIL,
weaselwayd reads every frame back from the GPU into gfxredir's shared memory,
and the client copies it onto the GPU again.

At startup the client logs the path its frames take (`frames: ...`) and
shows it in a note in each window: dark green when they stay on one GPU,
dark yellow when they go through system memory (VAIL across adapters, or
gfxredir).

Sharing needs no service and no elevation. The client creates each texture
as a shared Direct3D 12 resource and passes its NT handle to
`D3DKMTDuplicateHandle` with the GUID of the WSL VM. dxgkrnl (the Windows GPU
kernel driver behind WSL's `/dev/dxg`) sends the resource into the VM and
returns a token. In the guest, dxgdrm's `DRM_IOCTL_DXGDRM_CLAIM_HOST_RESOURCE`
turns the token into a file descriptor that weaselwayd imports (dxgdrm 1.3 or
newer). The client finds the VM's GUID on the command line of the user's
`wslhost.exe` (`--vm-id`), which any process of the same user may read
(`client/SDL/SDL3/sdl_win32_vail.cpp`).

The textures go over the `wwdisplay` channel (see
`include/freerdp/channels/wwdisplay.h` for the PDUs):

1. The client sends `VAIL_CAPS` when it finds a WSL VM.
2. For each monitor, and again when its size or GPU changes, weaselwayd
   sends `VAIL_TARGET` with the size and the LUID (the locally unique ID
   Windows gives each adapter) of the GPU it renders on. The client makes
   two textures on that adapter, shares them, and sends a `VAIL_BUFFER` with
   the token of each. They replace the textures of the earlier target.
3. For each frame, weaselwayd draws into the texture the client does not
   show and sends `VAIL_PRESENT` with that texture and the changed
   rectangle. Its id comes from gfxredir's sequence, so the client can tell
   which of a VAIL and a gfxredir present is newer.
4. The presenter draws from the new texture from then on and sends
   `VAIL_ACK` once the GPU has finished the draws that read the other one.
   weaselwayd draws the next frame into that one only after the ack, so a
   slow client slows the frames down.

The compositor can render on another GPU than the one that drives the
display, such as a laptop's NVIDIA GPU. The presenter then makes the textures
with a Direct3D 12 device on that adapter. For each frame, a copy queue on
that adapter copies the changed rectangle into a buffer in a heap shared
across adapters, which lives in system memory. The presenter's queue waits
on a fence shared across adapters and copies from that buffer into its own
texture.

There is no fence between the guest and the client. weaselwayd waits for its
drawing to finish before it sends `VAIL_PRESENT`.

When the client cannot make or share a texture, it sends token 0; when it
cannot show one, it acks with a status other than 0. weaselwayd then sends
gfxredir frames for the rest of the connection. With `-sdl-vail`, without a
WSL VM, or without the Direct3D 11 presenter's zero-copy path
(`-sdl-zero-copy`), the client never sends `VAIL_CAPS`, and everything goes
through gfxredir as before.

## HDR

The client tells weaselwayd whether Windows has HDR on for the monitor each
window is on, so the guest's desktop can offer HDR exactly then (weaselway
ADR 0042). It sends `HDR_INFO` on `Weaselway::Display` when the channel opens
and whenever a value changes: the HDR flag, the SDR white level, the peak,
full-frame and minimum luminance, and the primaries. It reads them from
`IDXGIOutput6::GetDesc1` on a DXGI factory made for each query (an older
factory keeps stale values) and from `DisplayConfigGetDeviceInfo`. Windows
sends no message for a brightness change, so the client queries once a
second, at once after `WM_DISPLAYCHANGE`, and 300 ms after the last window
move. A window without the Direct3D 11 presenter reports HDR off.

Each frame comes with a colour tag: the colorspace and transfer curve at the
end of `VAIL_PRESENT`, or the gfxredir buffer format, where `0x57570001` and
`0x57570002` are weaselway's 10-bit formats (`R10G10B10A2` with PQ or gamma
2.2, both BT.2020). The presenter's swap chain is always `R10G10B10A2`, and
it calls `SetColorSpace1` when the tag changes: PQ BT.2020 for HDR10, gamma
2.2 BT.2020 for wide colour, gamma 2.2 BT.709 otherwise. While the swap chain
is PQ, the overlays and the drawn cursor are converted from sRGB to PQ at the
monitor's SDR white level. The stats show the swap chain's colour space and
whether DWM composes the frames or scans them out directly.

## CI

[build.yml](.github/workflows/build.yml) builds both packages on pushes to
`main` and on pull requests and uploads each client with its DLLs as an
artifact, `freerdp-amd64` and `freerdp-arm64`.
[release.yml](.github/workflows/release.yml) does the same for a tag and
attaches `freerdp-amd64-<tag>.zip` and `freerdp-arm64-<tag>.zip` to a
release. weaselway's installer downloads them. Releases up to v1.8.2 have
only an x86_64 `freerdp-<tag>.zip`. This repository has GitHub's immutable
releases turned on, so a published tag name can never be used again; v1.6.0
is lost that way.

Both workflows push what they build to weaselway.cachix.org (token in the
`CACHIX_AUTH_TOKEN` secret), where the weaselway image build finds the
client. Pull requests from forks get no secrets and only read the cache.
