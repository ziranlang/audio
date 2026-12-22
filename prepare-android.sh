#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."

# Builds the pinned Ogg, Opus, Vorbis and libsamplerate static libraries
# for the Android ABIs into the
# Android dependency root, whose pkg-config metadata android/packages.sh
# resolves for links. The versions match the workstation packages the native
# audio service links, so decoding behaves the same on both platforms.
root=$PWD
cache=$root/build/dependencies/android-audio
deps=${ZIRAN_ANDROID_DEPS:-$root/build/android-deps}
case "$deps" in /*) ;; *) deps=$root/$deps ;; esac
sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}
ndk=${ANDROID_NDK_HOME:-$(ls -d "$sdk"/ndk/* 2>/dev/null | sort -V | tail -1)}
toolchain=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
test -d "$toolchain" || { echo "Android NDK not found under $sdk/ndk" >&2; exit 1; }
# Clang records physical builtin-header paths in upstream debug information.
ndk=$(realpath "$ndk")
toolchain=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin

fetch() {
    name=$1
    url=$2
    digest=$3
    archive=$cache/$name
    mkdir -p "$cache"
    if [ ! -f "$archive" ]; then
        curl -fsSL -o "$archive.download" "$url"
        mv "$archive.download" "$archive"
    fi
    printf '%s  %s\n' "$digest" "$archive" | sha256sum -c -
}

unpack() {
    archive=$1
    source=$2
    if [ ! -f "$source/configure" ]; then
        mkdir -p "$source"
        case "$archive" in
            *.tar.xz) tar -xJf "$archive" --strip-components=1 -C "$source" ;;
            *) tar -xzf "$archive" --strip-components=1 -C "$source" ;;
        esac
    fi
}

fetch opus-1.5.2.tar.gz \
    https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz \
    65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
fetch libogg-1.3.5.tar.xz \
    https://downloads.xiph.org/releases/ogg/libogg-1.3.5.tar.xz \
    c4d91be36fc8e54deae7575241e03f4211eb102afb3fc0775fbbc1b740016705
fetch opusfile-0.12.tar.gz \
    https://downloads.xiph.org/releases/opus/opusfile-0.12.tar.gz \
    118d8601c12dd6a44f52423e68ca9083cc9f2bfe72da7a8c1acb22a80ae3550b
fetch libvorbis-1.3.7.tar.xz \
    https://downloads.xiph.org/releases/vorbis/libvorbis-1.3.7.tar.xz \
    b33cc4934322bcbf6efcbacf49e3ca01aadbea4114ec9589d1b1e9d20f72954b
fetch libsamplerate-0.2.2.tar.xz \
    https://github.com/libsndfile/libsamplerate/releases/download/0.2.2/libsamplerate-0.2.2.tar.xz \
    3258da280511d24b49d6b08615bbe824d0cacc9842b0e4caf11c52cf2b043893

for abi in ${ZIRAN_ANDROID_ABIS:-armeabi-v7a arm64-v8a}; do
    case "$abi" in
        armeabi-v7a) host=arm-linux-androideabi; cc=armv7a-linux-androideabi21-clang ;;
        arm64-v8a) host=aarch64-linux-android; cc=aarch64-linux-android21-clang ;;
        x86) host=i686-linux-android; cc=i686-linux-android21-clang ;;
        x86_64) host=x86_64-linux-android; cc=x86_64-linux-android21-clang ;;
        *) echo "unsupported Android ABI: $abi" >&2; exit 1 ;;
    esac
    prefix=$deps/$abi
    export PKG_CONFIG_LIBDIR=$prefix/lib/pkgconfig:$prefix/share/pkgconfig
    export PKG_CONFIG_SYSROOT_DIR=
    export PKG_CONFIG_PATH=
    PATH=$toolchain:$PATH
    # Let the APK link discard individual unused codec functions and tables.
    # Keep each upstream configure script's CFLAGS and key the cache on CC.
    # Map the checkout root to a stable prefix so __FILE__ strings and the
    # upstream -g debug paths stay identical across checkout locations.
    CC="$toolchain/$cc -ffunction-sections -fdata-sections -ffile-prefix-map=$root=. -ffile-prefix-map=$ndk=/ziran-android-ndk"
    AR=llvm-ar RANLIB=llvm-ranlib
    export CC AR RANLIB PATH

    build() {
        archive=$cache/$1
        source=$cache/$1-source
        tree=$cache/$abi/$1
        shift
        unpack "$archive" "$source"
        configuration=$(printf '%s\n' "$source" "$prefix" "$CC" "$@")
        if [ ! -f "$tree/config.status" ] || [ ! -f "$tree/.ziran-configure" ] ||
            [ "$(cat "$tree/.ziran-configure")" != "$configuration" ]; then
            rm -rf -- "$tree"
            mkdir -p "$tree"
            cd "$tree"
            "$source/configure" --host="$host" \
                --prefix="$prefix" --enable-static --disable-shared \
                --with-pic --quiet "$@"
            printf '%s\n' "$configuration" > .ziran-configure
        fi
        make -C "$tree" -j2
        make -C "$tree" install
        cd "$root"
    }

    build libogg-1.3.5.tar.xz --disable-doc
    build opus-1.5.2.tar.gz --disable-doc --disable-extra-programs
    build opusfile-0.12.tar.gz --disable-doc --disable-examples \
        --disable-http
    # Vorbis selects GCC-only -mno-ieee-fp for i686 Linux. Use its
    # portable compiler profile for NDK Clang, including configure probes.
    if [ "$abi" = x86 ]; then
        build libvorbis-1.3.7.tar.xz ac_cv_c_compiler_gnu=no CFLAGS=-O3
    else
        build libvorbis-1.3.7.tar.xz
    fi
    # Ship the 1.4 MB table of the best converter as 0.1 MB with the same values.
    unpack "$cache/libsamplerate-0.2.2.tar.xz" "$cache/libsamplerate-0.2.2.tar.xz-source"
    python3 "$root/modules/audio/pack-sinc-table.py" \
        "$cache/libsamplerate-0.2.2.tar.xz-source/src"
    # Buffered decoding uses best quality and streaming uses fast sinc.
    build libsamplerate-0.2.2.tar.xz --disable-fftw --disable-sinc-medium
    unset CC AR RANLIB
    unset PKG_CONFIG_LIBDIR PKG_CONFIG_SYSROOT_DIR PKG_CONFIG_PATH
done
echo "Android audio dependencies ready under $deps"
