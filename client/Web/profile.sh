# SPDX-License-Identifier: Apache-2.0
# Sourced from both builds at the repository root.
options=(-DWITH_RDPECAM_WEB=ON)
for ch in channels/*/ChannelOptions.cmake; do
    ch=${ch%/*}
    ch=${ch#*/}
    case "$ch" in
        drdynvc|disp|rdpgfx|rdpsnd|audin|rdpecam|location|cliprdr) options+=("-DCHANNEL_${ch^^}=ON" "-DCHANNEL_${ch^^}_CLIENT=ON");;
        *) options+=("-DCHANNEL_${ch^^}=OFF");;
    esac
done
for opt in SERVER SHADOW PROXY SAMPLE PLATFORM_SERVER CLIENT_SDL X11 WAYLAND ALSA PULSE OSS CUPS \
    PCSC KRB5 FUSE LIBSYSTEMD FFMPEG SWSCALE DSP_FFMPEG OPENH264 WEBVIEW MANPAGES TIMEZONE_ICU \
    LIBRESSL OPUS URIPARSER RDPEUDP_SERVER VERBOSE_WINPR_ASSERT; do
    options+=("-DWITH_$opt=OFF")
done
