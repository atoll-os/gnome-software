#!/bin/sh
#
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2020 Christian Hergert <christian@hergert.me>
# Reference: https://gitlab.gnome.org/GNOME/gnome-builder/-/blob/main/build-aux/flatpak/fusermount-wrapper.sh?ref_type=heads

if [ -z "$_FUSE_COMMFD" ]; then
    FD_ARGS=
else
    FD_ARGS="--env=_FUSE_COMMFD=${_FUSE_COMMFD} --forward-fd=${_FUSE_COMMFD}"
fi

# fusermount runs through a relay on the host, which gives it a socket made
# there: AppArmor on Ubuntu refuses it the socket of libfuse, made in the
# sandbox. The relay is in the files of this app, as the host sees them. An
# update of the Flatpak removes them once it is deployed; the relay of the
# update, through the active link next to them, does the same.
APP_PATH=$(sed -n 's/^app-path=//p' /.flatpak-info)
RELAY=$APP_PATH/libexec/gnome-software-fusermount-relay
if [ ! -x "$RELAY" ]; then
    RELAY=$(dirname "$(dirname "$APP_PATH")")/active/files/libexec/gnome-software-fusermount-relay
fi

# Only forward descriptors libfuse leaves open: flatpak-spawn would take a
# closed one for its own signal descriptor and lose it.
#
# Some distributions only ship fusermount3, which takes the same arguments.
# Finding it through the relay also tells whether the host can run the relay
# at all; when it can't, fusermount gets the socket of the sandbox, as it did
# before the relay.
for FUSERMOUNT in fusermount3 fusermount; do
    if flatpak-spawn --host "$RELAY" $FUSERMOUNT --version >/dev/null 2>&1; then
        exec flatpak-spawn --host --forward-fd=1 --forward-fd=2 $FD_ARGS "$RELAY" $FUSERMOUNT "$@"
    fi
done

if flatpak-spawn --host fusermount3 --version >/dev/null 2>&1; then
    FUSERMOUNT=fusermount3
else
    FUSERMOUNT=fusermount
fi
exec flatpak-spawn --host --forward-fd=1 --forward-fd=2 $FD_ARGS $FUSERMOUNT "$@"
