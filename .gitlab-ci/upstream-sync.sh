#!/bin/bash
# Brings upstream's stable releases into next, as UPSTREAM-SYNC.md says.
# Run by the "upstream sync" job of a scheduled pipeline on next, once a
# day, when the job's check finds an upstream release the fork lacks.
#
# Upstream tags a stable release as MAJOR.MINOR (51.2). It tags x.0 and
# often x.1 on main and only later branches gnome-MAJOR off, so the tags
# are what this follows, never a branch. It takes one release a run: the
# newest of the series next is on, or when there is none, the newest of the
# next major. It merges the tag into wip/upstream-<tag>, pushes that and
# opens a merge request into next. A conflict goes to Claude Code when
# ANTHROPIC_API_KEY is set, and the result is a draft merge request;
# otherwise, or when Claude can't resolve it, it opens an issue that says
# how to merge it by hand, enough for a person or a local agent to go on.
#
# usage: upstream-sync.sh [--dry-run]
#   --dry-run  fetch and merge locally, print what would be pushed, and
#              push or open nothing; needs no token
#
# Environment (CI variables; see UPSTREAM-SYNC.md):
#   SYNC_TOKEN               project access token, write_repository + api
#   ANTHROPIC_API_KEY        enables conflict resolution by Claude Code
#   UPSTREAM_SYNC_AUTOMERGE  0: leave every merge request to a maintainer;
#                            by default a release of the series next is on
#                            that merges cleanly merges once its pipeline
#                            passes
#   UPSTREAM_SYNC_GIT_NAME, UPSTREAM_SYNC_GIT_EMAIL
#                            who the merge commit is by; git's own
#                            configuration otherwise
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

# Whether an issue or merge request of this job is still open. Releases
# come in one at a time, in order: the next waits until the last is merged.
sync_pending () {
	local kind
	for kind in issues merge_requests; do
		api_get "$kind?state=opened&labels=$label" \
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

resolve_with_claude () {
	local tag=$1 conflicts=$2 kind max_turns limit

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
	# A major release brings a development cycle of upstream's main, and
	# with it many more conflicts.
	if [ $is_major = 1 ]; then
		kind="a new major version: a whole development cycle of upstream's main, so expect many conflicts in what the fork replaced"
		max_turns=300 limit=150m
	else
		kind="a release of the series $target is on: mostly translations and a few fixes"
		max_turns=120 limit=60m
	fi

	local origin_url
	origin_url=$(git remote get-url origin)
	git remote set-url origin "${CI_PROJECT_URL:-https://gitlab.gnome.org/user_c1a5830a/gnome-software-next}.git"
	timeout "$limit" env -u SYNC_TOKEN -u CI_JOB_TOKEN -u CI_REPOSITORY_URL \
		claude -p "$(printf %s "$prompt" | sed -e "s/@TAG@/$tag/g" -e "s#@TARGET@#$target#g" -e "s#@KIND@#$kind#" \
			-e "s#@MESON_OPTIONS@#${MESON_COMMON_OPTIONS:-}#")

The conflicted files:
$conflicts" \
		${UPSTREAM_SYNC_MODEL:+--model "$UPSTREAM_SYNC_MODEL"} \
		--max-turns "$max_turns" \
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

# write_conflict_issue TAG CONFLICTS
# The issue for a merge the job left to a person. It is the whole brief: a
# maintainer hands it to an agent with "resolve this issue" and nothing
# more, so it says where everything is and what done looks like.
write_conflict_issue () {
	local tag=$1 conflicts=$2
	echo "Upstream released $tag$([ $is_major = 1 ] && echo ', a new major version'). $target is on $current, and merging"
	echo "$tag into it conflicts in:"
	echo
	echo "$conflicts" | sed 's/^/- `/; s/$/`/'
	echo
	if [ -n "${ANTHROPIC_API_KEY:-}" ]; then
		echo "Claude Code tried in the upstream sync job and couldn't finish. What it said:"
		echo
		sed 's/^/> /' "$notes_dir/claude.md" 2>/dev/null
		echo
	fi
	cat <<-EOF
	The job pushed nothing: neither the tag nor a branch is in the fork yet.

	## Merging it by hand

	Read AGENTS.md, ARCHITECTURE.md and the section "Resolving a conflict" in
	UPSTREAM-SYNC.md first. In a clone of the fork, with \`origin\` the fork:

	1. Start the merge:

	   \`\`\`
	   git fetch origin $target
	   git fetch --no-tags $upstream +refs/tags/$tag:refs/tags/$tag
	   git checkout -B $branch origin/$target
	   git merge --no-ff -m "Merge upstream $tag" $tag
	   \`\`\`

	2. Resolve every conflicted file as "Resolving a conflict" in
	   UPSTREAM-SYNC.md says, and remove every conflict marker.
	3. Build, and run the unit tests and the flows the changed code touches,
	   as AGENTS.md says$([ $is_major = 1 ] && echo '; for a major release, all the flows and the performance gate').
	4. Commit the merge. Keep the subject \`Merge upstream $tag\`, and in the
	   body, for each conflicted file, say what both sides changed and how it
	   is resolved, and what is left out.
	5. Push the tag, without a pipeline, then the branch with a merge request:

	   \`\`\`
	   git push -o ci.skip origin refs/tags/$tag
	   git push -o merge_request.create -o merge_request.target=$target -o merge_request.label=$label -o "merge_request.title=Merge upstream $tag" origin $branch
	   \`\`\`

	6. In the merge request's description, repeat the account of the
	   resolution and add \`Closes\` with this issue's reference.

	Don't push to $target: a maintainer reviews the merge request and merges it
	with \`git merge --no-ff -m "Merge $branch" $branch\`.
	EOF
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

# One release a run, oldest series first: the newest release of the series
# the target is on, or else the newest of the next major. Once the target
# is on that major, the old series' later releases are behind it.
next_release=
new_major=
for t in "${tags[@]}"; do
	[ "$(printf '%s\n%s\n' "$current" "$t" | sort -V | tail -1)" = "$current" ] && continue
	if [ "${t%%.*}" = "$major" ]; then
		next_release=$t
	elif [ -z "$new_major" ] || [ "${t%%.*}" = "${new_major%%.*}" ]; then
		new_major=$t
	fi
done

if [ $dry_run = 0 ]; then
	[ -n "${SYNC_TOKEN:-}" ] || die "SYNC_TOKEN is not set"
	[ -n "${CI_PROJECT_ID:-}" ] || die "CI_PROJECT_ID is not set"
fi

is_major=0
if [ -n "$next_release" ]; then
	tag=$next_release
elif [ -n "$new_major" ]; then
	tag=$new_major
	is_major=1
else
	log "no newer release"
	exit 0
fi
branch=wip/upstream-$tag
log "upstream released $tag$([ $is_major = 0 ] || echo ', a new major version')"

if git ls-remote --exit-code --heads origin "$branch" >/dev/null; then
	log "$branch exists already; its merge request is waiting"
	exit 0
fi
if [ $dry_run = 0 ] && sync_pending; then
	log "an issue or merge request labelled $label is still open; $tag waits for it"
	exit 0
fi

git fetch -q --no-tags "$upstream" "+refs/tags/$tag:refs/tags/$tag" || die "can't fetch $tag"
remote="https://oauth2:${SYNC_TOKEN:-}@${CI_SERVER_HOST:-gitlab.gnome.org}/${CI_PROJECT_PATH:-}.git"

# Merged already, by hand, without its tag: push the tag, so that the
# job's check and git describe see it, and the next run goes on.
if git merge-base --is-ancestor "refs/tags/$tag" "origin/$target"; then
	if [ $dry_run = 1 ]; then
		log "$tag is in $target already, without its tag; would push the tag"
		exit 0
	fi
	git push -q -o ci.skip "$remote" "refs/tags/$tag" || die "can't push the tag $tag"
	log "$tag is in $target already; pushed its tag"
	exit 0
fi

[ -n "${UPSTREAM_SYNC_GIT_NAME:-}" ] && git config user.name "$UPSTREAM_SYNC_GIT_NAME"
[ -n "${UPSTREAM_SYNC_GIT_EMAIL:-}" ] && git config user.email "$UPSTREAM_SYNC_GIT_EMAIL"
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
		write_conflict_issue "$tag" "$conflicts" >"$notes_dir/conflict.md"
		open_issue "Merge upstream $tag: conflicts" "$notes_dir/conflict.md"
		exit 0
	fi
fi

title="Merge upstream $tag"
push_options=(-o merge_request.create -o "merge_request.target=$target" -o "merge_request.label=$label")
automerge=0
if [ $resolved_by_claude = 1 ]; then
	title="Draft: $title"
elif [ $is_major = 0 ] && [ "${UPSTREAM_SYNC_AUTOMERGE:-1}" != 0 ]; then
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
	if [ $is_major = 1 ]; then
		echo "This is a new major version. Run all the flows and the performance gate"
		echo "before it goes into $target; the pipeline runs only the core flows."
		echo
	fi
	if [ $resolved_by_claude = 1 ]; then
		echo "The merge conflicted, and Claude Code resolved it. It builds; read the"
		echo "resolution before this leaves draft. What Claude said:"
		echo
		cat "$notes_dir/claude.md"
		echo
	fi
	if [ $automerge = 1 ]; then
		echo "This is a release of the series $target is on and it merged without a"
		echo "conflict, so it merges itself once its pipeline passes. Nothing is"
		echo "published automatically: run all the flows before the next publish."
	else
		echo "Merge it with \`git merge --no-ff -m \"Merge $branch\" $branch\`, as UPSTREAM-SYNC.md says."
	fi
} >"$notes_dir/mr.md"

if [ $dry_run = 1 ]; then
	log "would push $branch and the tag $tag, with: ${push_options[*]}"
	cat "$notes_dir/mr.md"
	exit 0
fi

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
