# Taking in upstream's stable releases

`next` is based on upstream GNOME Software's latest stable release, and it
takes in each new release of that series: the fixes and translations
upstream ships to its users. It doesn't follow upstream's `main`, which is
the development of the next major version. This file says what is merged,
when, and how.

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

## How a release comes in

The upstream sync job brings in every release, of the series `next` is on
(51.1 to 51.2) and a new major (51.x to 52.0) alike:

1. Once a day it asks upstream for its newest stable tag and the fork
   whether it has that tag, two `git ls-remote` calls and no clone. If the
   fork has it, the job ends there, after a few seconds. Otherwise it clones
   the fork and runs the script.
2. It takes one release a run: the newest of the series `next` is on, or,
   when there is none, the newest of the next major. Until `next` is on 52.x
   the job brings in 51.x releases first, so 51.4 comes before 52.0; once
   `next` is on 52.x, the 51.x releases after it are behind it.
3. It merges the tag on `wip/upstream-<tag>`, pushes that, and opens a merge
   request into `next`, labelled `upstream-sync`. The branch's pipeline
   builds, runs the unit tests and the core flows.
4. If the merge conflicts and Claude Code is set up, Claude resolves it, as
   [Resolving a conflict](#resolving-a-conflict) says. The job checks that
   no conflict marker is left and that it builds, then opens the merge
   request as a draft, with Claude's account of every file. If Claude isn't
   set up, or its result doesn't pass those checks, the job pushes nothing
   and opens an issue instead. The issue is the whole brief for merging it
   by hand: the commands to start the merge, what to check and how to push
   it. Hand it to a local agent with "resolve this issue" and nothing more.
5. A release of the series `next` is on that merged without a conflict
   merges itself once its pipeline passes. Any other merge request waits
   for a maintainer: a new major, and a resolution by Claude, which leaves
   draft only when a maintainer agrees with it. When the release touches
   startup, categories, the details page, search or scrolling, run the
   performance gate before merging it.

While an issue or merge request labelled `upstream-sync` is open, the job
waits: the next release comes in only once the last one is merged, so they
come in order, and each merge request holds one release. Close the issue
when its merge request is merged. While a conflict issue is open, the fork
doesn't have the tag yet, so the check finds the release missing, and the
job clones the fork each day to see that it waits.

A release merged by hand must have its tag pushed, as the issue says. If
it isn't, the next run finds the release in `next` already, pushes the
tag and stops.

A major release brings a whole cycle of upstream's `main`, and much of it
touches the parts the fork replaced. The job gives Claude more time for it,
and its merge request asks for all the flows and the performance gate, which
the pipeline doesn't run.

Nothing is published automatically, and the pipeline of an automatic
merge runs only the core flows. Run all the flows before the next publish
after one. `UPSTREAM_SYNC_AUTOMERGE=0` leaves every merge request to a
maintainer.

## Resolving a conflict

These are the rules for Claude in the job and for anyone who merges by hand.

- Keep what upstream's release fixes or adds, and keep the fork's design.
  App state lives in `GsStore`, written only on the main thread from
  messages, and pages read it through `GsQueryView`, `GsResultModel` and
  handles; upstream's code still changes `GsApp` objects directly from
  plugins and pages. Where upstream's change is written against the old
  design, port it to the store, the way the fork's own code around it does.
  Never bring back a call that blocks the main thread.
- Take upstream's translations (`po/`, `help/`), `NEWS` and metainfo as they
  are, and upstream's version in `meson.build`.
- Where upstream changed code the fork deleted or rewrote, and the change
  has no meaning in the fork, leave it out, and say so.
- Change files beyond the conflicted ones when the port needs it.
- A wrong resolution costs more than none: what you can't resolve with
  confidence, leave to a maintainer and say why.

## Setting it up

The job is `upstream sync` in `.gitlab-ci.yml`, and the script is
`.gitlab-ci/upstream-sync.sh`. It runs only in a scheduled pipeline, and that
pipeline runs nothing else.

1. Create a project access token (Settings, Access tokens) with the
   Developer role and the scopes `api` and `write_repository`. Add it as the
   CI/CD variable `SYNC_TOKEN`, masked and protected. Developers must be
   allowed to push `wip/*` branches and tags. The token's bot user pushes.
   The job's merge commits are Jake's, with the noreply address, as the
   rest of the fork: the job sets `UPSTREAM_SYNC_GIT_NAME` and
   `UPSTREAM_SYNC_GIT_EMAIL`. GitLab's own merge commit, of an automatic
   merge, is the bot user's.
2. Conflict resolution by Claude is off: no `ANTHROPIC_API_KEY` is set.
   To turn it on, add the key, masked and protected, and raise the job's
   timeout to 3h, since Claude may take up to 150 minutes on a major.
   `UPSTREAM_SYNC_MODEL` picks the model.
3. Create the label `upstream-sync`.
4. Create a pipeline schedule (Build, Pipeline schedules) on `next`, daily,
   with the variable `UPSTREAM_SYNC` set to `1`.
5. Set the merge commit template (Settings, Merge requests) to
   `Merge %{source_branch}`, so that GitLab's merge commit, of an automatic
   merge, reads like ours.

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
