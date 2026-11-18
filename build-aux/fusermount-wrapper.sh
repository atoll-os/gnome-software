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
# The build of FlatPark is installed under /app/extra/gnome-software-next
# instead of /app: SUBDIR is that part below /app, empty for this Flatpak.
SUBDIR=$(dirname "$(dirname "$(readlink -f "$0")")")
SUBDIR=${SUBDIR#/app}
APP_PATH=$(sed -n 's/^app-path=//p' /.flatpak-info)
RELAY=$APP_PATH$SUBDIR/libexec/gnome-software-fusermount-relay
if [ ! -x "$RELAY" ]; then
    RELAY=$(dirname "$(dirname "$APP_PATH")")/active/files$SUBDIR/libexec/gnome-software-fusermount-relay
fi

# Some distributions only ship fusermount3, which takes the same arguments
if flatpak-spawn --host fusermount3 --version >/dev/null 2>&1; then
    FUSERMOUNT=fusermount3
else
    FUSERMOUNT=fusermount
fi

# Only forward descriptors libfuse leaves open: flatpak-spawn would take a
# closed one for its own signal descriptor and lose it.
#
# When the host can't run the relay, fusermount gets the socket of the
# sandbox, as it did before the relay.
if flatpak-spawn --host "$RELAY" $FUSERMOUNT --version >/dev/null 2>&1; then
    exec flatpak-spawn --host --forward-fd=1 --forward-fd=2 $FD_ARGS "$RELAY" $FUSERMOUNT "$@"
fi
exec flatpak-spawn --host --forward-fd=1 --forward-fd=2 $FD_ARGS $FUSERMOUNT "$@"
