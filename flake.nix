{
  description = "Lunaria — Run iOS/Android apps and games on your desktop (no system image)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.11";

    luna-ui = {
      url = "github:Berry-OS/luna-ui/372f2fcf6137237e69b7d84758fe5d72fecaed3b";
      flake = false;
    };
  };

  outputs =
    { self, nixpkgs, luna-ui, ... }:
    let
      inherit (nixpkgs) lib;
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];

      openH264 = builtins.fetchurl {
        url = "https://ciscobinary.openh264.org/libopenh264-2.5.1-linux64.7.so.bz2";
        sha256 = "sha256-guQ224YGQz4/gjx//zJpxDs7o/ElEKhR73sVa4CtGxE=";
      };
      platform31 = builtins.fetchurl {
        url = "https://dl.google.com/android/repository/platform-31_r01.zip";
        sha256 = "sha256-HWn+HX+XiNgv86N0+vT2zMnR03KqhKhrW8+1F1I7Cz8=";
      };
      buildTools = builtins.fetchurl {
        url = "https://dl.google.com/android/repository/build-tools_r34-linux.zip";
        sha256 = "sha256-6FjEtgBp0EMQUbIl04RBOxZD4SibAKSCWu00fyW9UQ8=";
      };

      forSystem =
        system:
        let
          pkgs = import nixpkgs { inherit system; };

          hostTarget =
            if pkgs.stdenv.hostPlatform.isAarch64 then
              "arm64-v8a"
            else if pkgs.stdenv.hostPlatform.isx86_64 then
              "x86_64"
            else
              throw "lunaria flake: unsupported platform ${system} (only x86_64-linux and aarch64-linux are wired up)";

          lunaria = pkgs.stdenv.mkDerivation (finalAttrs: {
            pname = "lunaria";
            version = "unstable";

            src = lib.cleanSourceWith {
              src = self;
              filter =
                path: type:
                let
                  rel = lib.removePrefix (toString self + "/") path;
                in
                !(
                  lib.hasPrefix "shots/" rel
                  || lib.hasSuffix ".apk" rel
                  || rel == "result"
                  || lib.hasPrefix "result-" rel
                  || lib.hasPrefix ".git/" rel
                );
            };

            nativeBuildInputs = with pkgs; [
              cmake
              pkg-config
              makeWrapper
              copyDesktopItems
              unzip
              bzip2
              python3
              llvmPackages.clang-unwrapped
              lld
            ];

            buildInputs = with pkgs; [
              glfw
              libX11
              libXrandr
              wayland
              libglvnd
              vulkan-headers
              openssl
              zlib
              sqlite
              alsa-lib
              libbsd
              libunwind
              libplist
              glib
              boost
            ];

            enableParallelBuilding = true;

            desktopItems = [
              (pkgs.makeDesktopItem {
                name = "lunaria";
                desktopName = "Lunaria";
                comment = "Run Android APK / iOS IPA apps on your desktop";
                exec = "lunaria %F";
                tryExec = "lunaria";
                terminal = false;
                categories = [
                  "Utility"
                  "Emulator"
                ];
                mimeTypes = [
                  "application/vnd.android.package-archive"
                  "application/xapk-package-archive"
                  "application/octet-stream"
                ];
                keywords = [
                  "android"
                  "ios"
                  "apk"
                  "ipa"
                  "emulator"
                ];
              })
            ];

            dontConfigure = true;

            hardeningDisable = [
              "fortify"
              "format"
            ];

            # Remove once the upstream Makefile fix lands (yui0/lunaria#19).
            postPatch = ''
              sed -i 's/: CPPFLAGS +=/: override CPPFLAGS +=/g' Makefile
            '';

            preBuild = ''
              rm -rf src/luna-ui
              mkdir -p src/luna-ui
              cp -r ${luna-ui}/. src/luna-ui/
              chmod -R +w src/luna-ui

              mkdir -p runtime syslib-arm64

              bunzip2 -c ${openH264} > runtime/libopenh264.so

              python3 scripts/install-framework.py ${platform31}

              unzip -p ${buildTools} '*/renderscript/lib/intermediates/arm64-v8a/libm.so' \
                > syslib-arm64/libm.so
              unzip -p ${buildTools} '*/renderscript/lib/intermediates/arm64-v8a/libc.so' \
                > syslib-arm64/libc-pure.so

              for f in syslib-arm64/libm.so syslib-arm64/libc-pure.so; do
                head -c 20 "$f" | od -An -tu1 -j18 -N1 | grep -q 183 \
                  || { echo "syslib: $f is not AArch64" >&2; exit 1; }
              done
            '';

            buildPhase = ''
              runHook preBuild

              jobs="''${NIX_BUILD_CORES:-2}"
              case "$jobs" in ""|0|*[!0-9]*) jobs=2 ;; esac
              if [ "$jobs" -gt 2 ]; then jobs=2; fi
              make -j"$jobs" ${hostTarget} \
                PREFIX="$out" \
                SYSLIB_GUEST= \
                IOS_METAL= \
                DYNARMIC_JOBS="$jobs"

              runHook postBuild
            '';

            installPhase = ''
              runHook preInstall

              libdir="$out/lib/lunaria"
              mkdir -p "$libdir/runtime" "$libdir/syslib-arm64" "$libdir/keymaps" \
                "$libdir/licenses" "$out/bin" \
                "$out/share/fonts/lunaria"

              install -Dm755 lunaria "$libdir/lunaria"
              cp -p runtime/*.so "$libdir/runtime/"
              cp -R runtime/framework-res "$libdir/runtime/"
              cp -p syslib-arm64/*.so "$libdir/syslib-arm64/" 2>/dev/null || true
              cp -p keymaps/*.conf "$libdir/keymaps/"
              cp -p lunaria.conf.sample "$libdir/" 2>/dev/null || true
              cp -p LICENSE "$libdir/"
              cp -p LICENSE.unicode "$libdir/licenses/unicode.txt" 2>/dev/null || true
              cp -p LICENSE.simplewebp "$libdir/licenses/simplewebp.txt" 2>/dev/null || true

              for so in "$libdir"/runtime/*.so; do
                ln -sfn "runtime/$(basename "$so")" "$libdir/$(basename "$so")"
              done

              cp -p ${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf \
                    ${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans-Bold.ttf \
                    ${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSansMono.ttf \
                    "$out/share/fonts/lunaria/"
              cp -p ${pkgs.noto-fonts-cjk-sans}/share/fonts/opentype/noto-cjk/NotoSansCJK-VF.otf.ttc \
                    "$out/share/fonts/lunaria/" 2>/dev/null || true
              cp -p ${luna-ui}/fonts/Inter-Regular.ttf \
                    ${luna-ui}/fonts/LunaSymbols-Solid.otf \
                    ${luna-ui}/fonts/LunaSymbols-Brands.otf \
                    "$out/share/fonts/lunaria/" 2>/dev/null || true

              makeWrapper "$libdir/lunaria" "$out/bin/lunaria" \
                --prefix LD_LIBRARY_PATH : "${lib.getLib pkgs.sqlite}/lib" \
                --set-default LUNA_FONT_REGULAR "$out/share/fonts/lunaria/DejaVuSans.ttf" \
                --set-default LUNA_FONT_MONO "$out/share/fonts/lunaria/DejaVuSansMono.ttf" \
                --set-default LUNA_FONT_CJK "$out/share/fonts/lunaria/NotoSansCJK-VF.otf.ttc" \
                --set-default LUNA_FONT_ICONS "$out/share/fonts/lunaria/LunaSymbols-Solid.otf" \
                --set-default LUNA_FONT_BRANDS "$out/share/fonts/lunaria/LunaSymbols-Brands.otf" \
                --set-default XDG_DATA_HOME "$out/share"

              runHook postInstall
            '';

            postFixup = ''
              if [ -f "$out/lib/lunaria/lunaria" ]; then
                patchelf --add-rpath '$ORIGIN/runtime:$ORIGIN/lib' \
                  "$out/lib/lunaria/lunaria" || true
              fi
            '';

            meta = with lib; {
              description = "Run iOS and Android apps on your desktop, without a system image";
              homepage = "https://github.com/yui0/lunaria";
              license = licenses.mpl20;
              mainProgram = "lunaria";
              platforms = [ "x86_64-linux" "aarch64-linux" ];
            };
          });
        in
        {
          inherit lunaria;
        };

      perSystem =
        system:
        let
          pkgs = import nixpkgs { inherit system; };
        in
        {
        packages = (forSystem system) // {
          default = (forSystem system).lunaria;
        };
        apps.default = {
          type = "app";
          program = "${(forSystem system).lunaria}/bin/lunaria";
        };
        devShells.default = pkgs.mkShell {
          inputsFrom = [ (forSystem system).lunaria ];
          shellHook = ''
            echo "Lunaria dev shell"
            echo "  make x86_64 -j\$(nproc)"
            echo "  ./lunaria <app.apk>"
          '';
        };
        formatter = pkgs.nixfmt;
        };
    in
    {
      packages = lib.genAttrs systems (s: (perSystem s).packages);
      apps = lib.genAttrs systems (s: (perSystem s).apps);
      devShells = lib.genAttrs systems (s: (perSystem s).devShells);
      formatter = lib.genAttrs systems (s: (perSystem s).formatter);
    };
}
