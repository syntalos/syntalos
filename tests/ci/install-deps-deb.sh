#!/bin/sh
set -e
set -x

export DEBIAN_FRONTEND=noninteractive

# update caches
apt-get update -qq

# install build essentials
apt-get install -yq \
    eatmydata curl build-essential gdb gcc g++

. /etc/os-release
if [ "$ID" = "ubuntu" ]; then
    extra_deps="libqtermwidget6-2-dev"
else
    extra_deps="libqtermwidget-dev"
fi;

# install build dependencies
eatmydata apt-get install -yq --no-install-recommends \
    git ca-certificates \
    python3-pip \
    cmake \
    gettext \
    cppzmq-dev \
    libaravis-dev \
    libavcodec-dev \
    libavformat-dev \
    libavutil-dev \
    libblake3-dev \
    libcamera-dev \
    libegl-dev \
    libeigen3-dev \
    libglib2.0-dev \
    libgstreamer1.0-dev \
    libgstreamer-plugins-base1.0-dev \
    libiir-dev \
    libkf6archive-dev \
    libkf6texteditor-dev \
    libkf6xmlgui-dev \
    libopencv-dev \
    libpipewire-0.3-dev \
    libqt6opengl6-dev \
    libiceoryx-introspection-dev \
    libqt6svg6-dev \
    libswscale-dev \
    libtomlplusplus-dev \
    libusb-1.0-0-dev \
    libv4l-dev \
    libxml2-dev \
    libxxhash-dev \
    libzstd-dev \
    libsystemd-dev \
    systemd-dev \
    meson \
    ninja-build \
    ocl-icd-opencl-dev \
    pybind11-dev \
    pybind11-stubgen \
    python3-dev \
    python3-numpy \
    python3-pdoc \
    qt6-base-dev \
    qt6-serialport-dev \
    qt6-multimedia-dev \
    qt6-webchannel-dev \
    qt6-webengine-dev \
    qt6-websockets-dev \
    udev \
    uuid-dev \
    wayland-protocols \
    $extra_deps

# test dependencies
eatmydata apt-get install -yq --no-install-recommends \
    xvfb \
    xauth \
    breeze-icon-theme \
    dbus-daemon \
    python3-zstandard \
    python3-edlio \
    python3-opencv \
    python3-pyqt6 \
    python3-scipy \
    python3-virtualenv \
    python3-zarr \
    python3-zmq \
    rtkit

# requirements to build iceoryx2 from source
# (iceoryx2 needs a newer Rust toolchain than Debian stable provides,
#  so we fetch it from backports there)
if [ "$ID" = "debian" ] && [ "$VERSION_CODENAME" = "trixie" ]; then
    echo "deb http://deb.debian.org/debian trixie-backports main" \
        > /etc/apt/sources.list.d/backports.list
    apt-get update -qq
    eatmydata apt-get install -yq --no-install-recommends \
        -t trixie-backports \
        rustc cargo
else
    eatmydata apt-get install -yq --no-install-recommends \
        cargo
fi
