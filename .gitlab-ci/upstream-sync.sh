#!/bin/bash
# Brings upstream's stable releases into next, as UPSTREAM-SYNC.md says.
# Run by the "upstream sync" job of a scheduled pipeline on next, once a
# day; every run that finds nothing new ends after one ls-remote.
#
# Upstream tags a stable release as MAJOR.MINOR (51.2). It tags x.0 and
# often x.1 on main and only later branches gnome-MAJOR off, so the tags
# are what this follows, never a branch. For a newer release of the series
# next is on, it merges the tag into wip/upstream-<tag>, pushes that and
# opens a merge request into next. A conflict goes to Claude Code when
# ANTHROPIC_API_KEY is set, and the result is a draft merge request;
# otherwise, or when Claude can't resolve it, it opens an issue. A new
# major release only gets an issue: x.0 is ported by hand.
#
# usage: upstream-sync.sh [--dry-run]
#   --dry-run  fetch and merge locally, print what would be pushed, and
#              push or open nothing; needs no token
#
# Environment (CI variables; see UPSTREAM-SYNC.md):
#   SYNC_TOKEN               project access token, write_repository + api
#   ANTHROPIC_API_KEY        enables conflict resolution by Claude Code
#   UPSTREAM_SYNC_AUTOMERGE  1: merge a release that only touches
#                            translations, help and release notes once its
#                            pipeline passes
#   UPSTREAM_SYNC_MODEL      model for Claude Code, its default otherwise
#   UPSTREAM_URL             upstream repository, GNOME's by default
set -u
here=$(dirname "$(readlink -f "$0")")
cd "$here/.." || exit 1

dry_run=0
[ "${1:-}" = --dry-run ] && dry_run=1

upstream=${UPSTREAM_URL:-https://gitlab.gnome.org/GNOME/gnome-software.git}
target=${UPSTREAM_SYNC_TARGET:-next}
label='upstream-sync'
api="${CI_API_V4_URL:-https://gitlab.gnome.org/api/v4}/projects/${CI_PROJECT_ID:-}"
notes_dir=$(mktemp -d)
# read now: the merge checks out another tree under this script
prompt=$(cat "$here/upstream-sync-prompt.md") || exit 1
trap 'rm -rf "$notes_dir"' EXIT

die () {
	echo "upstream-sync: $*" >&2
	exit 1
}

log () {
	echo "upstream-sync: $*"
}

# Upstream's stable tags, newest last; alpha, beta and rc don't match.
stable_tags () {
	git ls-remote --tags --refs "$upstream" \
		| sed -n 's#.*refs/tags/\([0-9][0-9]*\.[0-9][0-9]*\)$#\1#p' \
		| sort -V
}

api_get () {
	curl -fsS --header "PRIVATE-TOKEN: $SYNC_TOKEN" "$api/$1"
}

# api_send METHOD PATH JSON
api_send () {
	curl -fsS -X "$1" --header "PRIVATE-TOKEN: $SYNC_TOKEN" \
		--header "Content-Type: application/json" --data "$3" "$api/$2" >/dev/null
}

json_string () {
	python3 -c 'import json, sys; print(json.dumps(sys.stdin.read()))'
}

# An open issue or merge request of this job whose title names the tag.
already_reported () {
	local tag=$1 kind
	for kind in issues merge_requests; do
		api_get "$kind?state=opened&labels=$label&in=title&search=$tag" \
			| python3 -c 'import json, sys; sys.exit(0 if json.load(sys.stdin) else 1)' \
			&& return 0
	done
	return 1
}

# open_issue TITLE BODY-FILE
open_issue () {
	if [ $dry_run = 1 ]; then
		log "would open the issue \"$1\":"
		cat "$2"
		return
	fi
	api_send POST issues "{\"title\": $(printf %s "$1" | json_string),
		\"labels\": \"$label\",
		\"description\": $(json_string <"$2")}"
	log "opened the issue \"$1\""
}

# Whether the merge in HEAD only changes translations, help, the release
# notes and the version, which a pipeline checks well enough on its own.
only_text_changes () {
	local f
	while read -r f; do
		case "$f" in
			po/*|help/*|NEWS|data/metainfo/*.metainfo.xml.in) ;;
			meson.build)
				git diff -U0 HEAD^1 HEAD -- meson.build \
					| grep '^[-+][^-+]' | grep -qv "^[-+]  version : '[0-9.]*',$" \
					&& return 1 ;;
			*) return 1 ;;
		esac
	done < <(git diff --name-only HEAD^1 HEAD)
	return 0
}

resolve_with_claude () {
	local tag=$1 conflicts=$2

	if ! command -v claude >/dev/null; then
		sudo dnf -y -q --setopt=install_weak_deps=False install nodejs npm \
			>"$notes_dir/dnf.log" 2>&1 || { tail -20 "$notes_dir/dnf.log"; return 1; }
		sudo npm install -g -q @anthropic-ai/claude-code >"$notes_dir/npm.log" 2>&1 \
			|| { tail -20 "$notes_dir/npm.log"; return 1; }
	fi

	# Claude reads upstream's code, so it gets no way to push: the
	# checkout's remote carries the job token, and SYNC_TOKEN is ours.
	# The prompt spells the meson options out: Claude may only run commands
	# the allowed list can match, and a variable can't be matched.
	local origin_url
	origin_url=$(git remote get-url origin)
	git remote set-url origin "${CI_PROJECT_URL:-https://gitlab.gnome.org/user_c1a5830a/gnome-software-next}.git"
	timeout 90m env -u SYNC_TOKEN -u CI_JOB_TOKEN -u CI_REPOSITORY_URL \
		claude -p "$(printf %s "$prompt" | sed -e "s/@TAG@/$tag/g" -e "s#@TARGET@#$target#g" \
			-e "s#@MESON_OPTIONS@#${MESON_COMMON_OPTIONS:-}#")

The conflicted files:
$conflicts" \
		${UPSTREAM_SYNC_MODEL:+--model "$UPSTREAM_SYNC_MODEL"} \
		--max-turns 120 \
		--output-format text \
		--allowedTools 'Read,Edit,Write,Grep,Glob,Bash(git diff:*),Bash(git status:*),Bash(git log:*),Bash(git show:*),Bash(meson setup:*),Bash(meson compile:*),Bash(ninja:*)' \
		>"$notes_dir/claude.md" 2>"$notes_dir/claude.log"
	local claude_status=$?
	git remote set-url origin "$origin_url"
	[ $claude_status = 0 ] || { tail -40 "$notes_dir/claude.log"; return 1; }

	# Claude may have changed files beyond the conflicted ones, to port
	# upstream's code to the store; they belong in the merge too. What a
	# build leaves, in its directory and in subprojects/, doesn't.
	rm -rf _build_claude _build_sync
	git add -u
	git ls-files -z --others --exclude-standard -- . ':!subprojects/' | xargs -0 -r git add --

	# Claude's word that it is done is not enough: the merge has to be
	# still in progress, no conflict marker left, and the result has to
	# build.
	git rev-parse -q --verify MERGE_HEAD >/dev/null || { log "the merge is no longer in progress"; return 1; }
	if git grep --cached -n -E '^(<<<<<<<|>>>>>>>)( |$)' -- $conflicts; then
		log "conflict markers are left"
		return 1
	fi
	meson setup ${MESON_COMMON_OPTIONS:-} _build_sync >"$notes_dir/build.log" 2>&1 \
		&& meson compile -C _build_sync >>"$notes_dir/build.log" 2>&1 \
		|| { log "the resolved merge doesn't build"; tail -40 "$notes_dir/build.log"; return 1; }
	rm -rf _build_sync
	return 0
}

# The newest stable tag already in the target names the series to follow.
# The fork carries upstream's tags, and this job pushes each one it merges.
git fetch -q --tags origin "+refs/heads/$target:refs/remotes/origin/$target" || die "can't fetch $target"
mapfile -t tags < <(stable_tags)
[ ${#tags[@]} -gt 0 ] || die "no stable tags at $upstream"

find_current () {
	local i t
	for (( i = ${#tags[@]} - 1; i >= 0; i-- )); do
		t=${tags[i]}
		if git rev-parse -q --verify "refs/tags/$t^{commit}" >/dev/null \
		   && git merge-base --is-ancestor "refs/tags/$t" "origin/$target"; then
			echo "$t"
			return
		fi
	done
}

current=$(find_current)
if [ -z "$current" ]; then
	log "no stable tag of upstream here; fetching them"
	refspecs=()
	for t in "${tags[@]}"; do
		refspecs+=("+refs/tags/$t:refs/tags/$t")
	done
	git fetch -q --no-tags "$upstream" "${refspecs[@]}" || die "can't fetch upstream's tags"
	current=$(find_current)
fi
[ -n "$current" ] || die "none of upstream's stable tags is in $target; is the clone shallow?"
major=${current%%.*}
log "$target is on upstream $current"

next_release=
new_major=
for t in "${tags[@]}"; do
	[ "$(printf '%s\n%s\n' "$current" "$t" | sort -V | tail -1)" = "$current" ] && continue
	if [ "${t%%.*}" = "$major" ]; then
		next_release=$t
	elif [ -z "$new_major" ]; then
		new_major=$t
	fi
done

if [ $dry_run = 0 ]; then
	[ -n "${SYNC_TOKEN:-}" ] || die "SYNC_TOKEN is not set"
	[ -n "${CI_PROJECT_ID:-}" ] || die "CI_PROJECT_ID is not set"
fi

if [ -n "$new_major" ]; then
	if [ $dry_run = 0 ] && already_reported "$new_major"; then
		log "upstream $new_major is reported already"
	else
		cat >"$notes_dir/major.md" <<-EOF
		Upstream released $new_major, a new major version. $target is on $current.

		A major release brings a whole development cycle of upstream's \`main\`, and
		much of it touches what the fork replaced, so this job doesn't merge it.
		Port it by hand on \`wip/upstream-$new_major\`, as UPSTREAM-SYNC.md says,
		and run the performance gate before it goes into $target.
		EOF
		open_issue "Port upstream $new_major" "$notes_dir/major.md"
	fi
fi

if [ -z "$next_release" ]; then
	log "no newer $major.x release"
	exit 0
fi

tag=$next_release
branch=wip/upstream-$tag
log "upstream released $tag"

if git ls-remote --exit-code --heads origin "$branch" >/dev/null; then
	log "$branch exists already; its merge request is waiting"
	exit 0
fi
if [ $dry_run = 0 ] && already_reported "$tag"; then
	log "upstream $tag is reported already"
	exit 0
fi

git fetch -q --no-tags "$upstream" "+refs/tags/$tag:refs/tags/$tag" || die "can't fetch $tag"
git config user.name "${UPSTREAM_SYNC_GIT_NAME:-${GITLAB_USER_NAME:-upstream sync}}"
git config user.email "${UPSTREAM_SYNC_GIT_EMAIL:-${GITLAB_USER_EMAIL:-upstream-sync@invalid}}"
git checkout -q -B "$branch" "origin/$target"

resolved_by_claude=0
if ! git merge -q --no-ff --no-edit -m "Merge upstream $tag" "refs/tags/$tag"; then
	conflicts=$(git diff --name-only --diff-filter=U)
	[ -n "$conflicts" ] || die "git merge failed without a conflict"
	log "the merge conflicts in: $(echo $conflicts)"
	if [ -n "${ANTHROPIC_API_KEY:-}" ] && resolve_with_claude "$tag" "$conflicts"; then
		git commit -q -F - <<-EOF
		Merge upstream $tag

		Claude Code resolved the conflicts in the upstream sync job, in:
		$(echo "$conflicts" | sed 's/^/- /')
		EOF
		resolved_by_claude=1
	else
		git merge --abort
		{
			echo "Upstream released $tag. Merging it into $target conflicts in:"
			echo
			echo "$conflicts" | sed 's/^/- `/; s/$/`/'
			echo
			if [ -n "${ANTHROPIC_API_KEY:-}" ]; then
				echo "Claude Code couldn't resolve it. What it said:"
				echo
				sed 's/^/> /' "$notes_dir/claude.md" 2>/dev/null
				echo
			fi
			echo "Merge it by hand on \`$branch\`: \`git merge --no-ff -m \"Merge upstream $tag\" $tag\`."
		} >"$notes_dir/conflict.md"
		open_issue "Merge upstream $tag: conflicts" "$notes_dir/conflict.md"
		exit 0
	fi
fi

title="Merge upstream $tag"
push_options=(-o merge_request.create -o "merge_request.target=$target" -o "merge_request.label=$label")
automerge=0
if [ $resolved_by_claude = 1 ]; then
	title="Draft: $title"
elif [ "${UPSTREAM_SYNC_AUTOMERGE:-0}" = 1 ] && only_text_changes; then
	automerge=1
	push_options+=(-o merge_request.merge_when_pipeline_succeeds)
fi
push_options+=(-o "merge_request.title=$title")

{
	echo "Upstream released $tag; this merges it into $target, which is on $current."
	echo
	echo "Changed against $target:"
	echo
	echo '```'
	git diff --stat=72 HEAD^1 HEAD | tail -40
	echo '```'
	echo
	if [ $resolved_by_claude = 1 ]; then
		echo "The merge conflicted, and Claude Code resolved it. It builds; read the"
		echo "resolution before this leaves draft. What Claude said:"
		echo
		cat "$notes_dir/claude.md"
		echo
	fi
	if [ $automerge = 1 ]; then
		echo "Only translations, help, the release notes and the version change, so this"
		echo "merges itself once its pipeline passes."
	else
		echo "Merge it with \`git merge --no-ff -m \"Merge $branch\" $branch\`, as UPSTREAM-SYNC.md says."
	fi
} >"$notes_dir/mr.md"

if [ $dry_run = 1 ]; then
	log "would push $branch and the tag $tag, with: ${push_options[*]}"
	cat "$notes_dir/mr.md"
	exit 0
fi

remote="https://oauth2:${SYNC_TOKEN}@${CI_SERVER_HOST:-gitlab.gnome.org}/${CI_PROJECT_PATH}.git"
# The tag first, without a pipeline: a tag pipeline would run the release
# jobs. git describe, and the version of the FlatPark builds, need it here.
git push -q -o ci.skip "$remote" "refs/tags/$tag" || die "can't push the tag $tag"
git push -q "${push_options[@]}" "$remote" "HEAD:refs/heads/$branch" || die "can't push $branch"
log "pushed $branch and opened its merge request"

iid=$(api_get "merge_requests?state=opened&source_branch=$(printf %s "$branch" | sed 's#/#%2F#g')" \
	| python3 -c 'import json, sys; m = json.load(sys.stdin); print(m[0]["iid"] if m else "")')
[ -n "$iid" ] || die "can't find the merge request of $branch"
api_send PUT "merge_requests/$iid" "{\"description\": $(json_string <"$notes_dir/mr.md")}" \
	|| die "can't set the description of !$iid"
