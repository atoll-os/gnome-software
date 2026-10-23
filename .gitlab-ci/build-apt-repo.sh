#!/bin/bash
# usage: build-apt-repo.sh DEBDIR OUTDIR URL
# Makes the apt part of the project's GitLab Pages site at URL in OUTDIR,
# for the "apt repository" job to publish: a signed flat apt repository of
# the packages in DEBDIR (the "debian testing packages" job's _debs/) in
# OUTDIR/debian, and the COPR's repository file for Fedora.
#
# APT_SIGNING_KEY is the file with the armored secret key which signs the
# repository (a CI file variable; `gpg --armor --export-secret-keys`).
#
# Next to the repository it writes:
# - gnome-software-next.sources: the apt source, with the public key in it,
# - gnome-software-next.pref: an apt pin, so that the packages of this
#   repository are installed and kept even when Debian has a newer version,
# - gnome-software-next.asc: the public key alone,
# - gnome-software-next.repo: the COPR as a dnf repository, from contrib/,
#   which rpm-ostree needs on Silverblue.
# build-pages-index.sh writes the index.html that says how to use them.
set -eu
DEBDIR=$1; OUT=$2; URL=${3%/}
ROOT=$(cd "$(dirname "$0")/.." && pwd)

export GNUPGHOME=$(mktemp -d)
trap 'rm -rf "$GNUPGHOME"' EXIT
gpg --batch --quiet --import "$APT_SIGNING_KEY"
fpr=$(gpg --list-secret-keys --with-colons | awk -F: '/^fpr/ { print $10; exit }')

rm -rf "$OUT"
mkdir -p "$OUT/debian"
cp "$DEBDIR"/*.deb "$OUT/debian/"
cp "$ROOT/contrib/gnome-software-next.repo" "$OUT/"

cd "$OUT/debian"
apt-ftparchive packages . > Packages
gzip -9 -k Packages
xz -k Packages
version=$(ls gnome-software_*.deb | sed 's/^gnome-software_\(.*\)_[^_]*\.deb$/\1/')
apt-ftparchive \
	-o APT::FTPArchive::Release::Origin="GNOME Software next" \
	-o APT::FTPArchive::Release::Label="GNOME Software next" \
	-o APT::FTPArchive::Release::Suite="testing" \
	-o APT::FTPArchive::Release::Description="GNOME Software next $version for Debian testing" \
	release . > ../Release.tmp
mv ../Release.tmp Release
gpg --batch --yes --local-user "$fpr" --clearsign --output InRelease Release
gpg --batch --yes --local-user "$fpr" --armor --detach-sign --output Release.gpg Release
cd ..

gpg --armor --export "$fpr" > gnome-software-next.asc
{
	echo "Types: deb"
	echo "URIs: $URL/debian/"
	echo "Suites: ./"
	echo "Signed-By:"
	sed 's/^$/./; s/^/ /' gnome-software-next.asc
} > gnome-software-next.sources
{
	echo "# Keep GNOME Software next's packages, even when Debian has a newer version"
	echo "Package: *"
	echo "Pin: release o=GNOME Software next"
	echo "Pin-Priority: 1001"
} > gnome-software-next.pref

ls -l . debian
