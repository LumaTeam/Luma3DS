#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
root="$PWD"
version=3.6.8
archive="mbedtls-$version.tar.bz2"
digest=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
dir="$root/build/mbedtls"
mkdir -p "$dir"
cd "$dir"
if [ ! -f "$archive" ]; then
    curl -fsSL --retry 2 "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$version/$archive" -o "$archive.part"
    printf '%s  %s\n' "$digest" "$archive.part" | sha256sum -c -
    mv "$archive.part" "$archive"
fi
printf '%s  %s\n' "$digest" "$archive" | sha256sum -c -
if [ ! -d "mbedtls-$version/include" ]; then
    tar -xf "$archive"
fi
cmake -S "mbedtls-$version" -B arm \
    -DCMAKE_SYSTEM_NAME=Generic \
    -DCMAKE_C_COMPILER="$DEVKITARM/bin/arm-none-eabi-gcc" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_BUILD_TYPE=MinSizeRel -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF \
    -DMBEDTLS_CONFIG_FILE="$root/include/ftp_mbedtls_config.h" \
    -DCMAKE_C_FLAGS="-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -mword-relocations -ffunction-sections -fdata-sections"
cmake --build arm --parallel 4
touch .built
