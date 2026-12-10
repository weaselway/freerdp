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

      # The aarch64 toolchain. GCC has no aarch64-w64-mingw32 target, and
      # nixpkgs' LLVM one (pkgsCross.ucrtAarch64) fails to build its
      # compiler-rt. llvm-mingw is the usual toolchain for Windows on ARM; its
      # Linux release runs once autoPatchelf points it at nixpkgs' libraries.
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
          ];
          dontConfigure = true;
          dontBuild = true;
          # The Windows libraries in it are not for the host's strip.
          dontStrip = true;
          installPhase = ''
            runHook preInstall
            cp -a . $out
            runHook postInstall
          '';
        };
    in
    {
      # The Windows client, sdl-freerdp.exe with SDL3.dll and SDL3_ttf.dll next
      # to it, as a package: sdl-freerdp for x86_64, sdl-freerdp-arm64 for
      # Windows on ARM. Built by build-freerdp.sh itself, so the cmake flags
      # and the dependency pins stay in one place: the SDL3, SDL3_ttf and
      # OpenSSL archives it would download are fetched here instead, at the
      # versions and hashes read out of the script, and unpacked where it
      # looks for them.
      packages = forAllSystems (
        pkgs:
        let
          script = builtins.readFile ./build-freerdp.sh;
          pin = name: builtins.head (builtins.match ".*\n${name}=([^\n]*)\n.*" script);
          sdlUrl =
            repo: name: version: kind:
            "https://github.com/libsdl-org/${repo}/releases/download/release-${version}/${name}-devel-${version}-${kind}";
          sdl3Version = pin "SDL3_VERSION";
          sdl3TtfVersion = pin "SDL3_TTF_VERSION";
          opensslVersion = pin "OPENSSL_VERSION";

          mkClient =
            {
              stdenv,
              arch,
              toolchain,
              sdlDir,
              sdlKind,
              sdl3Hash,
              sdl3TtfHash,
              msys2Env,
              msys2Package,
              opensslHash,
              outDir,
            }:
            let
              sdl3 = pkgs.fetchurl {
                url = sdlUrl "SDL" "SDL3" sdl3Version sdlKind;
                sha256 = sdl3Hash;
              };
              sdl3-ttf = pkgs.fetchurl {
                url = sdlUrl "SDL_ttf" "SDL3_ttf" sdl3TtfVersion sdlKind;
                sha256 = sdl3TtfHash;
              };
              openssl = pkgs.fetchurl {
                url = "https://mirror.msys2.org/mingw/${msys2Env}/mingw-w64-${msys2Package}-openssl-${opensslVersion}-any.pkg.tar.zst";
                sha256 = opensslHash;
              };
            in
            stdenv.mkDerivation {
              pname = "sdl-freerdp-windows${nixpkgs.lib.optionalString (arch == "aarch64") "-arm64"}";
              version = "3-weaselway";
              src = self;

              nativeBuildInputs = toolchain ++ [
                (mkMingwEnv pkgs)
                pkgs.cmake
                pkgs.ninja
                pkgs.pkg-config
                pkgs.zstd
                pkgs.unzip
              ];

              TARGET_ARCH = arch;

              # build-freerdp.sh runs cmake itself.
              dontUseCmakeConfigure = true;
              dontUseNinjaBuild = true;
              dontUseNinjaInstall = true;
              dontStrip = true;

              buildPhase = ''
                runHook preBuild

                mkdir -p ${sdlDir} build/openssl-${msys2Env}-${opensslVersion}
                for f in ${sdl3} ${sdl3-ttf}; do
                  case $f in
                  *.zip) unzip -q $f -d ${sdlDir} ;;
                  *) tar xf $f -C ${sdlDir} ;;
                  esac
                done
                tar xf ${openssl} -C build/openssl-${msys2Env}-${opensslVersion}

                bash ./build-freerdp.sh

                runHook postBuild
              '';

              installPhase = ''
                runHook preInstall
                # Executable, or WSL interop will not run it from the store.
                install -Dm755 -t $out/bin ${outDir}/sdl-freerdp.exe
                install -Dm644 -t $out/bin ${outDir}/SDL3.dll ${outDir}/SDL3_ttf.dll
                runHook postInstall
              '';
            };
        in
        rec {
          sdl-freerdp = mkClient {
            inherit (pkgs.pkgsCross.ucrt64) stdenv;
            arch = "x86_64";
            toolchain = [ ];
            sdlDir = "build";
            sdlKind = "mingw.tar.gz";
            sdl3Hash = pin "SDL3_SHA256";
            sdl3TtfHash = pin "SDL3_TTF_SHA256";
            msys2Env = "ucrt64";
            msys2Package = "ucrt-x86_64";
            opensslHash = pin "OPENSSL_SHA256";
            outDir = "build";
          };
          # A native stdenv: llvm-mingw brings its own compiler and sysroot.
          sdl-freerdp-arm64 = mkClient {
            inherit (pkgs) stdenv;
            arch = "aarch64";
            toolchain = [ (mkLlvmMingw pkgs) ];
            sdlDir = "build/vc";
            sdlKind = "VC.zip";
            sdl3Hash = pin "SDL3_VC_SHA256";
            sdl3TtfHash = pin "SDL3_TTF_VC_SHA256";
            msys2Env = "clangarm64";
            msys2Package = "clang-aarch64";
            opensslHash = pin "OPENSSL_ARM64_SHA256";
            outDir = "build/aarch64";
          };
          default = sdl-freerdp;
        }
      );

      devShells = forAllSystems (
        pkgs:
        let
          # Everything in here is built *for* Windows, *on* the build system.
          # UCRT rather than msvcrt: build-freerdp.sh links MSYS2's ucrt64
          # OpenSSL.
          pkgsCross = pkgs.pkgsCross.ucrt64;
          prefix = pkgsCross.stdenv.cc.targetPrefix;

          mingw-env = mkMingwEnv pkgs;
        in
        {
          default = pkgsCross.mkShell {
            # Tools that run on the build platform. Taking them from `pkgs`
            # rather than `pkgsCross` keeps them native.
            nativeBuildInputs = [
              mingw-env
              pkgs.cmake
              pkgs.ninja
              pkgs.pkg-config
              pkgs.file
              pkgs.git

              # build-freerdp.sh fetches the SDL3/SDL3_ttf mingw tarballs and
              # the MSYS2 OpenSSL package itself.
              pkgs.curl
              pkgs.cacert
              pkgs.gnutar
              pkgs.gzip
              pkgs.zstd
            ]
            # wine only exists for x86 hosts.
            ++ pkgs.lib.optional pkgs.stdenv.hostPlatform.isx86_64 pkgs.wine64;

            shellHook = ''
              echo "cross toolchain: $(${prefix}cc --version | head -n1)"
              echo "build with:      ./build-freerdp.sh"
            '';
          };

          # Windows on ARM, with llvm-mingw; outputs land in build/aarch64.
          arm64 = pkgs.mkShell {
            nativeBuildInputs = [
              (mkLlvmMingw pkgs)
              mingw-env
              pkgs.cmake
              pkgs.ninja
              pkgs.pkg-config
              pkgs.file
              pkgs.git
              pkgs.curl
              pkgs.cacert
              pkgs.gnutar
              pkgs.zstd
              pkgs.unzip
            ];

            TARGET_ARCH = "aarch64";

            shellHook = ''
              echo "cross toolchain: $(aarch64-w64-mingw32-gcc --version | head -n1)"
              echo "build with:      ./build-freerdp.sh"
            '';
          };
        }
      );
    };
}
