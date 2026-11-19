#!/bin/bash
# usage: build-flatpark-tarball.sh OUTDIR [ARCH]
# Builds Software from build-aux/org.gnome.Software.json installed under
# /app/extra/gnome-software-next instead of /app, and packs that tree as
# OUTDIR/gnome-software-next-VERSION-ARCH.tar.xz, with its sha256 next to it.
#
# This is the download for FlatPark (https://flatpark.org), which does not
# build apps but fetches the vendor's archive as extra-data at install time
# and unpacks it into /app/extra. The prefix is fixed, as the build has its
# paths compiled in (plugins, schemas, translations), so the package must
# move the single top-level directory of the archive to
# /app/extra/gnome-software-next. Its launcher then needs
# LD_LIBRARY_PATH=/app/extra/gnome-software-next/lib for the bundled
# flatpak, ostree, fwupd, appstream and PackageKit libraries, the bin
# directory in PATH (bwrap, xdg-dbus-proxy, fusermount) and the share
# directory in XDG_DATA_DIRS (GSettings schemas, icons).
#
# VERSION is `git describe` of the source tree (51.1-818-ga2d879480) with
# the dashes turned into dots, unless GSN_VERSION is set. FLATPAK_BUILDER
# and FLATPAK_BUILDER_STATE are the same as for build-flatpak-repo.sh.
set -eu
OUT=$(mkdir -p "$1" && cd "$1" && pwd)
ARCH=${2:-$(flatpak --default-arch)}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
STATE=${FLATPAK_BUILDER_STATE:-$ROOT/.flatpak-builder}
PREFIX=/app/extra/gnome-software-next

VERSION=${GSN_VERSION:-$(git -C "$ROOT" describe --tags | tr - .)}
NAME=gnome-software-next-$VERSION-$ARCH

MANIFEST=$ROOT/build-aux/org.gnome.Software.json
RUNTIME_VERSION=$(sed -n 's/.*"runtime-version": *"\([^"]*\)".*/\1/p' "$MANIFEST")

# The relocated manifest goes next to the original, so that the paths of its
# sources stay valid.
RELOCATED=$ROOT/build-aux/.org.gnome.Software.flatpark.json
trap 'rm -f "$RELOCATED"' EXIT
python3 - "$MANIFEST" "$RELOCATED" "$PREFIX" <<'EOF'
import json, re, sys

src, dst, prefix = sys.argv[1:]
manifest = json.load(open(src))

def relocate(s):
    # "/app" as a whole path component, in options ("--libdir=/app/lib",
    # "DESTDIR=/app") and commands ("install ... /app/bin/fusermount")
    return re.sub(r'(?<![\w./-])/app(?=/|\b|$)', prefix, s)

def relocate_list(values):
    return [relocate(v) for v in values]

options = manifest.setdefault('build-options', {})
options['prefix'] = prefix
# flatpak-builder only searches /app: add the prefix for the modules built
# on each other
options['prepend-path'] = prefix + '/bin'
options['prepend-ld-library-path'] = prefix + '/lib'
options['prepend-pkg-config-path'] = prefix + '/lib/pkgconfig:' + prefix + '/share/pkgconfig'
options.setdefault('env', {})['ACLOCAL_PATH'] = prefix + '/share/aclocal'
options['env']['XDG_DATA_DIRS'] = prefix + '/share:/app/share:/usr/share'
options['env'] = {k: relocate(v) if k not in ('ACLOCAL_PATH', 'XDG_DATA_DIRS') else v
                  for k, v in options['env'].items()}
# the command is FlatPark's launcher; this only keeps build-finish happy
manifest['command'] = prefix + '/bin/gnome-software'

for module in manifest['modules']:
    if isinstance(module, str):
        continue
    # pyparsing is only needed to build, and pip installs where Python
    # finds it: it can stay in /app, outside the archive
    if module['name'] == 'pyparsing':
        continue
    for key in ('config-opts', 'build-commands', 'post-install'):
        if key in module:
            module[key] = relocate_list(module[key])
    # cleanup patterns are relative to /app: move them under the prefix
    if 'cleanup' in module:
        module['cleanup'] = [prefix[len('/app'):] + p if p.startswith('/') else p
                             for p in module['cleanup']]

# Files that the modules install for building against them (headers,
# static libraries, introspection data, docs) or for a host system (init
# scripts, udev rules, grub). Nothing uses them in /app/extra, so keep them
# out of the archive.
manifest['cleanup'] = [prefix[len('/app'):] + p if p.startswith('/') else p for p in [
    '/include',
    '/lib/pkgconfig',
    '/share/pkgconfig',
    '/share/aclocal',
    '/share/intltool',
    '/share/gir-1.0',
    '/share/gtk-doc',
    '/share/man',
    '/share/installed-tests',
    '/libexec/installed-tests',
    '/bin/intltool*',
    '/etc/init.d',
    '/etc/grub.d',
    '/etc/udev',
    '*.la',
    '*.a',
]]

json.dump(manifest, open(dst, 'w'), indent=4)
EOF

DEPS=
if ! flatpak info "org.gnome.Sdk//$RUNTIME_VERSION" >/dev/null 2>&1; then
	flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
	DEPS="--user --install-deps-from=flathub"
fi

BUILD=$STATE/flatpark-build-$ARCH
# shellcheck disable=SC2086
${FLATPAK_BUILDER:-flatpak-builder} $DEPS \
	--arch="$ARCH" --force-clean --disable-rofiles-fuse \
	--state-dir="$STATE" "$BUILD" "$RELOCATED"

TREE=$BUILD/files${PREFIX#/app}
for f in bin/gnome-software lib/libflatpak.so.0 share/glib-2.0/schemas/org.gnome.software.gschema.xml; do
	if [ ! -e "$TREE/$f" ]; then
		echo "missing $f in $TREE" >&2
		exit 1
	fi
done
# nothing of what Software needs at run time may be left in /app itself
leftover=$(cd "$BUILD/files" && find . -mindepth 1 -maxdepth 1 ! -name extra ! -name lib ! -name share ! -name manifest.json -printf '%P\n')
if [ -n "$leftover" ]; then
	echo "outside $PREFIX: $leftover" >&2
fi
# build-finish compiles the schemas in /app/share only
flatpak build "$BUILD" glib-compile-schemas "${PREFIX}/share/glib-2.0/schemas"

tar -C "$(dirname "$TREE")" --transform "s,^gnome-software-next,$NAME," \
	--owner=0 --group=0 --numeric-owner --sort=name \
	-cJf "$OUT/$NAME.tar.xz" gnome-software-next
(cd "$OUT" && sha256sum "$NAME.tar.xz" > "$NAME.tar.xz.sha256")
echo "$OUT/$NAME.tar.xz"
cat "$OUT/$NAME.tar.xz.sha256"
