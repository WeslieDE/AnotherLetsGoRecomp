#!/bin/bash
# The Linux counterpart of tools/build_deps_windows.sh: an LGPL-only FFmpeg with just what the game's movies and
# sound need (VP9 / VP8 / H.264 video, Vorbis / Opus / AAC audio in WebM or MP4, swscale, swresample), built into
# build/deps-linux. The AppImage (tools/build_appimage.sh) ships these instead of the distro's FFmpeg, which pulls in
# ~140 libraries. Skipped when its output exists (delete build/deps-linux to redo). Needs: clang, make, nasm.
# PORTABLE=1 (the release CI, .github/workflows/release.yml, on Ubuntu 22.04): SDL3, shaderc and the Vulkan headers
# from pinned sources too, so the AppImage needs no newer system than the one it was built on (glibc 2.35). Also
# needs then: cmake, ninja, git, python3.
set -euo pipefail
cd "$(dirname "$0")/.."
P=$PWD/build/deps-linux
S=$P/src
mkdir -p "$S"
JOBS=$(nproc)

fetch() {  # url sha256 file
    [ -f "$S/$3" ] || curl -fsSL -o "$S/$3.part" "$1" && { [ -f "$S/$3" ] || mv "$S/$3.part" "$S/$3"; }
    echo "$2  $S/$3" | sha256sum -c --quiet
}
unpack() { rm -rf "$S/$2" && mkdir -p "$S/$2" && tar -xf "$S/$1" -C "$S/$2" --strip-components 1; }

fetch https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz \
      8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e ffmpeg-9.0.2.tar.xz

if [ ! -f "$P/lib/libavcodec.so" ]; then
    unpack ffmpeg-9.0.2.tar.xz ffmpeg
    # $ORIGIN: the libraries find each other next to the exe (the AppImage's lib folder)
    (cd "$S/ffmpeg" && ./configure --prefix="$P" --cc=clang --cxx=clang++ --arch=x86_64 \
        --enable-shared --disable-static --enable-pic --extra-ldflags='-Wl,-rpath,$$ORIGIN' \
        --disable-autodetect --disable-programs --disable-doc --disable-network --disable-avdevice --disable-avfilter \
        --disable-everything \
        --enable-protocol=file --enable-demuxer=matroska,mov \
        --enable-decoder=vp9,vp8,vorbis,opus,h264,aac --enable-parser=vp9,vp8,vorbis,opus,h264,aac \
        && make -j"$JOBS" && make install)
fi
grep -q 'GPL version 3\|--enable-gpl' "$P/lib/pkgconfig/libavcodec.pc" && { echo "deps-linux: FFmpeg is not LGPL"; exit 1; }
for c in opus vorbis vp9 vp8 h264 aac; do
    C=$(echo "$c" | tr a-z A-Z)
    grep -q "^#define CONFIG_${C}_DECODER 1" "$S/ffmpeg/config_components.h" || { echo "deps-linux: FFmpeg built without the $c decoder"; exit 1; }
done
echo "deps-linux: $(ls "$P/lib"/*.so.* | xargs -n1 basename | tr '\n' ' ')"

[ "${PORTABLE:-0}" = 1 ] || exit 0
SDL=3.4.22 SHADERC=v2026.4 VKHDR=v1.4.363
fetch https://github.com/libsdl-org/SDL/releases/download/release-$SDL/SDL3-$SDL.tar.gz \
      60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427 SDL3-$SDL.tar.gz
if [ ! -f "$P/lib/libSDL3.so" ]; then  # (its window systems and sound servers: loaded at run time, as the distro's)
    unpack SDL3-$SDL.tar.gz sdl3
    cmake -S "$S/sdl3" -B "$S/sdl3/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$P" \
        -DCMAKE_INSTALL_LIBDIR=lib -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
        -DCMAKE_INSTALL_RPATH='$ORIGIN'
    cmake --build "$S/sdl3/build" && cmake --install "$S/sdl3/build"
fi
if [ ! -f "$P/include/vulkan/vulkan_core.h" ]; then  # (headers only: the loader is the system's libvulkan.so.1)
    rm -rf "$S/vkhdr" && git clone -q --depth 1 --branch $VKHDR https://github.com/KhronosGroup/Vulkan-Headers "$S/vkhdr"
    cmake -S "$S/vkhdr" -B "$S/vkhdr/build" -G Ninja -DCMAKE_INSTALL_PREFIX="$P" && cmake --install "$S/vkhdr/build"
fi
if [ ! -f "$P/lib/libshaderc_shared.so" ]; then  # (glslang and SPIRV-Tools built into it)
    rm -rf "$S/shaderc" && git clone -q --depth 1 --branch $SHADERC https://github.com/google/shaderc "$S/shaderc"
    (cd "$S/shaderc" && python3 utils/git-sync-deps)
    cmake -S "$S/shaderc" -B "$S/shaderc/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$P" \
        -DCMAKE_INSTALL_LIBDIR=lib -DSHADERC_SKIP_TESTS=ON -DSHADERC_SKIP_EXAMPLES=ON -DSHADERC_SKIP_COPYRIGHT_CHECK=ON \
        -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON -DENABLE_GLSLANG_BINARIES=OFF -DSKIP_GLSLANG_INSTALL=ON \
        -DSKIP_SPIRV_TOOLS_INSTALL=ON -DSPIRV_HEADERS_SKIP_INSTALL=ON
    cmake --build "$S/shaderc/build" --target shaderc_shared
    mkdir -p "$P/include" "$P/lib"
    cp -R "$S/shaderc/libshaderc/include/shaderc" "$P/include/"
    cp -P "$S/shaderc/build/libshaderc/"libshaderc_shared.so* "$P/lib/"
fi
echo "deps-linux (portable): SDL3 $SDL, shaderc $SHADERC, Vulkan headers $VKHDR"
