#!/bin/bash
# usage: mirror-pages.sh URL OUT apt|flatpak
# Copies a part of the project's GitLab Pages site at URL into OUT. A Pages
# deployment replaces the whole site, so the job that publishes the apt
# repository keeps the Flatpak repository as it is published, and the other
# way round. A part that is not published yet is skipped.
#
# apt: debian/ and the files to set up the apt and dnf repositories.
# flatpak: flatpak/, the ostree repository with its history and static
# deltas, as signed when it was published, and the files to add it.
set -eu
URL=${1%/}; OUT=$2; PART=$3

fetch () {
	mkdir -p "$(dirname "$OUT/$1")"
	curl -fsSL -o "$OUT/$1" "$URL/$1"
}

case $PART in
apt)
	if ! curl -fsL -o /dev/null "$URL/debian/Release"; then
		echo "no apt repository at $URL, skipping"
		exit 0
	fi
	for f in gnome-software-next.sources gnome-software-next.pref \
		 gnome-software-next.asc gnome-software-next.repo \
		 debian/Packages debian/Packages.gz debian/Packages.xz \
		 debian/Release debian/InRelease debian/Release.gpg; do
		fetch "$f"
	done
	sed -n 's|^Filename: \./||p' "$OUT/debian/Packages" | while read -r deb; do
		fetch "debian/$deb"
	done
	;;
flatpak)
	if ! curl -fsL -o /dev/null "$URL/flatpak/repo/config"; then
		echo "no Flatpak repository at $URL, skipping"
		exit 0
	fi
	repo=$OUT/flatpak/repo
	mkdir -p "$OUT/flatpak"
	ostree --repo="$repo" init --mode=archive-z2
	ostree --repo="$repo" remote add --no-gpg-verify published "$URL/flatpak/repo/"
	ostree --repo="$repo" pull --mirror --depth=-1 published
	ostree --repo="$repo" remote delete published
	# with the title and default branch of the published repository
	for f in repo/config org.gnome.Software.flatpakref org.gnome.Software.flatpakrepo \
		 gnome-software-next-flatpak.asc; do
		fetch "flatpak/$f"
	done
	;;
*)
	echo "unknown part $PART" >&2
	exit 1
	;;
esac
