# Audit of this fork

> The commit hashes in this document refer to the history of `wip/next`
> before it was streamlined on 2026-09-25. That history is kept under the tag
> `archive/wip-next-pre-streamline`, so the links still work.

This is an audit of the fork as it stands on 2026-09-25, at `wip/next`
438252a59. `git log main..wip/next` lists 181 commits; three of them are
upstream translation commits and a merge, so the fork itself is 178 commits
on top of upstream `main` (82a6ffc58).

The audit was asked for because the fork still feels flaky, although it is
much faster than upstream in the measured scenarios. It covers app identity
and state, how pages load and reload, the fork's commits, and the tests. The
ratings and findings come from reading the code, plus the measurements named
where they are used: the benchmark behind the README table, button and page
traces with the dummy plugin, test runs with the Flatpak test data path
fixed, and a trial rebase. What was inferred and not measured says so.

All `path:line` references are to `wip/next` 438252a59. Each finding says
whether the behaviour is also in upstream `main` or only in the fork. Point
fixes merged on `wip/next` after the audit, up to 97a92af2c, are noted where
they change a finding; the findings themselves were not redone.

## Summary

Rough ratings, from reading the code:

| | Rating | Why |
|---|---|---|
| Upstream `main` | about 6/10 | Clean, consistent style and small functions. The architecture is strained: app state lives in `GsApp` objects that plugin worker threads write, one app can have several `GsApp` objects, and every page rebuilds itself after every change. |
| This fork, robustness | about 5/10 | The speedups are real and most fixes are small and correct. But several caches and background jobs are layered on top of an architecture that relies on a full reload to resynchronise, and many fixes are careful patches of symptoms rather than changes to the design that causes them. |

Most of the flakiness comes from three designs:

1. Several `GsApp` objects for one app, with state written from worker
   threads (upstream). The Flatpak plugin empties its app cache after every
   installation change, so later lookups create new objects, and an operation
   only updates the objects it was given. The fork corrects two of these
   objects after an operation; any other copy stays stale.
2. Every change rebuilds every page (upstream). Five independent change
   paths with different timing rules end in a reload of all pages, visible or
   not. The Installed and Updates pages clear their lists and show a spinner
   each time. The fork made the category, search and details pages quieter;
   Installed and Updates were unchanged at the audited commit and have
   point fixes since (97a92af2c).
3. The fork's long-lived caches and early work (fork only). The Flatpak
   remote refs cache, the category page cache and prefetch, the details page
   shown before its slow refine, and state lookups inside the Flatpak
   transaction. These gave most of the speed, and they are where all the long
   fix-up chains are. They also remove the global resync that upstream relies
   on to hide design 1.

The owner has since chosen the direction: a single main-thread store of
immutable app records, changed only by messages, with pages derived from it.
The plan below is the migration to that design.

## Findings

### 1. App identity and state

#### Why one app has several objects

| Cause | Where | Origin |
|---|---|---|
| The Flatpak plugin empties the whole plugin cache after every install, update or uninstall; the next lookup creates a new object | `gs_flatpak_claim_changed_idle_cb()`, `plugins/flatpak/gs-flatpak.c:772` | upstream |
| Lookup and insert in the plugin cache are separate critical sections. The Flatpak plugin's two workers (refine and list on one, transactions on the other) both create apps, so each can create its own object for the same ID | `plugins/flatpak/gs-flatpak.c:375` and `:399`; `gs_flatpak_create_runtime()` and `gs_appstream_create_app()` (`lib/gs-appstream.c:56`, `:63`) do the same | upstream |
| The cache compares keys with AppStream data-ID equality, where `*` matches anything, and `gs_plugin_cache_add()` replaces the value of an equal key | `lib/gs-plugin.c:1291`, `:1769` | upstream |
| The key is copied at insert, but the app's unique ID can change later (origin, scope, branch) | `lib/gs-plugin.c:1293` | upstream |

Upstream documents the first cause itself (`lib/gs-plugin.c:1297`): after an
invalidation, the UI and the plugin "may be operating on a different GsApp
with the same cache ID". What hides this upstream is the reload after every
busy period: every page queries again and gets the new objects.

The fork works around identity in several places instead of fixing it
once. Upstream's details page already switches to whichever object the
alternates query returns (`src/gs-details-page.c:955-1015`); the fork adds a
unique-ID comparison for the Install gate (`src/gs-details-page.c:1242`),
refuses to reload while the app is busy (`:2353`), makes the category page
compare apps by unique ID and state (`same_apps()`,
`src/gs-category-page.c:655`), and after an operation looks up the state of
the object the plugin cache holds, if it differs from the job's
(`gs_flatpak_refine_cached_app_state()`, `plugins/flatpak/gs-flatpak.c:5090`,
b78d85802 and c1059d105).
A third object, for example one held by a page that has not reloaded, is
still not corrected.

#### State written from worker threads

About 250 places call `gs_app_set_state*()`. Outside `src/` and the loader's
install queue, all of them run on plugin worker threads. The Flatpak plugin
writes state from both of its workers. The UI learns about a change through
one `g_idle_add()` per property per change (`lib/gs-app.c:842`), and the
handler reads the value at dispatch time, so it can see a newer state than
the one that triggered it, and state and progress arrive in separate idles.

Races found or confirmed:

| Race | Where | Origin |
|---|---|---|
| `gs_app_set_state_recover()` writes the state without taking the app's mutex | `lib/gs-app.c:1083-1106` | upstream |
| A refine reads the installed refs, drops the lock, then sets the state; an operation finishing in between is missed | `plugins/flatpak/gs-flatpak.c:2542-2566` | upstream |
| `changed_while_busy` is a plain boolean, written on the main thread and read and cleared on a worker, so a change can be lost until the next busy period | `plugins/flatpak/gs-flatpak.c:793`, `:5052` | upstream |
| On reload, the AppStream plugin sets every cached app to unknown on the main thread, including apps a job is working on | `plugins/core/gs-plugin-appstream.c:696-716` | upstream |
| `gs_flatpak_refine_cached_app_state()` checks the cached object's state, then forces a lookup; a job starting in between is overwritten | `plugins/flatpak/gs-flatpak.c:5106-5129` | fork |
| Forced state lookups run on the transaction worker inside libflatpak's `operation-done` emission while the other worker may refine the same object | `plugins/flatpak/gs-plugin-flatpak.c:1141`, `plugins/flatpak/gs-flatpak.c:5132` | fork (c1059d105) |
| Code keeps borrowed pointers from `gs_app_get_unique_id()`, which is freed and rebuilt when the ID changes | `src/gs-category-page.c:665-681`, `plugins/flatpak/gs-flatpak.c:5100` | upstream pattern, new fork users |

#### Caches

The fork adds or changes about 26 caches. Most are safe: they are derived
from an immutable XbSilo and die with it (component, category, icon prefix
and apps-by-id indices), or they are keyed by content (rpm-ostree package
list, ODRS ratings). The risky ones:

| Cache | Problem | Origin | Risk |
|---|---|---|---|
| Plugin app cache | Emptied after every Flatpak change; non-atomic get-or-add; see above | upstream | high |
| Flatpak remote refs (eba8a58cd, 12222545d, 19687a381, 8cbd08f17 and others) | Kept across installation changes and across remote changes made outside GNOME Software. It now answers update download sizes (`plugins/flatpak/gs-flatpak.c:2186`), size estimates, end-of-life data, which remote has a ref, and "this ref does not exist" (`plugins/flatpak/gs-flatpak.c:745`). A runtime published after the listing is then not found. Dropped only by an AppStream refresh or a repository change made inside GNOME Software. About 12 to 14 MB for Flathub. | fork | high |
| Category page cache and prefetch (8966314ab, 65ff7bef8, c1002e8cf) | Shows `GsApp` lists from before a reload. On an unchanged refresh it keeps tiles bound to the old objects (`src/gs-category-page.c:763`) while the cache takes the new ones (`:753`). The prefetch keeps objects for every category alive. | fork | medium-high |
| Installed refs, plus the fork's drop at each operation (00c456143) | Refine can see an uninstalled app as installed (the race above) | upstream, fork narrowed it | medium |
| Install queue | Dequeues by object pointer, so another object of the same app is not dequeued (`lib/gs-plugin-loader.c:866`) | upstream | medium |
| Search results kept while hidden (14e0f2593) | Old objects until the page is shown again | fork | low-medium |

### 2. Pages and reloads

#### Five change paths

| Path | Timing | Who reacts |
|---|---|---|
| `GsPlugin::reload` to `GsPluginLoader::reload` | Plugin vfuncs run at once; pages 5 s later. Leading-edge throttle: changes inside the window are dropped, not merged (`lib/gs-plugin-loader.c:1193-1213`) | every page, through `gs_shell_reload_cb()` (`src/gs-shell.c:1000`) |
| `updates-changed` | 3 s leading-edge timer, started only when no job is active (`lib/gs-plugin-loader.c:1150-1177`) | Updates page, unless an update runs or it loaded within 6 s |
| Direct `g_signal_emit_by_name (loader, "reload")` | Immediate; bypasses the throttle | every page (`src/gs-overview-page.c:1163`, `src/gs-prefs-dialog.c:41`) |
| `pending-apps-changed` | Immediate | Installed adds rows; Updates invalidates |
| `notify::state` and friends on each `GsApp` | One idle per change, not coalesced on the details page (`src/gs-details-page.c:585`) | details page, rows and tiles everywhere |

All of this is upstream. The fork added none of these paths.

#### Fan-out

After one Flatpak update of one installation, the plugin cache is emptied,
the AppStream plugin sets all its cached apps to unknown, 3 s later the
Updates page may reload, and 5 s later every page reloads. That is about 12
to 15 plugin jobs, most of them for pages the user is not looking at. With a
user and a system installation this happens twice, and the first reload
can land while the second installation is still updating. On the Installed,
Updates and Overview pages a reload that arrives during a load is dropped,
not queued (`src/gs-installed-page.c:511`, `src/gs-updates-page.c:655`), so
a page can end up showing the state from before the change.

#### Causes per symptom

| Symptom | Mechanism | Where | Origin |
|---|---|---|---|
| Installed page flickers during an update | Every loader reload clears all five lists and shows the spinner, visible or not. Five seconds before that, the AppStream reset to unknown makes rows unreveal. During the update every app first jumps into "In Progress" and back. | `src/gs-installed-page.c:506-535`, `plugins/core/gs-plugin-appstream.c:696`, `plugins/flatpak/gs-plugin-flatpak.c:1303-1311` | upstream |
| Updates page shows the spinner twice | `updates-changed` (3 s after jobs go idle) and the loader reload (5 s after the busy period) are independent. The 6 s rule applies only to the first, and each clears the list and shows the spinner. The reload path does not check for an update in progress. | `src/gs-updates-page.c:648-716`, `:1154-1177` | upstream |
| Updates page spinner long when opened during the background load | The background load is low priority (f9b5f01c7) and is not promoted when the page is shown | `src/gs-updates-page.c:661` | fork |
| Some details pages take ages | See below | | mostly fork |

Both were present at 438252a59. Point fixes for them are merged on
`wip/next` since then (a89c5f341 to 97a92af2c): the Installed page keeps its
rows across a reload and while an app's state is looked up, and loads again
after a reload that came in during a load; the Updates page reloads without
the spinner, loads again when invalidated during a load and does not reload
while updates run. They are local guards of the kind this audit describes;
stage 4 of the design replaces them.

#### Slow details pages: worker queue order and refine priority

Two fork commits changed scheduling. 4a5e96fd6 made the worker queue
first-in first-out among tasks of equal priority
(`lib/gs-worker-thread.c:397-403`); upstream inserted with
`g_queue_insert_sorted()`, which runs the newest of equal-priority tasks
first. 53b5596a6 made the refine stage of every interactive list job run at
`G_PRIORITY_DEFAULT` instead of `G_PRIORITY_LOW`. Both are correct on their
own. Together, a details page's first refine
(`src/gs-details-page.c:2341`) now waits behind every interactive job queued
before it on the Flatpak plugin's single refine worker, including the
Installed page's list of all installed apps with heavy refine flags. That
list is always interactive, also when the page is hidden and reloads in the
background (`src/gs-installed-page.c:528`), and it runs at startup and after
every reload. Upstream would have run the details refine next.

This is inferred from the code, not measured. It is the most likely
fork-specific cause of "some details pages take ages". Upstream adds to it:
a metadata refresh runs on the same worker as every refine, and going back
to a details page runs the full load again.

### 3. The fork's commits

Each of the 178 fork commits was judged by gain (the README numbers or the
commit message) against risk (a second source of truth, a new invalidation
rule, a new threading assumption, later repairs).

| Recommendation | Commits | Meaning |
|---|---|---|
| KEEP | 64 | Small upstream bug fixes and independent speedups |
| SIMPLIFY | 8 | Rewrite: the remote refs cache as one commit, the category series as four |
| FOLD | 83 | Fix-ups, reworks, style and docs commits to squash into the commit they repair |
| DROP | 23 | Reverted pairs, net-zero moves, and changes with no measured gain and real risk |

Where the speed comes from: search refining only what it shows (07d8019c3,
6d74b9c0a) together with listing a remote's refs once (12222545d) for the
search row; `REFINE_AS_NEEDED` on the overview for startup; the remote refs
cache and the early details page (eba8a58cd, 9694eb927) for the Firefox
details row; the category prefetch and cache, the parallel icon downloader
and the grid view (65ff7bef8, 8966314ab, da1e73d0f, cd14cd05b, 3dc123bd3)
for the category rows; and the unblurred icon shadow (b3f96e07e) for
scrolling. Four of these are also where most of the risk is.

The long fix-up chains:

| Chain | Length | What it says |
|---|---|---|
| Remote refs cache, eba8a58cd to 96d48a266 | 10 commits: a use after free, a stale cache, four races once two workers used it, a hang when a wait was not cancellable | Built as if one thread used it, in a plugin with two workers. The invalidation rule changed three times. |
| Details page before the slow refine, 9694eb927 and follow-ups | 8 commits, plus 2 upstream fixes it made necessary | A second in-flight job per page in front of the user; the buttons read job state while it changes |
| App state in the transaction: b73c07f7c, its revert, b78d85802, c1059d105, bfc34b986, 9ce3b3533 | 6 commits | Each step moved work into the operation-done handler; fixing identity from inside a running transaction keeps opening new interleavings. Correcting state once at the end of the job (b78d85802) is the stable part. |
| Category data and tiles | about 12 commits | Background work on a shared single worker, a long-lived copy of plugin results, and tuning of a flow box the grid later replaced |
| `REFINE_AS_NEEDED`, 07d8019c3 and 3 fixes | 4 commits | Each caller found another part of the list job contract (peak size, truncation, sort order) |
| App list watching, 08acc41fd, e2d5fe4c2, 3a595a896 | 3 commits | Derived state in a thread-shared list; needed a deadlock fix; no measured gain. DROP. |

The DROP set was tried: removing those 23 commits (plus ab6e2369c, which a
later commit supersedes) from a rebase onto current upstream applies without
conflict, builds with `--werror` in the CI image and passes every meson
suite. It removes about 440 added lines from the diff against upstream,
mostly in `lib/gs-app-list.c` and the Flatpak plugin. The README scenarios
are expected to stay within noise, but that is an estimate; the streamlined
branch has not been benchmarked. A plain drop of the category prefetch does
not work: it conflicts in 10 later commits, which is why the category series
needs a rewrite with the prefetch as its last commit.

Rebase risk is low today (all 178 commits rebase onto current upstream
without conflict) but grows in the Flatpak plugin: upstream changed
`plugins/flatpak/gs-flatpak.c` 15 times in the last year, and the fork
changes about 1000 lines of it, some hunks through up to nine intermediate
versions. The COPR builds carry the same series again on 51.0.

### 4. Tests

- No UI tests (upstream and fork). Every meson test is a library or
  plugin test; `src/` defines none. The two dogtail scripts in `tests/`
  are not referenced by any `meson.build` and look for widgets that no
  longer exist. The fork's test tooling has a smoke test that starts the
  app with the dummy plugin and visits the pages, but it only checks for
  crashes and new warnings, never clicks, and its details page step never
  actually reaches the details page. All six bugs reported against the fork
  (Cancel shown on open, Remove coming back, no progress while
  uninstalling, Installed flicker, Updates spinner twice, slow details
  pages) are sequences of UI states over time, and no test records UI state
  over time.
- The Flatpak tests silently test nothing (upstream and fork).
  `plugins/flatpak/tests/meson.build:67` sets `TESTDATADIR` to the source
  `data` directory, where none of the test data is. Four cases skip with "no
  flatpak test repo"; seven more find no test directory and `return`,
  which GLib counts as a pass. Only `app-permissions`, a table test, does
  real work. The suite reports OK in 0.2 s. With the path pointed at the
  build directory, the four skipped cases run and pass (one of them,
  `app-with-runtime`, is the test for "Remove comes back" and fails without
  b78d85802), `ref` fails on `main` and on the fork, `bundle` fails on the
  fork, and the first case sometimes aborts in `gs_plugin_dispose()`.
  So the Flatpak transaction code, where most of the state races are, has
  had no test coverage in CI.
- The job manager, the install queue and the app state machine have one
  test between them (`dummy/install-queue`, added by the fork).
- CI gaps. CI is upstream's `.gitlab-ci.yml` with one variable added.
  The Fedora job skips the `packagekit`, `fwupd`, `gtk`, `libglib-testing`
  and `malcontent` suites; the Debian job skips `packagekit`, `fwupd`,
  `gtk`, `fedora-langpacks` and `libxmlb`. There is no compositor in the CI
  image, so nothing graphical can run there. The performance numbers are
  only gated locally, on one machine's GPU.

## Measurement caveat

The README rows "Open Games for the first time" (tiles 0.85 s to 0.38 s,
icons 2.90 s to 0.38 s, longest frame 522 ms to 102 ms) were measured about
25 seconds after start: the benchmark waits 10 s for the overview and then
another 15 s before it opens Games. By then the fork's background prefetch
(65ff7bef8) has already loaded Games. These rows show a prefetched open, not
a cold one. A user who opens a category a few seconds after start does not
get these numbers, and the true cold-open time of the fork has not been
measured. The README should say this, and a cold-open row should be added.

## The plan

### Direction

The owner has chosen the direction: one unified architecture, diverging
from upstream as far as that needs. The goal, in the owner's words, is a
"buttery smooth and fast app with zero races and flickers, elegant and
clean code", written in a functional style "like React with as little
useEffect and useState as possible". The target:

- one store, owned by the main thread, holding immutable app records, one
  per app ID;
- every change is a message (plugin results, progress, user actions),
  reduced by a pure function into a new state;
- plugin jobs are effects at the edges that only post messages back;
- pages are views derived from the state, with lists diffed in place: no
  page-local copies, no reloads, no spinner after the first load.

The detailed design is [ARCHITECTURE.md](./ARCHITECTURE.md); this plan is
the migration to it, and the end of stage 6 is the goal, not an optional
step.

The fork still follows GNOME practice where it helps and is not in the way:
GNOME coding style, the HIG, `GListModel` and the GTK list views,
libadwaita, `GTask` and `GCancellable`, `g_autoptr`, and no deprecated API.
The functional core takes precedence only where one of these conflicts with
it.

Code that already works well and is maintainable is not rewritten: the
migration targets only what causes races, flicker, stale state or needless
complexity, and good code, such as plugin internals that do not mutate
shared state, gets an adapter instead of a rewrite.

Staying close to upstream is no longer a constraint. The cost is that
upstream changes to the details page are ported by hand after stage 3, and
to every page after stage 5, and that nothing in the new core can go
upstream as it is. Plugin code is kept, so upstream plugin changes still
apply.

### Stages

ARCHITECTURE.md, section 13, has the detail: what each stage does, its
proof, its size, what it deletes and what it leaves untouched. In short:

| Stage | Content | Main effect |
|---|---|---|
| 0 | Test harness (the Flatpak `TESTDATADIR` fix, the UI trace hook, the dummy catalog mode, flows F1 to F11) and the drop set (21 commits; c1059d105 and 9ce3b3533 stay until stage 3) | Every later stage is proven; the history loses its dead ends |
| 1 | Visible work first, for the slow details pages: worker priorities (niceness 0 for every priority up to `G_PRIORITY_DEFAULT`), the Installed page's load non-interactive while hidden, a refine flag that puts the details page's first refine ahead | Faster details pages after start and after installs, if the measurement shows it; dropped otherwise |
| 2 | The store and the adapter: keys, immutable records, messages, the reducer, frame-tied commits; the plugins' objects are snapshotted into it | Nothing visible; reducer tests and replays of the flows' message logs |
| 3 | Operations, intents, handles, one result model, and the details page as a view of one handle (the smallest core, with stage 2) | The remaining state races and the stuck Cancel closed; the details page without reloads and flicker; the riskiest fork chain deleted |
| 4 | Installed and Updates on result models | The point fixes above deleted; no spinner after the first load |
| 5 | Search, category, overview and extras on result models; one change path | Scroll kept on search and category; far fewer jobs after an operation |
| 6 | Delete the legacy paths | `src/` no longer includes `gs-app.h` |
| 7 | Names and documentation | |

Stage 1 is independent. Stage 2 comes before everything after it, stage 3
before 4 and 5, and 6 after 5. The estimate is about 60 working days for one
developer, about a third of it tests. The Flatpak remote refs cache (finding
1) is an optional item outside the core plan, which can land at any time.

The merge gate (ARCHITECTURE.md, section 2.2) applies to every stage: all
meson suites and flows pass, and a stage that is slower than its base, or
than the README numbers plus a fixed tolerance, is not merged. It is fixed
or split instead; there is no "within noise".

## Open decisions

The design carries the decisions and the remaining open questions, in
ARCHITECTURE.md, section 15. The owner decided:

- c1059d105 and 9ce3b3533 stay until stage 3 replaces what they do with
  derived state, because the buttons work well with them. They are not
  part of stage 0's drop set.
- The category prefetch stays, as background work.
- The Installed page keeps its "In progress" group.
- Install no longer waits for the permissions.
- Upstream is followed until stage 3, then the fork freezes at a release.
- How far to diverge is answered by the Direction above.

## Links

- [ARCHITECTURE.md](./ARCHITECTURE.md): the target design this plan
  migrates to.
- [UPSTREAM-BUGS.md](./UPSTREAM-BUGS.md): the policy for the upstream bugs
  found while working on this fork, which are the
  [upstream-main issues](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/?label_name%5B%5D=upstream-main).
- [Issues of this fork](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues),
  including [the upstream bugs with proposed fixes](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/?label_name%5B%5D=upstream-main).
- [Performance in this fork](./README.md#performance-in-this-fork), the
  README table this audit refers to.
