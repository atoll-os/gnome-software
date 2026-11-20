# Taking in upstream's stable releases

`next` is based on upstream GNOME Software's latest stable release, and it
takes in each new release of that series: the fixes and translations
upstream ships to its users. It doesn't follow upstream's `main`, which is
the development of the next major version. This file says what is merged,
when, and by whom.

## How upstream releases

GNOME Software releases on the
[GNOME schedule](https://release.gnome.org/calendar/). A major version comes
out in mid-March and mid-September (51.0 on 2026-09-10), its first fix
release four to six weeks later, and its later ones every one to three
months; the last ones come out on the day of the next major's alpha, beta
and `.0`. 50.x, for example, was 50.0 on 2026-03-13, 50.1 on 04-11, 50.2 on
05-22, 50.3 on 06-26 and 50.4 on 09-10.

A stable release is a tag named `MAJOR.MINOR`, such as `51.2`. Alpha, beta
and rc tags are not stable releases. The stable branch, `gnome-MAJOR`, is
not where to look for them: upstream tags `x.0`, and often `x.1`, on `main`,
and branches `gnome-MAJOR` off only when `main` moves on to the next major.
`gnome-51` started after 51.1, `gnome-50` after 50.0, `gnome-49` after 49.2.
Between two tags the stable branch gets commits, mostly translations, that
are not released yet.

## What we merge

- Only release tags, never the tip of a branch. What comes in is what
  upstream released, and `git describe` names it.
- A tag is merged as it is, with `git merge --no-ff`, in a commit named
  `Merge upstream <tag>`, on a branch `wip/upstream-<tag>` from `next`. That
  branch goes into `next` like any topic branch, `Merge wip/upstream-<tag>`.
  We don't cherry-pick from upstream and never rebase `next` onto it.
- The fork's changes are what `next` has beyond the release it is on:
  `git log $(git describe --tags --abbrev=0 --match '[0-9]*.[0-9]*' next)..next`.
  `main` keeps following upstream's `main`, where
  [UPSTREAM-BUGS.md](./UPSTREAM-BUGS.md) checks bugs.
- The fork pushes each upstream tag it merges, with `-o ci.skip`, so that
  `git describe`, and the version of the builds, name it.

## A release of the series `next` is on (51.1 to 51.2)

These are small: translations, the release notes, the version and a few
fixes. The upstream sync job does them:

1. Once a day it lists upstream's tags. If none is newer than the release
   `next` is on, it ends there.
2. For the newest release of the series it merges the tag on
   `wip/upstream-<tag>`, pushes that, and opens a merge request into `next`,
   labelled `upstream-sync`. The branch's pipeline builds, runs the unit
   tests and the core flows.
3. If the merge conflicts and Claude Code is set up, Claude resolves it,
   following AGENTS.md: upstream's fixes are ported to the store, and what
   has no meaning in the fork is left out. The job checks that no conflict
   marker is left and that it builds, then opens the merge request as a
   draft, with Claude's account of every file. If Claude isn't set up, or
   its result doesn't pass those checks, the job opens an issue with the
   conflicting files instead, and a maintainer merges by hand.
4. A maintainer reads the merge request and merges it. When the release
   touches startup, categories, the details page, search or scrolling, run
   the performance gate first. A resolution by Claude is reviewed like any
   other change: it leaves draft only when a maintainer agrees with it.

With `UPSTREAM_SYNC_AUTOMERGE=1` a release that changes only translations,
help, `NEWS`, the metainfo and the version in `meson.build` merges itself
once its pipeline passes. Anything else waits for a maintainer.

## A new major release (51.x to 52.0)

`x.0` brings a whole cycle of upstream's `main`, and much of it touches the
parts the fork replaced. The job doesn't merge it; it opens an issue,
"Port upstream 52.0". A maintainer ports it by hand on `wip/upstream-52.0`,
with the help of an agent if they like, runs all the flows and the
performance gate, and merges it like a large topic branch. From then on the
job follows 52.x.

Until the port lands, the job still brings in the releases of the old
series that come out, such as 51.4 next to 52.0.

## Setting it up

The job is `upstream sync` in `.gitlab-ci.yml`, and the script is
`.gitlab-ci/upstream-sync.sh`. It runs only in a scheduled pipeline, and that
pipeline runs nothing else.

1. Create a project access token (Settings, Access tokens) with the
   Developer role and the scopes `api` and `write_repository`. Add it as the
   CI/CD variable `SYNC_TOKEN`, masked and protected. Developers must be
   allowed to push `wip/*` branches and tags. The token's bot user pushes,
   and the merge commits carry the name and email of the schedule's owner;
   `UPSTREAM_SYNC_GIT_NAME` and `UPSTREAM_SYNC_GIT_EMAIL` set others.
2. For conflict resolution, add an Anthropic API key as `ANTHROPIC_API_KEY`,
   masked and protected. `UPSTREAM_SYNC_MODEL` picks the model.
3. Create the label `upstream-sync`.
4. Create a pipeline schedule (Build, Pipeline schedules) on `next`, daily,
   with the variable `UPSTREAM_SYNC` set to `1`.
5. For automatic merges, set `UPSTREAM_SYNC_AUTOMERGE` to `1`, and set the
   merge commit template (Settings, Merge requests) to
   `Merge %{source_branch}`, so that GitLab's merge commit reads like ours.

Run `.gitlab-ci/upstream-sync.sh --dry-run` in a clone to see what the job
would do; it merges locally and pushes and opens nothing.

## What to know about Claude in the job

Claude reads upstream's code and runs `meson` and `ninja` on it, so anything
the build runs can read the job's environment. The job keeps the push token
and the job token out of Claude's environment and the checkout's remote, but
the Anthropic key has to be there. Keep the key's spending limit low, and
both variables protected, so that only pipelines of `next` see them.

Claude's resolution is a proposal. The job only checks that it is complete
and builds; whether it is right is the maintainer's call.
