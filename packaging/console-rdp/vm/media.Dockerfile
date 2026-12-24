# SPDX-License-Identifier: Apache-2.0
# No source, packages or credentials are copied into this image. The media
# tests run later with a read-only checkout and an isolated loopback network.
FROM docker.io/library/archlinux:base
ARG SYSTEM
RUN set -eu; \
    case "$SYSTEM" in \
      arch) sync=-Syu ;; \
      omarchy) echo 'Server = https://stable-mirror.omarchy.org/$repo/os/$arch' > /etc/pacman.d/mirrorlist; sync=-Syuu ;; \
      *) exit 2 ;; \
    esac; \
    pacman "$sync" --noconfirm --needed \
      base-devel cmake ninja python iproute2 xorg-server-xvfb xorg-xauth \
      openssl icu cjson json-c jansson uriparser libx11 libxext libxinerama libxtst \
      libxfixes libxdamage libxkbfile libxv libxcursor libxrandr libxcb fuse3 \
      libpulse pulseaudio pipewire pipewire-audio wireplumber \
      gstreamer gst-plugins-base gst-plugin-pipewire ffmpeg opus aom libjpeg-turbo \
      libpng zlib libxml2 util-linux-libs libxkbcommon; \
    useradd -m media; \
    install -d -m 1777 /tmp/.X11-unix
USER media
WORKDIR /src
