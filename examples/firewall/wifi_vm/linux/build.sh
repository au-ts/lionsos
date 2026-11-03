#!/bin/sh
# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

set -eu

build_dir=/work/buildroot
linux_version=6.12.103
linux_sha256=f143aaade8877ba5616e788b4482576db28481bcf557ef537f4fcc3938fc3176
jobs=${JOBS:-$(nproc)}

mkdir -p /work /output/dl
exec 9>/work/build.lock
flock 9

buildroot() {
    make -C /buildroot O="$build_dir" BR2_EXTERNAL=/config/br2-external -j"$jobs" "$@"
}

# Buildroot needs a clean build when its toolchain or configuration changes.
cache_key=$(
    {
        printf '%s\n' "${BUILDROOT_VERSION}" "${BUILDROOT_SHA256}" "${SOURCE_DATE_EPOCH}" "$(uname -m)"
        LC_ALL=C dpkg-query -W
        sha256sum /config/Dockerfile /config/buildroot.config \
            /config/linux.config /config/busybox.config
        find /config/br2-external -name Config.in -type f -print0 | sort -z | xargs -0 sha256sum
    } | sha256sum | cut -d ' ' -f1
)
if [ "${REBUILD:-0}" = 1 ] || [ "$cache_key" != "$(cat "$build_dir/.cache-key" 2>/dev/null)" ]; then
    rm -rf "$build_dir"
    mkdir -p "$build_dir"
    cp /config/buildroot.config "$build_dir/.config"
    buildroot olddefconfig
    echo "$cache_key" > "$build_dir/.cache-key"
fi

buildroot linux-source
echo "$linux_sha256  /output/dl/linux/linux-$linux_version.tar.xz" | sha256sum -c -
# Buildroot does not track changes to local package sources.
buildroot ap-control-agent-dirclean
# Reassemble the rootfs so deleted overlay files disappear on incremental builds.
rm -rf "$build_dir/target"
buildroot

images=$(mktemp -d /output/.images.XXXXXX)
trap 'rm -rf "$images"' EXIT
cp "$build_dir/images/Image" "$build_dir/images/rootfs.cpio" "$images/"
rm -rf /output/images
mv "$images" /output/images
