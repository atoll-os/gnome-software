#!/bin/bash
# Builds the Debian packages of the checked-out commit for Debian testing
# into _debs/, with Debian's packaging in build-aux/debian. Runs from the
# top of the source tree, with the build dependencies installed, as the
# "debian testing packages" job does.
#
# The version is Debian's, from build-aux/debian/changelog, with
# +next<commit time> appended, so the packages replace Debian's own of the
# same release, and a later commit's replace an earlier one's.
#
# build-aux/debian is the debian/ directory of Debian testing's source
# package (`apt-get source gnome-software`), without gbp.conf, watch and
# upstream/, which are for Debian's own repository, and with this fork as
# Maintainer and Vcs-*. Update it the same way when the fork moves to a new
# release.
set -eu

# the packages are built with Debian's flags (dpkg-buildflags), not the
# pipeline's
unset CFLAGS CPPFLAGS CXXFLAGS LDFLAGS G_MESSAGES_DEBUG

rm -rf debian _debs
cp -r build-aux/debian debian

debian_version=$(dpkg-parsechangelog -S Version)
upstream_version=${debian_version%-*}
fork_version=$(meson introspect --projectinfo meson.build | python3 -c 'import json, sys; print(json.load(sys.stdin)["version"])')
if [ "${upstream_version%%.*}" != "${fork_version%%.*}" ]; then
	echo "build-aux/debian packages $upstream_version, but the fork is $fork_version: update it from Debian" >&2
	exit 1
fi

version=$debian_version+next$(git log -1 --format=%cd --date=format:%Y%m%d%H%M)
{
	echo "gnome-software ($version) unstable; urgency=medium"
	echo
	echo "  * GNOME Software next at $(git rev-parse --short=9 HEAD)"
	echo
	echo " -- $(sed -n 's/^Maintainer: //p' debian/control)  $(git log -1 --format=%cD)"
	echo
	cat build-aux/debian/changelog
} > debian/changelog

dpkg-buildpackage -b -us -uc
mkdir _debs
mv ../*_"${version#*:}"_*.deb _debs/
ls -l _debs
