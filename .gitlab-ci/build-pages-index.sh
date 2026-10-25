#!/bin/bash
# usage: build-pages-index.sh OUT URL
# Writes OUT/index.html of the project's GitLab Pages site at URL: how to
# install Software from the parts of the site in OUT, the apt repository
# (build-apt-repo.sh) and the Flatpak repository (publish-flatpak-repo.sh),
# and from the COPR.
set -eu
OUT=$1; URL=${2%/}

{
	cat <<EOF
<!DOCTYPE html>
<html lang="en">
<head><meta charset="utf-8"><title>GNOME Software next</title></head>
<body>
<h1>GNOME Software next</h1>
<p>Packages of <a href="https://gitlab.gnome.org/user_c1a5830a/gnome-software-next">GNOME Software next</a>,
a fork, not a GNOME release. Its
<a href="https://gitlab.gnome.org/user_c1a5830a/gnome-software-next#how-to-use-this-fork">README</a>
says what to know before installing it and how to go back.</p>
EOF
	if [ -d "$OUT/flatpak/repo" ]; then
		fpr=$(gpg --show-keys --with-colons "$OUT/flatpak/gnome-software-next-flatpak.asc" | awk -F: '/^fpr/ { print $10; exit }')
		cat <<EOF
<h2>Flatpak, on any distribution</h2>
<p>Needs Flatpak; the GNOME runtime comes from Flathub.</p>
<pre>
flatpak install $URL/flatpak/org.gnome.Software.flatpakref
</pre>
<p>To go back: <code>flatpak uninstall org.gnome.Software</code> and
<code>flatpak remote-delete gnome-software-next</code>.
Signing key: <a href="flatpak/gnome-software-next-flatpak.asc">$fpr</a></p>
EOF
	fi
	cat <<EOF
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
EOF
	if [ -d "$OUT/debian" ]; then
		version=$(awk '/^Package: gnome-software$/ { p = 1 } p && /^Version:/ { print $2; exit }' "$OUT/debian/Packages")
		fpr=$(gpg --show-keys --with-colons "$OUT/gnome-software-next.asc" | awk -F: '/^fpr/ { print $10; exit }')
		cat <<EOF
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
EOF
	fi
	cat <<EOF
</body>
</html>
EOF
} > "$OUT/index.html"
