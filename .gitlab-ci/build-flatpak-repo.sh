#!/bin/bash
# usage: build-flatpak-repo.sh REPO [ARCH]
# Builds Software as a Flatpak from build-aux/org.gnome.Software.json into
# the ostree repository REPO, unsigned: publish-flatpak-repo.sh signs the
# build and adds it to the published repository. The GNOME runtime and SDK
# of the manifest are installed from Flathub when missing.
#
# FLATPAK_BUILDER is the command to run flatpak-builder (default
# flatpak-builder; `flatpak run org.flatpak.Builder` on a host without it),
# FLATPAK_BUILDER_STATE its state directory (default .flatpak-builder in the
# source tree), which keeps the downloads and the modules built before.
set -eu
REPO=$1
ARCH=${2:-$(flatpak --default-arch)}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
STATE=${FLATPAK_BUILDER_STATE:-$ROOT/.flatpak-builder}

flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
${FLATPAK_BUILDER:-flatpak-builder} --user --install-deps-from=flathub \
	--arch="$ARCH" --force-clean --disable-rofiles-fuse \
	--state-dir="$STATE" --default-branch=stable --repo="$REPO" \
	"$STATE/build-$ARCH" "$ROOT/build-aux/org.gnome.Software.json"
