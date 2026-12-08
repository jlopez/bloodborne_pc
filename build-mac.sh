#!/usr/bin/env bash
# macOS on Apple Silicon: the loader, the HLE runtime and the GPU library (gpu/) as one x86-64
# binary run by Rosetta 2, drawing through the KosmicKrisp Vulkan driver (Vulkan on Metal).
#   ./build-mac.sh --deps     downloads (checksums below) and builds the x86-64 dependencies
#                             into out/mac/deps/x86_64 (needs Homebrew's glslang and nasm)
#   ./build-mac.sh            builds out/mac/bb-probe with the GPU library
#   ./build-mac.sh --cpu-only builds the stage-1 variant without the GPU library
#                             (src/mac_gpu_stub.c), for --cpu-only runs
# Run: ROSETTA_ADVERTISE_AVX=1 out/mac/bb-probe out/mac/img-native/boot-linked.bin ...
# Homebrew here is arm64: its libraries cannot be linked into an x86-64 binary, so every library
# is built here for x86-64 and /opt/homebrew is kept out of CMake's and pkg-config's searches.
# The Vulkan loader and driver (libvulkan.dylib, libvulkan_kosmickrisp.dylib and its
# kosmickrisp_mesa_icd.json, x86-64, from shadPS4's macOS release) go in out/mac/vulkan; they are
# linked next to the executable, where vk_platform.cpp points the loader (VK_DRIVER_FILES).
set -euo pipefail
cd -- "$(dirname -- "$0")"
[[ $(uname -s) == Darwin ]] || { echo 'build-mac.sh is for macOS; use build.sh.' >&2; exit 1; }
mode=gpu
case ${1:-} in
    --cpu-only) mode=cpu ;;
    --deps) mode=deps ;;
    '') ;;
    *) echo "Usage: $0 [--cpu-only | --deps]" >&2; exit 1 ;;
esac
root=$PWD
deps=$root/out/mac/deps/x86_64
target=15.0
cc=(clang -arch x86_64 -mmacosx-version-min=$target)

# x86-64 dependencies, each from its upstream release, into its own directory under
# out/mac/deps/src. SHA-256 of the files as downloaded: Boost's matches boost.org's published
# one, FFmpeg's tarball is also checked against its release signature when gpg is available; the
# GitHub archives have no published checksums.
build_deps() {
    local src=$root/out/mac/deps/src build=$root/out/mac/deps/build
    mkdir -p "$src" "$build" "$deps"
    fetch() { # name file url sha256 [archive members to extract]
        local dir=$src/$1 file=$2 url=$3 sum=$4; shift 4
        if [[ ! -f $dir/$file ]]; then
            mkdir -p "$dir" && curl -fsSL -o "$dir/$file.part" "$url" && mv "$dir/$file.part" "$dir/$file"
        fi
        [[ $(shasum -a 256 "$dir/$file" | cut -d' ' -f1) == "$sum" ]] || { echo "Checksum mismatch: $dir/$file" >&2; exit 1; }
        [[ -d $dir/${file%%.tar*} || -d $dir/${file%.zip} ]] || case $file in
            *.zip) (cd "$dir" && unzip -q "$file") ;;
            *) tar -xf "$dir/$file" -C "$dir" "$@" ;;
        esac
    }
    local cmake_common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64
        -DCMAKE_OSX_DEPLOYMENT_TARGET=$target -DCMAKE_INSTALL_PREFIX="$deps" -DCMAKE_PREFIX_PATH="$deps"
        -DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew -DCMAKE_SYSTEM_IGNORE_PREFIX_PATH=/opt/homebrew
        -DCMAKE_FIND_FRAMEWORK=NEVER -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
    cmake_dep() { # name source-dir [cmake options]
        local name=$1 dir=$2; shift 2
        [[ -f $build/$name.done ]] && return
        echo "Building $name"
        { cmake -S "$dir" -B "$build/$name" "${cmake_common[@]}" "$@" && cmake --build "$build/$name" &&
          cmake --install "$build/$name"; } > "$build/$name.log" 2>&1 ||
            { tail -20 "$build/$name.log" >&2; echo "$name failed (log: $build/$name.log)" >&2; exit 1; }
        touch "$build/$name.done"
    }
    # SDL3. With CMAKE_FIND_FRAMEWORK=NEVER it compiles the controller code but leaves the
    # GameController and CoreHaptics frameworks out of sdl3.pc, and bb-probe fails to link.
    if [[ ! -f $deps/lib/libSDL3.a ]]; then
        fetch sdl3 SDL3-3.4.18.tar.gz https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz \
            9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
        cmake_dep sdl3 "$src/sdl3/SDL3-3.4.18" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
            -DCMAKE_FIND_FRAMEWORK=FIRST   # SDL finds GameController and CoreHaptics with find_library
    fi
    fetch vulkan-headers Vulkan-Headers-vulkan-sdk-1.4.363.0.tar.gz \
        https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz \
        4a078be12bef21cfebc09d878b77a63cff9d68f899254a0b00d0e37ef73e7f7e
    fetch fmt fmt-12.2.1.zip https://github.com/fmtlib/fmt/releases/download/12.2.1/fmt-12.2.1.zip \
        870a49acec5bcdab236aeea834ebd7f0b8548a7d8cea33c996b6873a37f2d50c
    fetch robin-map robin-map-1.4.1.tar.gz https://github.com/Tessil/robin-map/archive/refs/tags/v1.4.1.tar.gz \
        0e3f53a377fdcdc5f9fed7a4c0d4f99e82bbb64175233bd13427fef9a771f4a1
    fetch vma VulkanMemoryAllocator-3.5.0.tar.gz \
        https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.5.0.tar.gz \
        c5f3db848fca9cb9726b41f256cc3007773321fa92a86d1e0902e66474e8a9e3
    fetch xxhash xxHash-0.8.4.tar.gz https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.4.tar.gz \
        5738270935e7c3d38a79b3adf7c9692566ce7895a25f67de43ad52ab504acd32
    fetch zydis zydis-4.1.1.tar.gz https://github.com/zyantific/zydis/archive/refs/tags/v4.1.1.tar.gz \
        45c6d4d499a1cc80780f7834747c637509777c01dca1e98c5e7c0bfaccdb1514
    fetch zycore zycore-c-1.5.1.tar.gz https://github.com/zyantific/zycore-c/archive/refs/tags/v1.5.1.tar.gz \
        292ec0b30a68a6be416119756238efb5ab34122de80cca884e269e28f6fc126b
    fetch ffmpeg ffmpeg-8.1.4.tar.xz https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz \
        8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
    fetch boost boost_1_90_0.tar.bz2 https://archives.boost.io/release/1.90.0/source/boost_1_90_0.tar.bz2 \
        49551aff3b22cbc5c5a9ed3dbc92f0e23ea50a0f7325b0d198b705e8ee3fc305 boost_1_90_0/boost boost_1_90_0/LICENSE_1_0.txt
    cmake_dep vulkan-headers "$src/vulkan-headers/Vulkan-Headers-vulkan-sdk-1.4.363.0"
    cmake_dep fmt "$src/fmt/fmt-12.2.1" -DFMT_TEST=OFF -DFMT_DOC=OFF
    cmake_dep robin-map "$src/robin-map/robin-map-1.4.1"
    cmake_dep vma "$src/vma/VulkanMemoryAllocator-3.5.0"
    cmake_dep xxhash "$src/xxhash/xxHash-0.8.4/build/cmake" -DXXHASH_BUILD_XXHSUM=OFF
    # Zydis with its Zycore from the zycore-c release (the Zydis archive has no submodules).
    # Zycore is also installed on its own: built as Zydis's subdirectory it is left out of the
    # install, and Zydis's package file (find_dependency(Zycore)) then fails in the GPU build.
    cmake_dep zycore "$src/zycore/zycore-c-1.5.1" -DZYCORE_BUILD_SHARED_LIB=OFF -DZYCORE_BUILD_EXAMPLES=OFF \
        -DZYCORE_BUILD_TESTS=OFF
    cmake_dep zydis "$src/zydis/zydis-4.1.1" -DZYDIS_BUILD_SHARED_LIB=OFF -DZYDIS_BUILD_EXAMPLES=OFF \
        -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_DOXYGEN=OFF -DZYAN_ZYCORE_PATH="$src/zycore/zycore-c-1.5.1"
    # Boost: headers only (container, intrusive, icl, pool, asio).
    [[ -d $deps/include/boost ]] || cp -R "$src/boost/boost_1_90_0/boost" "$deps/include/"
    # FFmpeg: what the AvPlayer needs for the game's movies (MP4: H.264 video, AAC audio).
    if [[ ! -f $build/ffmpeg.done ]]; then
        echo "Building FFmpeg"
        command -v nasm >/dev/null || { echo 'Need nasm (brew install nasm) for FFmpeg x86 assembly.' >&2; exit 1; }
        mkdir -p "$build/ffmpeg"
        { (cd "$build/ffmpeg" && "$src/ffmpeg/ffmpeg-8.1.4/configure" --prefix="$deps" --arch=x86_64 \
            --target-os=darwin --cc="clang -arch x86_64" --cxx="clang++ -arch x86_64" \
            --extra-cflags="-mmacosx-version-min=$target" --extra-ldflags="-mmacosx-version-min=$target" \
            --x86asmexe="$(command -v nasm)" --pkg-config=false --enable-static --disable-shared --enable-pic \
            --disable-programs --disable-doc --disable-everything --disable-autodetect --disable-network \
            --disable-avdevice --disable-avfilter --enable-decoder=h264,aac,hevc --enable-parser=h264,aac,hevc \
            --enable-demuxer=mov --enable-protocol=file && make -j"$(sysctl -n hw.ncpu)" && make install); } \
            > "$build/ffmpeg.log" 2>&1 || { tail -20 "$build/ffmpeg.log" >&2; echo "FFmpeg failed" >&2; exit 1; }
        touch "$build/ffmpeg.done"
    fi
    echo "Dependencies in $deps"
}

if [[ $mode == deps ]]; then build_deps; exit 0; fi
[[ -f $deps/lib/libSDL3.a ]] || { echo "Need an x86-64 static SDL3 in $deps (./build-mac.sh --deps)." >&2; exit 1; }

if [[ $mode == cpu ]]; then
    read -r -a sdl <<< "$(PKG_CONFIG_LIBDIR=$deps/lib/pkgconfig PKG_CONFIG_PATH= pkg-config --static --cflags --libs sdl3)"
    [[ -f third_party/LibAtrac9/C/src/decoder.c ]] || git submodule update --init third_party/LibAtrac9
    mkdir -p out/mac/atrac9
    # Third-party decoders: compiled once, without this project's -Werror policy.
    atrac9=(third_party/LibAtrac9/C/src/*.c)
    if [[ ! -f out/mac/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer out/mac/libatrac9.a -name '*.c') ]]; then
        rm -f out/mac/atrac9/*.o
        for source in "${atrac9[@]}"; do "${cc[@]}" -std=c99 -O2 -g -w -c "$source" -o "out/mac/atrac9/$(basename "${source%.c}").o"; done
        rm -f out/mac/libatrac9.a && ar rcs out/mac/libatrac9.a out/mac/atrac9/*.o
    fi
    # PIE: dyld slides the image by at most 256 MiB above 0x100000000, below both guest ranges
    # (runtime_memory.c), so -no-pie (deprecated by ld) is not needed.
    "${cc[@]}" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc src/probe.c src/runtime*.c src/compat_mac.c \
        src/mac_gpu_stub.c out/mac/libatrac9.a "${sdl[@]}" -o out/mac/bb-probe
    echo "Built $PWD/out/mac/bb-probe (no GPU library, run with --cpu-only)"
    exit 0
fi

# The GPU library and the loader (gpu/CMakeLists.txt links bb-probe on macOS, as on Windows).
for f in libvulkan.dylib libvulkan_kosmickrisp.dylib kosmickrisp_mesa_icd.json; do
    [[ -f out/mac/vulkan/$f ]] || { echo "Need out/mac/vulkan/$f (x86-64 Vulkan loader and KosmicKrisp driver)." >&2; exit 1; }
done
for f in libfmt.a libZydis.a libxxhash.a libavcodec.a; do
    [[ -f $deps/lib/$f ]] || { echo "Need $deps/lib/$f: run ./build-mac.sh --deps first." >&2; exit 1; }
done
glslang=$(command -v glslang || command -v glslangValidator || true)
[[ -n $glslang ]] || { echo 'Need glslang (brew install glslang): host shaders are compiled at build time.' >&2; exit 1; }
for tool in cmake ninja pkg-config; do
    command -v $tool >/dev/null || { echo "Need $tool." >&2; exit 1; }
done
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
      ! -f gpu/third_party/xbyak/xbyak/xbyak.h || ! -f third_party/LibAtrac9/C/src/decoder.c ]]; then
    git submodule update --init
fi
for patch in gpu/patches/fsr-vulkan/*.patch; do
    if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
        git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
    fi
done
# Only the x86-64 prefix is searched: no arm64 Homebrew package can be found by mistake.
PKG_CONFIG_LIBDIR=$deps/lib/pkgconfig PKG_CONFIG_PATH='' cmake -S gpu -B out/mac/gpu -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBB_PGO=off -DBB_LTO="${BB_LTO:-OFF}" \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$target \
    -DCMAKE_PREFIX_PATH="$deps" -DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew \
    -DCMAKE_SYSTEM_IGNORE_PREFIX_PATH=/opt/homebrew -DCMAKE_FIND_FRAMEWORK=NEVER \
    -DPKG_CONFIG_EXECUTABLE="$(command -v pkg-config)" -DGLSLANG_COMPILER="$glslang" \
    -DBoost_INCLUDE_DIR="$deps/include" -DVulkan_INCLUDE_DIR="$deps/include" \
    -DVulkan_LIBRARY="$root/out/mac/vulkan/libvulkan.dylib" -Wno-dev >/dev/null
echo "GPU library and loader: LTO ${BB_LTO:-OFF}"
if ! ninja -C out/mac/gpu bb-probe > out/mac/gpu-build.log 2>&1; then
    grep -v '^\[' out/mac/gpu-build.log | tail -40 >&2
    echo 'Build failed (full log: out/mac/gpu-build.log)' >&2; exit 1
fi
cp out/mac/gpu/bb-probe out/mac/bb-probe
# The loader resolves @rpath/libvulkan.1.dylib next to the executable; the renderer points the
# Vulkan loader at the driver manifest there.
ln -sf vulkan/libvulkan.dylib out/mac/libvulkan.1.dylib
ln -sf vulkan/libvulkan.dylib out/mac/libvulkan.dylib
ln -sf vulkan/libvulkan_kosmickrisp.dylib out/mac/libvulkan_kosmickrisp.dylib
ln -sf vulkan/kosmickrisp_mesa_icd.json out/mac/kosmickrisp_mesa_icd.json
echo "Built $PWD/out/mac/bb-probe"
