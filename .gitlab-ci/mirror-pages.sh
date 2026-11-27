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

# Whether the summary of the ostree repository $1 verifies against its
# summary.sig with the public key in the file $2
summary_verifies () {
	local check status=0
	check=$(mktemp -d)
	ostree --repo="$check" init --mode=archive-z2
	ostree --repo="$check" remote add --set=gpg-verify-summary=true --set=gpg-verify=false \
		verify "file://$(realpath "$1")"
	ostree --repo="$check" remote gpg-import --stdin verify < "$2" > /dev/null
	ostree --repo="$check" remote refs verify > /dev/null || status=1
	rm -rf "$check"
	return $status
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
	key=$OUT/flatpak/gnome-software-next-flatpak.asc
	mkdir -p "$OUT/flatpak"
	fetch flatpak/gnome-software-next-flatpak.asc
	ostree --repo="$repo" init --mode=archive-z2
	ostree --repo="$repo" remote add --no-gpg-verify published "$URL/flatpak/repo/"
	# Pages serves its files with max-age=600, and clients fetch
	# summary.sig far more often than the summary, so for up to ten
	# minutes after a deployment the mirror can get the new summary with
	# the old signature. Publishing that pair left the update unseen by
	# every client and "BAD signature" for new ones (2026-11-26), so the
	# mirror is taken again until its summary verifies, and never kept
	# otherwise. MIRROR_VERIFY_SUMMARY=0 skips that for a job that signs a
	# new summary anyway.
	tries=${MIRROR_SUMMARY_TRIES:-13}
	until ostree --repo="$repo" pull --mirror --depth=-1 published &&
	      { [ "${MIRROR_VERIFY_SUMMARY:-1}" = 0 ] || summary_verifies "$repo" "$key"; }; do
		tries=$((tries - 1))
		if [ "$tries" -le 0 ]; then
			echo "the published Flatpak summary does not verify against its signature" >&2
			exit 1
		fi
		echo "the published Flatpak summary does not verify against its signature yet, mirroring again in 60 s"
		sleep 60
	done
	ostree --repo="$repo" remote delete published
	# with the title and default branch of the published repository
	for f in repo/config org.gnome.Software.flatpakref org.gnome.Software.flatpakrepo; do
		fetch "flatpak/$f"
	done
	;;
*)
	echo "unknown part $PART" >&2
	exit 1
	;;
esac
