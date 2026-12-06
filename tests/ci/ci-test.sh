#!/bin/sh
set -e

#
# This script is supposed to run inside the Syntalos CI container
# on the CI system.
#

export LANG=C.UTF-8
set -x

cd build

# Only show the output of failed tests, but show all of it, so the cause is easy to find.
# Meson has no explicit "unlimited" for --max-lines, so we just use a very high value.
MESON_TEST_ARGS="--print-errorlogs --max-lines 1000000"

# We need a (fake) display, because GUI tests are enabled
if [ -z "$DISPLAY" ] && [ -z "$WAYLAND_DISPLAY" ]; then
    echo "Running headless with xvfb and dbus"
    xvfb-run -a -s "-screen 0 1400x900x24" \
            dbus-run-session -- \
            meson test $MESON_TEST_ARGS
else
    meson test $MESON_TEST_ARGS
fi
