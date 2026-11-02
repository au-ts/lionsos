# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

FROM debian:bookworm-slim@sha256:abd67ffcfa541b485a3dff59865ab629aa048a6c613e639d36e7456b0b229241

ARG BUILDROOT_VERSION=2025.02.16
ARG BUILDROOT_SHA256=15305e3d366eeaf4a5ecaf2ed42f685fd6af7fe5dbf1f62e1de5f46ee83225e2

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        bc bison build-essential ca-certificates cpio curl file flex git \
        libncurses-dev libssl-dev patch perl python3 rsync unzip util-linux wget xz-utils \
    && rm -rf /var/lib/apt/lists/*

RUN curl -fL "https://buildroot.org/downloads/buildroot-${BUILDROOT_VERSION}.tar.xz" \
        -o /tmp/buildroot.tar.xz \
    && echo "${BUILDROOT_SHA256}  /tmp/buildroot.tar.xz" | sha256sum -c - \
    && mkdir /buildroot \
    && tar -xf /tmp/buildroot.tar.xz --strip-components=1 -C /buildroot \
    && rm /tmp/buildroot.tar.xz

COPY Makefile Dockerfile .dockerignore build.sh buildroot.config linux.config busybox.config post-build.sh /config/
COPY rootfs-overlay /config/rootfs-overlay

ENV BUILDROOT_VERSION=${BUILDROOT_VERSION}
ENV BUILDROOT_SHA256=${BUILDROOT_SHA256}
ENV FORCE_UNSAFE_CONFIGURE=1
ENV SOURCE_DATE_EPOCH=1767225600

ENTRYPOINT ["/bin/sh", "/config/build.sh"]
