#!/bin/bash
# The Linux release as an AppImage: build/dist/AnotherLetsGoRecomp-<version>-Linux-x86_64.AppImage
# and the same folder as AnotherLetsGoRecomp-<version>-Linux-x86_64.tar.xz (RecompLauncher plays both unpacked). The counterpart of `make dist`:
# the runtime (no game code), the frozen generator (make gen-helper), zig (tools/fetch_zig.sh) and gamelib-src/, so the
# start screen builds the game code on the player's machine (runtime/gamebuild.c). Data (game files, saves, settings,
# the built game code) go to $XDG_DATA_HOME/lasrecomp (~/.local/share/lasrecomp), the AppImage being read-only
# (runtime/paths.c). Bundled: the LGPL FFmpeg (tools/build_deps_linux.sh), SDL3, shaderc; not Vulkan (the system's
# loader and driver) or the C / C++ runtime.
# Needs first: tools/build_deps_linux.sh, make gen-helper, tools/fetch_zig.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^#define RT_APP_VERSION "\(.*\)".*/\1/p' runtime/paths.h)
B=build/linux-release
DEPS=$PWD/build/deps-linux
APPDIR=build/appimage/AnotherLetsGoRecomp.AppDir
APP=$APPDIR/usr/lib/AnotherLetsGoRecomp
OUT=build/dist/AnotherLetsGoRecomp-$VERSION-Linux-x86_64.AppImage
TAR=build/dist/AnotherLetsGoRecomp-$VERSION-Linux-x86_64.tar.xz

[ -f "$DEPS/lib/libavcodec.so" ] || { echo "tools/build_deps_linux.sh first (LGPL FFmpeg)"; exit 1; }
[ -x build/helper/lasgen/lasgen ] || { echo "make gen-helper first (the game code generator)"; exit 1; }
[ -x build/zig/zig ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }

make -j"$(nproc)" B=$B DEPS="$DEPS" EXE_NAME=AnotherLetsGoRecomp SHADERC=-lshaderc_shared $B/lasrecomp
! nm $B/lasrecomp | grep ' f_70' >/dev/null  # (no game code inside)

rm -rf build/appimage
mkdir -p "$APP/lib" "$APP/gamelib-src" "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/256x256/apps"
cp $B/lasrecomp "$APP/AnotherLetsGoRecomp"
cp -R build/helper/lasgen "$APP/"
cp -R build/zig "$APP/zig"
cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
   "$APP/gamelib-src/"
cp docs/icon/icon_1024.png "$APP/icon.png"
cp docs/launcher/background.png "$APP/launcher-background.png"  # (the start screen's art)
cp third_party/fonts/Baloo2/Baloo2-SemiBold.ttf "$APP/"
cp third_party/fonts/Baloo2/OFL.txt "$APP/Baloo2-OFL.txt"
cp LICENSE "$APP/LICENSE.txt"
cp LICENSE-LASRecomp "$APP/LICENSE-LASRecomp.txt"

# libraries: next to the exe in lib/ ($ORIGIN/lib), each finding the others ($ORIGIN). The LGPL FFmpeg, and every
# other library the exe loads (SDL3, shaderc and what they pull in) except the base system's: libc, libstdc++, the
# Vulkan loader. From $DEPS when built there (PORTABLE=1 tools/build_deps_linux.sh: the release CI), else the system's.
cp -P "$DEPS"/lib/lib{avcodec,avformat,avutil,swscale,swresample}.so.* "$APP/lib/"
BASE='^(libc|libm|libdl|libpthread|librt|libstdc\+\+|libgcc_s|libvulkan|ld-linux.*|linux-vdso)\.so'
LD_LIBRARY_PATH="$DEPS/lib" ldd $B/lasrecomp | awk '$3 ~ /^\// {print $1, $3}' | while read -r name path; do
    [[ $name =~ $BASE ]] || [ -e "$APP/lib/$name" ] || cp -L "$path" "$APP/lib/$name"
done
patchelf --set-rpath '$ORIGIN/lib' "$APP/AnotherLetsGoRecomp"
for f in "$APP"/lib/*.so*; do [ -L "$f" ] || patchelf --set-rpath '$ORIGIN' "$f"; done
missing=$(ldd "$APP/AnotherLetsGoRecomp" | grep 'not found' || true)
[ -z "$missing" ] || { echo "missing libraries: $missing"; exit 1; }
ldd "$APP/AnotherLetsGoRecomp" | awk '$3 ~ /^\// && $3 !~ /AnotherLetsGoRecomp\/lib\// {print $1}' | grep -vE "$BASE" && \
    { echo "a system library besides libc / libstdc++ / Vulkan would be loaded"; exit 1; }
echo "bundled: $(ls "$APP/lib" | tr '\n' ' ')"
echo "needs glibc $(objdump -T "$APP/AnotherLetsGoRecomp" "$APP"/lib/*.so* 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"

cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
exec "$HERE/usr/lib/AnotherLetsGoRecomp/AnotherLetsGoRecomp" "$@"
EOF
chmod +x "$APPDIR/AppRun"
cat > "$APPDIR/usr/share/applications/tk.weslie.AnotherLetsGoRecomp.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=AnotherLetsGoRecomp
Comment=Native port of Pokémon: Let's Go, Eevee! / Pikachu! (bring your own game files)
Exec=AnotherLetsGoRecomp
Icon=AnotherLetsGoRecomp
Categories=Game;
Terminal=false
X-AppImage-Version=$VERSION
EOF
cp "$APPDIR/usr/share/applications/tk.weslie.AnotherLetsGoRecomp.desktop" "$APPDIR/"
magick docs/icon/icon_1024.png -resize 256x256 "$APPDIR/usr/share/icons/hicolor/256x256/apps/AnotherLetsGoRecomp.png" 2>/dev/null \
    || cp docs/icon/icon_1024.png "$APPDIR/usr/share/icons/hicolor/256x256/apps/AnotherLetsGoRecomp.png"
cp "$APPDIR/usr/share/icons/hicolor/256x256/apps/AnotherLetsGoRecomp.png" "$APPDIR/AnotherLetsGoRecomp.png"
ln -sf AnotherLetsGoRecomp.png "$APPDIR/.DirIcon"
cp recomplauncher.json "$APPDIR/"  # (RecompLauncher reads /recomplauncher.json from the AppImage)

AIT=build/appimagetool-x86_64.AppImage
[ -x $AIT ] || { curl -fsSL -o $AIT.part \
    https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage && \
    mv $AIT.part $AIT && chmod +x $AIT; }
mkdir -p build/dist
rm -f "$OUT" "$TAR"
APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 $AIT --no-appstream "$APPDIR" "$OUT"
tar -C "$APPDIR" -cJf "$TAR" .  # (the same folder: AppRun at the top)
echo "$OUT ($(du -h "$OUT" | cut -f1))"
echo "$TAR ($(du -h "$TAR" | cut -f1))"
