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
nix build .#sdl-freerdp      # result/bin/sdl-freerdp.exe, weaselway-vail.exe, weaselway-vail.msi, SDL3.dll, SDL3_ttf.dll
```

Output, all in `build/`:

- `sdl-freerdp.exe`: statically linked; imports only Windows system DLLs
  (UCRT `api-ms-win-crt-*`) plus SDL
- `weaselway-vail.exe`: the optional service for
  [zero copy over VAIL](#zero-copy-over-vail)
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

## Zero copy over VAIL

By default weaselwayd reads every frame back from the GPU into gfxredir's
shared memory, and the client copies it onto the GPU again. With the
`weaselway-vail.exe` service running, the client gets the compositor's GPU
buffers instead and copies the changed part of each frame from GPU memory to
GPU memory. weaselwayd then reads nothing back.

The package builds an installer, `weaselway-vail.msi`, which each release
also has as `weaselway-vail-vX.Y.Z.msi`. It installs the
exe to `%ProgramFiles%\Weaselway` and installs and starts the service
`WeaselwayVail`, which starts with Windows. Installing a newer MSI
replaces the older one. "Installed apps" in Settings removes it. For a
silent install, run `msiexec /i weaselway-vail-vX.Y.Z.msi /qn` from an
elevated prompt.

To install into another folder, add `INSTALLFOLDER="D:\Weaselway"` to the
`msiexec` command line. Newer MSIs install into the folder of the last
install; to move the service, remove it and install it again. Before the
MSI copies the files, it runs `weaselway-vail.exe --secure-folder` as
SYSTEM, from a copy in the MSI. That command creates the folder, or takes
one that holds only the service's files, and lets only SYSTEM and
Administrators change it. It refuses links, network paths, folders that
hold other files and folders that users other than administrators can
change, or whose parent folders they can change: a LocalSystem service in
such a folder would let them run any program as LocalSystem. On refusal the MSI fails with error 1722 and rolls
back, and the reason is in the Application event log under the source
`WeaselwayVail`.

The package builds the MSI with wixl from msitools, from
`client/SDL/SDL3/weaselway-vail.wxs`. Its version comes from the commit's
date (year, month, minute of the month, such as 26.12.2636), so a later
build upgrades an earlier one; `build-freerdp.sh` does not build it.

`weaselway-vail.exe --ping` asks the running service whether it is
registered with the WSL VM; it works only from an interactive logon, not
over SSH. `weaselway-vail.exe --run` does the service's work without
the service manager, logging to the console until Ctrl+C. It must run as
SYSTEM, for example with `psexec -s` or a scheduled task with
`/ru SYSTEM`, because administrators cannot open the token of the VM's
worker process. Stop the service first. The service writes its log to `weaselway-vail.log` next to its
exe. The client uses the service when it finds it, and `-sdl-vail` turns
that off.

The service exists because of how dxgkrnl (the Windows GPU kernel driver that
WSL's `/dev/dxg` talks to) shares GPU objects with the host. The guest asks
for a share with `LX_DXSHAREOBJECTWITHHOST`, and dxgkrnl puts an NT handle to
the object into the VM's VAIL process. A process becomes that process with
`D3DKMTRegisterVailProcess()`, and that call only lets
`NT VIRTUAL MACHINE\Virtual Machines` through, which no user and no
administrator holds. WSL never changes that. So the service, running as
LocalSystem, finds the WSL VM through HCS (the Host Compute Service, the
hcsdiag/`computecore.dll` API that lists running VMs), borrows the token of
the VM's worker process `vmwp.exe` for that one call, and reverts.

The client stays a normal user process and talks to the service on the pipe
`\\.\pipe\weaselway-vail`:

- `PING` registers with the running WSL VM if that has not happened. The
  client sends it when the `wwdisplay` channel opens, and announces VAIL to
  the server only if the service is registered. After `wsl --shutdown` the
  next client registers the service with the new VM.
- `CLAIM` moves a handle from the service into the client's process with
  `DuplicateHandle`. The service hands out only objects of the types
  `DxgkSharedResource` and `DxgkSharedSyncObject`, never its own handles.
  When no client is connected, it closes the shared objects nobody claimed.

The pipe accepts interactive users and refuses network logons. Every
interactive user of the machine can claim the handles the service holds, so
this assumes that one person uses the machine.

The frames go over the `wwdisplay` channel (see
`include/freerdp/channels/wwdisplay.h` for the PDUs):

1. The client sends `VAIL_CAPS` when the service answered.
2. For each scanout buffer, weaselwayd shares the buffer once and sends
   `VAIL_BUFFER` with the handle value. The client claims the handle, and
   the presenter opens it with `ID3D12Device::OpenSharedHandle` the first time
   it draws from it.
3. For each frame, weaselwayd sends `VAIL_PRESENT` with the buffer and the
   changed rectangle. Its id comes from gfxredir's sequence, so the client
   can tell which of a VAIL and a gfxredir present is newer.
4. The presenter copies the rectangle into its own texture on the GPU and
   sends `VAIL_ACK` when the copy has finished. weaselwayd counts an
   unacked present like an unacked gfxredir frame, so a slow client slows
   the compositor down.

The compositor can render on another GPU than the one that drives the
display, such as a laptop's NVIDIA GPU. `OpenSharedHandle` on the
presenter's device then fails with `E_INVALIDARG`, and the presenter tries a
Direct3D 12 device on each other adapter. On the adapter that opens the
buffer, a copy queue copies the changed rectangle into a buffer in a heap
shared across adapters, which lives in system memory. The presenter's queue
waits on a fence shared across adapters and copies from that buffer into its
texture.

There is no fence between the guest and the client. dxgdrm waits for the
compositor's rendering to finish before it reports a commit, so a buffer is
complete when weaselwayd presents it.

When the client cannot claim or open a buffer, it acks with a status other
than 0. weaselwayd then sends gfxredir frames for the rest of the
connection. Without the service, with `-sdl-vail`, or without the Direct3D
11 presenter's zero-copy path (`-sdl-zero-copy`), the client never sends
`VAIL_CAPS`, and everything goes through gfxredir as before.

On the Intel HD 630 of the test machine, about every second
`OpenSharedHandle` on a valid VAIL handle fails with `E_NOINTERFACE`, and the
next call succeeds. The presenter therefore tries up to 16 times before it
gives up.

## CI

[build.yml](.github/workflows/build.yml) builds the package on pushes to
`main` and on pull requests and uploads the client, its DLLs and
`weaselway-vail.msi` as an artifact.
[release.yml](.github/workflows/release.yml) does the same for a tag and
attaches `freerdp-<tag>.zip`, for running the client without the weaselway
image, and the MSI on its own as `weaselway-vail-<tag>.msi` to a release. Both use weaselway.cachix.org and push what
they build to it (token in the `CACHIX_AUTH_TOKEN` secret), so the toolchain
is not compiled on every run and the weaselway image build finds the client
there. Pull requests from forks get no secrets and only read the cache.
