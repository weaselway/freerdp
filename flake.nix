{
  description = "FreeRDP's SDL3 client for Windows (x86_64 and aarch64, mingw-w64 with UCRT)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";
  };

  outputs =
    { self, nixpkgs }:
    let
      forAllSystems =
        f:
        nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ] (
          system: f nixpkgs.legacyPackages.${system}
        );

      # build-freerdp.sh does `source mingw-env <triple>`, which is an Arch
      # mingw-w64-environment helper. Here the cross tools are already on
      # PATH; all the shim has to do is point the usual variables at them.
      mkMingwEnv =
        pkgs:
        pkgs.writeTextFile {
          name = "mingw-env";
          destination = "/bin/mingw-env";
          executable = true;
          text = ''
            export CC=$1-gcc
            export CXX=$1-g++
            export AR=$1-ar
            export RANLIB=$1-ranlib
            export RC=$1-windres
          '';
        };

      # The toolchain for both architectures. GCC has no aarch64-w64-mingw32
      # target, and nixpkgs' LLVM one (pkgsCross.ucrtAarch64) fails to build
      # its compiler-rt. llvm-mingw is the usual toolchain for Windows on ARM
      # and targets x86_64 as well, with UCRT; its Linux release runs once
      # autoPatchelf points it at nixpkgs' libraries. Being prebuilt, it also
      # spares every machine without the binary cache a cross gcc build.
      llvmMingwVersion = "20261202";
      llvmMingwHashes = {
        aarch64-linux = "sha256-ss8gvF6MoqHJoVtNBgq43lHN5H30yY3T605/q3Vb9Lc=";
        x86_64-linux = "sha256-puIlGw6AA1eVcmr+a49b58CVgm/yhDQYjOGMS4LwgCs=";
      };
      mkLlvmMingw =
        pkgs:
        pkgs.stdenv.mkDerivation {
          pname = "llvm-mingw";
          version = llvmMingwVersion;
          src = pkgs.fetchurl {
            url = "https://github.com/mstorsjo/llvm-mingw/releases/download/${llvmMingwVersion}/llvm-mingw-${llvmMingwVersion}-ucrt-ubuntu-22.04-${pkgs.stdenv.hostPlatform.uname.processor}.tar.xz";
            hash = llvmMingwHashes.${pkgs.stdenv.hostPlatform.system};
          };
          nativeBuildInputs = [ pkgs.autoPatchelfHook ];
          buildInputs = [
            pkgs.stdenv.cc.cc.lib
            pkgs.zlib
            pkgs.zstd
          ];
          dontConfigure = true;
          dontBuild = true;
          # The Windows libraries in it are not for the host's strip.
          dontStrip = true;
          installPhase = ''
            runHook preInstall
            cp -a . $out
            # The build needs no debugger, and the x86_64 release's lldb links
            # ncurses, libxml2 and liblzma.
            rm -f $out/bin/lldb* $out/lib/liblldb*
            runHook postInstall
          '';
        };

      # build-freerdp.sh's TARGET_ARCH for each package and dev shell.
      arches = {
        x86_64 = {
          suffix = "";
          msys2Env = "clang64";
        };
        aarch64 = {
          suffix = "-arm64";
          msys2Env = "clangarm64";
        };
      };

      # Tools that run on the build machine, for both the package and the
      # dev shell.
      buildTools = pkgs: [
        (mkLlvmMingw pkgs)
        (mkMingwEnv pkgs)
        pkgs.cmake
        pkgs.ninja
        pkgs.pkg-config
        pkgs.zstd
        pkgs.unzip
      ];
    in
    {
      # The Windows client, sdl-freerdp.exe with SDL3.dll and SDL3_ttf.dll next
      # to it, as a package: sdl-freerdp for x86_64, sdl-freerdp-arm64 for
      # Windows on ARM. Built by build-freerdp.sh itself, so the cmake flags
      # and the dependency pins stay in one place: the SDL3, SDL3_ttf and
      # OpenSSL archives it would download are fetched here instead, at the
      # versions and hashes read out of the script, and unpacked where it
      # looks for them. A native stdenv: llvm-mingw brings its own compiler
      # and sysroot.
      packages = forAllSystems (
        pkgs:
        let
          script = builtins.readFile ./build-freerdp.sh;
          pin = name: builtins.head (builtins.match ".*\n${name}=([^\n]*)\n.*" script);
          sdlUrl =
            repo: name: version:
            "https://github.com/libsdl-org/${repo}/releases/download/release-${version}/${name}-devel-${version}-VC.zip";
          sdl3Version = pin "SDL3_VERSION";
          sdl3TtfVersion = pin "SDL3_TTF_VERSION";
          opensslVersion = pin "OPENSSL_VERSION";
          sdl3 = pkgs.fetchurl {
            url = sdlUrl "SDL" "SDL3" sdl3Version;
            sha256 = pin "SDL3_SHA256";
          };
          sdl3-ttf = pkgs.fetchurl {
            url = sdlUrl "SDL_ttf" "SDL3_ttf" sdl3TtfVersion;
            sha256 = pin "SDL3_TTF_SHA256";
          };

          mkClient =
            arch:
            let
              inherit (arches.${arch}) suffix msys2Env;
              openssl = pkgs.fetchurl {
                url = "https://mirror.msys2.org/mingw/${msys2Env}/mingw-w64-clang-${arch}-openssl-${opensslVersion}-any.pkg.tar.zst";
                sha256 = pin "OPENSSL_SHA256_${arch}";
              };
            in
            pkgs.stdenv.mkDerivation {
              pname = "sdl-freerdp-windows${suffix}";
              version = "3-weaselway";
              src = self;

              nativeBuildInputs = buildTools pkgs;

              TARGET_ARCH = arch;

              # build-freerdp.sh runs cmake itself.
              dontUseCmakeConfigure = true;
              dontUseNinjaBuild = true;
              dontUseNinjaInstall = true;
              dontStrip = true;

              buildPhase = ''
                runHook preBuild

                mkdir -p build/vc build/openssl-${msys2Env}-${opensslVersion}
                unzip -q ${sdl3} -d build/vc
                unzip -q ${sdl3-ttf} -d build/vc
                tar xf ${openssl} -C build/openssl-${msys2Env}-${opensslVersion}

                bash ./build-freerdp.sh

                runHook postBuild
              '';

              installPhase = ''
                runHook preInstall
                # Executable, or WSL interop will not run it from the store.
                install -Dm755 -t $out/bin build/${arch}/sdl-freerdp.exe
                install -Dm644 -t $out/bin build/${arch}/SDL3.dll build/${arch}/SDL3_ttf.dll
                runHook postInstall
              '';
            };
        in
        rec {
          sdl-freerdp = mkClient "x86_64";
          sdl-freerdp-arm64 = mkClient "aarch64";
          default = sdl-freerdp;
        }
      );

      # default builds for x86_64, arm64 for Windows on ARM.
      devShells = forAllSystems (
        pkgs:
        let
          mkDevShell =
            arch:
            pkgs.mkShell {
              nativeBuildInputs =
                buildTools pkgs
                ++ [
                  pkgs.file
                  pkgs.git
                  # build-freerdp.sh fetches the SDL3/SDL3_ttf zips and the
                  # MSYS2 OpenSSL package itself.
                  pkgs.curl
                  pkgs.cacert
                  pkgs.gnutar
                ]
                # wine only exists for x86 hosts.
                ++ pkgs.lib.optional pkgs.stdenv.hostPlatform.isx86_64 pkgs.wine64;

              TARGET_ARCH = arch;

              shellHook = ''
                echo "cross toolchain: $(${arch}-w64-mingw32-gcc --version | head -n1)"
                echo "build with:      ./build-freerdp.sh (output in build/${arch})"
              '';
            };
        in
        {
          default = mkDevShell "x86_64";
          arm64 = mkDevShell "aarch64";
        }
      );
    };
}
