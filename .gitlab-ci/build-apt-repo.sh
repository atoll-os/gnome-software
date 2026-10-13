#!/bin/bash
# usage: build-apt-repo.sh DEBDIR OUTDIR URL
# Makes the project's GitLab Pages site at URL in OUTDIR, for the "apt
# repository" job to publish: a signed flat apt repository of the packages
# in DEBDIR (the "debian testing packages" job's _debs/) in OUTDIR/debian,
# and the COPR's repository file for Fedora.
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
#   which rpm-ostree needs on Silverblue,
# - index.html: how to use them.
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

cat > index.html <<EOF
<!DOCTYPE html>
<html lang="en">
<head><meta charset="utf-8"><title>GNOME Software next</title></head>
<body>
<h1>GNOME Software next</h1>
<p>Packages of <a href="https://gitlab.gnome.org/user_c1a5830a/gnome-software-next">GNOME Software next</a>,
a fork, not a GNOME release. Its
<a href="https://gitlab.gnome.org/user_c1a5830a/gnome-software-next#how-to-use-this-fork">README</a>
says what to know before installing it and how to go back.</p>
<h2>Fedora Silverblue</h2>
<pre>
sudo curl -fLo /etc/yum.repos.d/gnome-software-next.repo $URL/gnome-software-next.repo
sudo rpm-ostree override replace --experimental --from repo=gnome-software-next \\
  gnome-software gnome-software-rpm-ostree
</pre>
<h2>Fedora Workstation</h2>
<pre>
sudo dnf copr enable user2f81ca72f/gnome-software-next
sudo dnf upgrade gnome-software
</pre>
<h2>Debian testing</h2>
<p>$version, built from the <code>next</code> branch.</p>
<pre>
sudo wget -O /etc/apt/sources.list.d/gnome-software-next.sources $URL/gnome-software-next.sources
sudo wget -O /etc/apt/preferences.d/gnome-software-next.pref $URL/gnome-software-next.pref
sudo apt update
sudo apt install gnome-software
gnome-software --quit
</pre>
<p>Signing key: <a href="gnome-software-next.asc">$fpr</a></p>
</body>
</html>
EOF
ls -l . debian
