# Notes for coding agents

You are welcome to work on this fork. This file is for you, whichever model
or tool you are; people should start with [CONTRIBUTING.md](./CONTRIBUTING.md),
which applies to you too.

## Where you are

This is gnome-software-next, an unofficial fork of GNOME Software, in C with
GLib, GTK 4 and libadwaita, built with Meson. It is not GNOME Software, and
its work never goes upstream:

- Never open issues or merge requests on `GNOME/gnome-software`, and never
  push there. The fork's project is
  `gitlab.gnome.org/user_c1a5830a/gnome-software-next`.
- Branches: `main` follows upstream's `main`; `next` is the fork, based on
  upstream's latest stable release, which it takes in as
  [UPSTREAM-SYNC.md](./UPSTREAM-SYNC.md) says. Work on a `wip/<topic>`
  branch from `next`.

## Read first

- [README.md](./README.md): what the fork changes and how it is measured.
- [ARCHITECTURE.md](./ARCHITECTURE.md): the store, before you touch `lib/`
  or a page. [doc/store-views.md](./doc/store-views.md) says which piece a
  page uses.
- [tests/flows/README.md](./tests/flows/README.md): the flow tests.

## Rules of the code

- App state lives in `GsStore` (`lib/gs-store.c`), written only on the main
  thread, once per frame. Messages are in `lib/gs-msg.h`; `lib/gs-state.c`
  applies them. A plugin reports what it found as a message at the end of its
  job. A page reads the store through `GsQueryView`, `GsResultModel` and
  handles, and never changes a `GsApp` itself.
- Never call something that blocks on the main thread: file or network I/O,
  parsing large files, loading certificates. The README lists the cases the
  fork already moved off it; don't bring one back.
- Speed comes first. Don't trade it for memory or tidiness. If a change
  touches startup, categories, the details page, search or scrolling, say so,
  so the maintainer can run the performance gate.
- Match the file you are in: GNOME C style with tabs, its names, its
  comment density. Comments explain why. No commented-out code, no TODOs you
  could do now.

## Checking your work

- Build: `meson setup -Dui_trace=true --prefix $PWD/install build` then
  `ninja -C build install`. Turn off plugins the machine can't run
  (`-Dpackagekit=false` on Silverblue, for example).
- Unit tests: `meson test -C build`.
- Flow tests, headless (needs `mutter`):
  `tests/flows/run.sh --headless --log <dir> --all`, or name flows such as
  `f3 f7`. CI runs only f1, f3, f7, f8 and f9; run the ones your change
  touches yourself. A user-visible fix gets a new flow that fails without it.
- Report what you ran and its result. If a test fails, say so with the
  output; if you skipped one, say that. Don't call something fixed that you
  haven't seen fixed.
- Figures about speed or memory name the exact test case: steps, read
  points, runs, build and machine.

## Commits and pushes

- Subject: `area: What the commit does`, e.g.
  `store: Let only an operation or the list of updates take an update away`.
  Body: plain sentences on what was wrong, what the user saw, and what
  changes. One change per commit; a topic branch is merged into `next`
  with a merge commit, `Merge wip/<topic>`.
- No `Co-Authored-By` or "Generated with" lines in commits or merge
  requests. Use the git identity the person you work for set up.
- Push with `git push -o ci.skip` unless a pipeline is needed. The fork
  runs on GNOME's shared runners.
- Don't force-push, rewrite published history, or delete branches without
  the go-ahead of the person you work for.

## Elsewhere

- Upstream bugs found here go in a fork issue labelled `upstream-main`, not
  upstream; [UPSTREAM-BUGS.md](./UPSTREAM-BUGS.md) states the policy.
- Don't post about the fork on GNOME's Discourse, Matrix or GitLab.
