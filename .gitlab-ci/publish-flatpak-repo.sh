#!/bin/bash
# usage: publish-flatpak-repo.sh NEWREPO|- OUT URL
# Makes the Flatpak part of the project's GitLab Pages site at URL in
# OUT/flatpak: the repository published at URL/flatpak/repo with the build
# in the ostree repository NEWREPO (build-flatpak-repo.sh) added on the
# branch "stable", signed. With - in place of NEWREPO, the published
# repository is kept as it is, for the "apt repository" job: copying it
# with ostree loses its static deltas and summary index, which are made
# again here.
#
# FLATPAK_SIGNING_KEY is the file with the armored secret key which signs the
# repository (a CI file variable; `gpg --armor --export-secret-keys`).
#
# Earlier builds stay in the repository, two of them, so that users can go
# back with `flatpak update --commit=`. Next to the repository it writes:
# - org.gnome.Software.flatpakref: installs Software from the repository,
#   and the GNOME runtime from Flathub,
# - org.gnome.Software.flatpakrepo: adds the repository only,
# - gnome-software-next-flatpak.asc: the public key alone.
set -eu
NEW=$1; OUT=$2; URL=${3%/}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
APP=org.gnome.Software
BRANCH=stable
TITLE="Software Next"

export GNUPGHOME=$(mktemp -d)
trap 'rm -rf "$GNUPGHOME"' EXIT
gpg --batch --quiet --import "$FLATPAK_SIGNING_KEY"
fpr=$(gpg --list-secret-keys --with-colons | awk -F: '/^fpr/ { print $10; exit }')

rm -rf "$OUT/flatpak"
mkdir -p "$OUT/flatpak"
# a new build signs a new summary below, so only a kept one must verify
verify=1
[ "$NEW" != - ] && verify=0
MIRROR_VERIFY_SUMMARY=$verify "$ROOT/.gitlab-ci/mirror-pages.sh" "$URL" "$OUT" flatpak
repo=$OUT/flatpak/repo
if [ "$NEW" = - ] && [ ! -d "$repo" ]; then
	rm -rf "$OUT/flatpak"
	exit 0
elif [ ! -d "$repo" ]; then
	ostree --repo="$repo" init --mode=archive-z2
fi

# the app and its translations, whatever branch they were built on; the
# debug symbols are left out
refs=
if [ "$NEW" != - ]; then
	refs=$(ostree --repo="$NEW" refs | grep -E "^(app/$APP|runtime/$APP\.Locale)/[^/]+/[^/]+\$" || true)
	if [ -z "$refs" ]; then
		echo "no build of $APP in $NEW" >&2
		exit 1
	fi
fi
for ref in $refs; do
	flatpak build-commit-from --no-update-summary \
		--gpg-sign="$fpr" --gpg-homedir="$GNUPGHOME" \
		--src-repo="$NEW" --src-ref="$ref" \
		"$repo" "${ref%/*}/$BRANCH"
done

# Without a new build (the apt job republishing the site), keep the mirrored
# summary and its signature as they are. Signing it again gives a new
# summary.sig for the same refs, and while Pages and clients still cache the
# old summary (max-age 600), Software and flatpak report "BAD signature".
if [ "$NEW" != - ]; then
	flatpak build-update-repo --gpg-sign="$fpr" --gpg-homedir="$GNUPGHOME" \
		--title="$TITLE" --default-branch="$BRANCH" \
		--generate-static-deltas --prune --prune-depth=2 "$repo"
fi

cd "$OUT/flatpak"
gpg --armor --export "$fpr" > gnome-software-next-flatpak.asc
key=$(gpg --export "$fpr" | base64 -w 0)
cat > $APP.flatpakrepo <<EOF
[Flatpak Repo]
Title=$TITLE
Url=$URL/flatpak/repo/
Homepage=https://gitlab.gnome.org/user_c1a5830a/gnome-software-next
Comment=GNOME Software with the changes of a fork
Description=Builds of a fork of GNOME Software, not a GNOME release
GPGKey=$key
EOF
cat > $APP.flatpakref <<EOF
[Flatpak Ref]
Title=$TITLE
Name=$APP
Branch=$BRANCH
Url=$URL/flatpak/repo/
SuggestRemoteName=gnome-software-next
Homepage=https://gitlab.gnome.org/user_c1a5830a/gnome-software-next
IsRuntime=false
RuntimeRepo=https://dl.flathub.org/repo/flathub.flatpakrepo
GPGKey=$key
EOF
ostree --repo=repo refs
