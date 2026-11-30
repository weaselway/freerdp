# Building FreeRDP for weaselway (Nix)

This builds the Windows SDL3 client (`sdl-freerdp.exe`) that
`weaselway/ww-start-viewer.sh` runs. It cross-compiles with the dev shell in
[flake.nix](flake.nix) (nixpkgs `nixos-26.05`, `pkgsCross.ucrt64`). Nothing
is installed.

```sh
nix develop -c ./build-freerdp.sh
```

The same build as a package, which is what CI and the weaselway image use:

```sh
nix build .#sdl-freerdp      # result/bin/sdl-freerdp.exe, SDL3.dll, SDL3_ttf.dll
```

Output, all in `build/`:

- `sdl-freerdp.exe`: statically linked; imports only Windows system DLLs
  (UCRT `api-ms-win-crt-*`) plus SDL
- `SDL3.dll`, `SDL3_ttf.dll`: copy these next to the exe

The cmake configuration lives in [build-freerdp.sh](build-freerdp.sh) and is
the only place the flags are kept. It runs `cmake` only when
`build/freerdp/okay` is missing, so to re-apply changed flags run
`rm -rf build/freerdp`. Incremental rebuilds after that are just the script
again, or `cmake --build build/freerdp`.

## How the Nix shell fits the script

- **Toolchain:** `x86_64-w64-mingw32-gcc` 15.x targeting **UCRT**. It has to
  be UCRT and not msvcrt (`pkgsCross.mingwW64`), because the script links
  MSYS2's `ucrt64` OpenSSL. See the comment in the script.
- **`source mingw-env`:** that is an Arch helper. The shell provides a small
  `mingw-env` on `PATH` that exports `CC`/`CXX`/`AR`/`RANLIB`/`RC` for the
  cross tools.
- **Dependencies:** the script downloads SDL3, SDL3_ttf and OpenSSL itself
  into `build/`, so the shell only adds curl/tar/zstd/cacert. No nixpkgs
  Windows libraries are used.
- **`MINGW_SYSROOT`:** it doesn't exist on NixOS, so the script skips its
  `CMAKE_FIND_ROOT_PATH` confinement. The cross wrappers find the right
  libraries anyway.
- **wine:** only added on x86_64 hosts, since nixpkgs has no aarch64 wine64.

## Notes

- The `wwdisplay` channel (`channels/wwdisplay`, DVC `Weaselway::Display`)
  is weaselway's own: the client sends the physical refresh rate of the
  monitor its window is on, the highest with dynamic refresh rate or VRR,
  and weaselwayd gives the virtual display that rate. weaselwayd sends the
  session's sleep and idle inhibitors back, and the client holds them as
  Windows power requests (`client/SDL/SDL3/sdl_win32_power.cpp`). The format
  is in `include/freerdp/channels/wwdisplay.h`.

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

- On aarch64 hosts the mingw gcc isn't in the binary cache, so the first
  `nix develop` compiles it (two gcc builds). It is cached in the store after
  that.
- cache.nixos.org has no mingw/UCRT cross gcc for x86_64 either, so a machine
  that only uses it compiles the toolchain once. weaselway.cachix.org has it:

  ```sh
  nix develop \
    --extra-substituters https://weaselway.cachix.org \
    --extra-trusted-public-keys weaselway.cachix.org-1:aN6jpdbl2M5QNsR3U8zx1G/R0jHIkYkvX15G9jxPiHU= \
    -c ./build-freerdp.sh
  ```

  That needs a trusted nix user; otherwise add both to `nix.conf`.

## CI

[build.yml](.github/workflows/build.yml) builds the package on pushes to
`main` and on pull requests and uploads the exe and DLLs as an artifact.
[release.yml](.github/workflows/release.yml) does the same for a tag and
attaches `freerdp-<tag>.zip` to a release, for running the client without
the weaselway image. Both use weaselway.cachix.org and push what
they build to it (token in the `CACHIX_AUTH_TOKEN` secret), so the toolchain
is not compiled on every run and the weaselway image build finds the client
there. Pull requests from forks get no secrets and only read the cache.
