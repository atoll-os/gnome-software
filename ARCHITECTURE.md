# A new core for GNOME Software (fork design)

> The commit hashes in this document refer to the history of `wip/next`,
> the fork's branch before the new core, as it was before it was
> streamlined on 2026-09-25. That history is kept under the tag
> `archive/wip-next-pre-streamline`, so the links still work.

Status: implemented on `next` (named `wip/core` until 2026-10-13) up to
stage 6, which is closed with a narrower goal than planned (section 13
says what each stage left), and kept to match the code. First written as
a design against
`wip/next` at 438252a59, before the point fixes for the Installed page
flicker (B4) and the double spinner on the Updates page (B5); section 3
says what those changed. [doc/store-views.md](doc/store-views.md) is a
short guide for writing a page against the store.

The design moves app state out of shared, mutable `GsApp` objects into one
store owned by the main thread. Workers report what they found as messages;
one pure function applies the messages; pages are views of the store. The
rest of the app (plugin internals, AppStream handling, widgets that only
draw) stays as it is.

The design rests on four audits of the fork (01 app identity, state and
caches; 02 pages and reloads; 03 the fork's commits; 04 tests) and on the
notes on app state races R1 to R14. References such as "01-C4" or "02-S9"
point into those audits. B1 to B6 are the six reported bugs (audit 04,
section 5).

## Contents

1. Principles
2. Goals and the merge gate
3. Why the current core cannot get there
4. The design in one page
5. Keys and records
6. The store
7. The plugin boundary
8. Operations
9. Lists and pages
10. What disappears
11. Performance
12. What stays, and where the design departs from GNOME practice
13. Migration plan
14. Optional items, outside the core plan
15. Risks and open questions
16. Appendix: messages

The diagrams (data flow, the details page, an install) come before section 1.

## Diagrams

Three pictures of the store as it is built. They show the
names in the code (`lib/gs-store.c`, `lib/gs-state.c`, `lib/gs-msg.h`,
`lib/gs-store-runner.c`); the text of the sections they link to is the
reference. GitLab renders them.

### Data flow

Everything that changes app state is a message in the inbox. The main
thread reduces the inbox once per frame, and the result goes out three ways:
commands to the runner, changes to the models and handles. Sections
[4](#4-the-design-in-one-page), [6](#6-the-store) and
[16](#16-appendix-messages) explain the parts.

```mermaid
flowchart TD
    subgraph UI["Main thread: widgets"]
        PAGES["Pages and widgets"]
        VIEW["GsQueryView and GsResultModel<br/>lists of keys"]
        HANDLE["GsAppHandle<br/>state, progress, need status, icons"]
    end

    subgraph CORE["Main thread: GsStore"]
        INBOX["inbox"]
        FLUSH["per-frame flush<br/>gs_store_flush"]
        REDUCE["gs_reduce<br/>pure: GsState + msg to patch"]
        STATE["GsState<br/>records, request table, job table, gens"]
        CHANGES["changeset"]
        RUNNER["GsStoreRunner<br/>runs commands"]
    end

    subgraph WORKERS["Workers"]
        LOADER["GsPluginLoader"]
        PLUGINS["Plugins<br/>own GsApp objects; workers with an interactive<br/>and a background lane, per-object claims (7.5)"]
        ICONS["Icon downloader"]
    end

    PAGES -->|"INTENT, NEED, WATCH, LOAD"| INBOX
    LOADER -->|"FACTS, RESULT, SOURCE_CHANGED,<br/>NEED done, REFRESH_STARTED"| INBOX
    RUNNER -->|"JOB_* from its operation observer,<br/>ENVIRONMENT"| INBOX
    ICONS -->|"ICON_READY"| INBOX
    INBOX --> FLUSH
    FLUSH --> REDUCE
    REDUCE <--> STATE
    REDUCE -->|"commands"| RUNNER
    REDUCE --> CHANGES
    RUNNER -->|"list, refine, operation jobs"| LOADER
    LOADER --> PLUGINS
    PLUGINS -.->|"job ends: snapshot facts<br/>operation observers: progress"| LOADER
    CHANGES -->|"keyed diff, items-changed"| VIEW
    CHANGES -->|"notify changed properties"| HANDLE
    VIEW --> PAGES
    HANDLE --> PAGES
```

Pages hold no `GsApp`: `GsApp` notifies nothing, and a page reads a record
through its `GsAppHandle` and a list through its `GsQueryView`.

### Opening a details page

The page watches two needs of its key: the fast fields, then the slow
fields with the ratings and reviews; the runner refines them
interactively. It shows the spinner
until the fast fields are there. See 6.6 (needs), 6.7 (requests) and 9.5
(the details page).

```mermaid
sequenceDiagram
    participant P as Details page
    participant S as GsStore
    participant R as Reducer
    participant X as Runner
    participant L as Loader
    participant G as Plugins

    P->>S: bind handle of the key
    P->>S: gs_store_watch_need, fast fields
    Note over P: need status is not settled: spinner
    S->>R: NEED watch, at the next frame
    R-->>X: command REFINE for the key
    X->>L: refine job, interactive
    L->>G: refine the store's object of the key
    G-->>L: fields read
    L->>S: FACTS, snapshot of the object
    L->>S: NEED done, serial
    S->>R: FACTS, NEED done in one flush
    R-->>S: record replaced, need entry answered
    S-->>P: handle notifies, need status READY
    Note over P: the page shows the app, spinner removed
    P->>S: gs_store_watch_need, slow fields and reviews
    S->>R: NEED watch
    R-->>X: command REFINE for the slow fields
    X->>L: refine job, interactive
    L->>S: FACTS, NEED done
    S-->>P: handle notifies, page refreshes in place
```

### Installing an app

An install is an intent. The reducer puts it in the job table, and the
state the button shows is derived from that table. Uninstalls, updates,
the download of updates and the download and preparation of a distro
upgrade are jobs the same way (8.1). The change the plugin
reports after the job ended is recognised as the operation's own by its
serial, so the Installed and Updates lists are kept current and not loaded
again, and its metadata part is no change. See 5.3, 7.3 and 8.1 to 8.4.

```mermaid
sequenceDiagram
    participant U as Page or button
    participant S as GsStore
    participant R as Reducer
    participant X as Runner
    participant L as Loader
    participant G as Plugin

    U->>S: INTENT install, keys
    S->>R: flush
    R-->>S: job in the job table, WAITING or RUNNING
    S-->>U: handle derives INSTALLING or pending
    R-->>X: command RUN_JOB
    X->>L: install job, operation observer on its objects
    L->>G: install
    G-->>L: state INSTALLING, progress
    L->>S: JOB_OP_STARTED, JOB_PROGRESS via the runner's observer
    S-->>U: handle notifies progress
    G-->>L: state INSTALLED
    L->>S: JOB_OP_DONE with facts, provenance OPERATION
    Note over R: install generation up, installed and updates results updated
    X->>S: JOB_FINISHED with the change serial and the outcome
    R-->>S: job leaves the table, source remembers the serial
    S-->>U: the changeset says how the job ended (GsJobEnd)
    G->>S: SOURCE_CHANGED with the request serial, later from an idle
    Note over R: serial at or below the remembered one: our own change, of the installation only, no reload
    S-->>U: handle derives INSTALLED
```

## 1. Principles

These are the owner's rules. Every part of this document is held to them.

- **Functional style is a guide, not a goal.** What matters is
  immutability: data that is shared is never changed after it is shared.
- **What we take from functional programming:**
  - one source of truth for app state, and only the main thread writes to
    it;
  - records that do not change once published, so a worker or a view never
    sees a half-updated state;
  - changes as messages, handled in one place;
  - views derived from the state, never holding their own copies.
- **What we do not do in C:**
  - no functional style for its own sake: no map and filter chains over
    `GList`, no closures as data, no hand-built generic persistent data
    structures;
  - no copying of whole lists or large records on every change;
  - plugin internals, parsing and widgets stay as they are, as long as they
    do not change shared state.
- **Performance rules:**
  - copy-on-write only where needed: a state change copies one small
    record; large data that rarely changes stays shared by reference;
  - messages are applied together, once per frame;
  - views get minimal keyed diffs;
  - derived values are memoised where computing them costs measurable
    time;
  - every stage is measured with the scroll and swipe benchmark, the perf
    gate and the flow tests, against the README numbers. **A stage that
    gets slower is not merged** (section 2.2).
- **Do not rewrite code that works and is maintainable.** Put an adapter
  around it.
- **Follow GNOME practice** where it helps and is not in the way.
- **The test for every concept:** it prevents a named bug or saves measured
  time. Anything that only looks functional is cut. Section 4.1 lists each
  concept with what it buys.
- **Strict at the core, pragmatic around it.** Having one state is the
  main thing, and it is not negotiable: one store, written only on the
  main thread; records that do not change once published; views derived
  from the store. Everything else is chosen for simplicity. The core is
  held by assertions and conventions (6.1), not by extra layers built to
  make purity airtight, and where a strict version would add code without
  preventing a real bug, the simple version wins.

### Pure logic, plain GTK

The model is the one of GTK applications written with the haskell-gi
bindings (imperative GTK in IO): the value is in keeping the logic pure,
and the GTK code stays plain, imperative GTK. There is no declarative
widget layer and no automatic diffing of widget trees.

- **Pure:** the reducer, the merge rules, the selectors and every derived
  value (the state a button shows, which actions are offered, section
  membership, sort keys). State in, state out, no GTK, no threads, no I/O.
  They are tested as functions: table tests, randomised message orders,
  and replays of the message logs that the UI flow tests record (13,
  stage 2), so a flow's invariants are checked on every intermediate state
  without starting the app.
- **Imperative, and deliberately thin:** handles, list models and list
  item factories. This is where the complexity of any GTK application
  concentrates: large lists, widget reuse, custom widgets. It is built
  from small pieces with their own tests. The keyed list diff (9.2) is the
  one piece of diffing the design builds itself.
- **Widget state stays in the widgets:** scroll positions, focus,
  selection, animations, which page is shown. The store holds app state
  only.

## 2. Goals and the merge gate

### 2.1 What "done" means

| Property | Check |
|---|---|
| No races on app state | No thread other than the main thread writes state the UI reads. The flow invariants I1 to I3 (audit 04, 2.5) hold on every frame of every flow, and on every state of every replayed message log. |
| No flicker | After a page's first load, no frame shows a spinner or an empty list for that page. Rows present before and after a change keep their widget: row creations equal the number of keys that entered the list. |
| One truth per app | At most one record per key, by construction. Every widget that shows an app reads that record. |
| Fast | The merge gate below holds for every stage. |
| Clean | Pages contain no load logic and no guards against concurrent loads. Plugins contain no code that corrects other objects' state. |

### 2.2 The merge gate

A stage is merged only when all of the following hold on its head commit.
There are no exceptions and no "within noise" arguments; a failing stage is
fixed or split, not merged.

**Correctness.** All meson suites pass in the CI-identical build
(`--werror`). All flows pass with invariants I1 to I5 (F1 to F11 when
the gate was set; `tests/flows` holds 45 now). The flows
the stage names as its proof pass and, where the stage fixes a bug, fail
on its base commit.

**Speed.** Measured on the bench machine (headless mutter on the GPU, the
test home with Flathub data), one warm-up and three measured runs per
scenario, the base commit and the stage's head in the same session:

| Metric | Tool | README (fork, when the gate was set) | Tolerance for rule (b) |
|---|---|---|---|
| Start until the overview shows its apps | perf gate `startup` | 1.30 s | +max(25 %, 150 ms) |
| Games first time: tiles shown | perf gate `catopen` | 0.38 s | +max(25 %, 60 ms) |
| Games first time: icons shown | perf gate `catopen` | 0.38 s | +max(25 %, 60 ms) |
| Games first time: longest frame | perf gate `catopen` | 102 ms | +max(35 %, 35 ms) |
| Games again: tiles shown | perf gate `catopen`, warm pass (logged, not yet in `baseline.json`) | 20 ms | none |
| Scroll Games: mean frame | scroll series of the swipe bench | 8.3 ms | none |
| Scroll Games: slowest 5 % of frames | scroll series of the swipe bench | 12.8 ms | none |
| Swipes back to Games that land | swipe bench | 24 of 24 | none: exactly 24 |
| Firefox details page ready | perf gate `show` | 0.12 s | +max(30 %, 60 ms) |
| Firefox details: first screenshot | perf gate `show` | 0.47 s | reported, not gated (network) |
| Search "text": results shown | perf gate `search` | 0.18 s | +max(25 %, 60 ms) |

A metric is **slower** if either holds:

- (a) the median of the stage's three runs is above the highest of the
  base commit's three runs in the same session;
- (b) the median is above the README number plus the tolerance in the last
  column (the perf gate's own tolerances from `baseline.json`).

Rule (a) catches a regression of one stage; rule (b) stops small
regressions from adding up across stages. A slower metric is measured
again once, both commits; if it is still slower, the stage is not merged.

**Structure.** Measured by the flow trace, for the pages the stage has
moved: spinner frames after a page's first load: 0. Row creations per
refresh: equal to the keys that entered. For stages from 2 on, also
recorded (not gated, they explain a failure): commits per second, time per
commit, messages per commit, notify emissions per commit.

## 3. Why the current core cannot get there

The audits trace every reported bug to four properties of the current
core (races notes, "Why these races can happen at all"; audit 01 summary):

1. **Several GsApp objects per app.** The plugin cache is a best-effort
   memo, emptied after every Flatpak change (01-C1), with a lookup and
   insert race (01-C2), wildcard-equal replacement (01-C3) and key drift
   (01-C4). Pages hold whichever object they got; audit 01, 1.5 lists
   twelve kinds of holder.
2. **An operation updates only its own objects.** The transaction writes
   state and progress to the objects of its job, and a refine does not
   correct the others, because it looks state up only when it is
   `UNKNOWN`.
3. **State is written from several threads with check-then-act gaps.**
   About 250 `gs_app_set_state*()` sites run on plugin workers; Flatpak
   writes from two workers at once; `gs_app_set_state_recover()` writes
   without the mutex (01-S1); the UI learns through one idle per property
   and reads the value at dispatch time (01-F5).
4. **Pages resynchronise by reloading.** Five reload paths with different
   timing rules fan out to every page (02, section 2); each page throws its
   list away and builds it again (02, finding 5), with ad hoc guards that
   drop reloads during loads (02, finding 4).

The fork removed part of the global resynchronisation for speed (01-F4),
which made the identity problems visible, and then added corrections in
the pages and the Flatpak plugin, each re-implementing "is this the same
app" locally (01-F1).

**State of the point fixes** when this design was written. On `wip/next`
then, B1, B2 and B3 were fixed by the `fix/app-state-races` series, and
B4 and B5 by the `fix/installed-flicker` and `fix/updates-double-load`
series. Each fix covered the objects and paths that were measured. What
stayed open (section 10 says how the new core closes each):

- R6's check-then-act gap for any object other than the job's and the
  cached one (races notes, "Not fixed");
- Cancel does nothing after the details page switched to another object
  of the same app (races notes, "Not fixed");
- the details page's load chain (9694eb927 and eight follow-ups), which
  audit 03 ranks first by risk;
- the per-page guards the fixes added (keep rows while unknown, reload
  again after an invalidation during a load, ignore reloads during an
  update), each a local answer to properties 1 and 4;
- 02-S9 to S14 (B6: slow and flickering details pages), S15 and S16 (lost
  scroll positions on search and category), S19 (12 to 15 plugin jobs per
  operation).

So the value of this design is not that the reported bugs disappear for
the first time; it is that the class disappears, the open races close, and
the guards can be deleted instead of multiplied.

## 4. The design in one page

The data flow is drawn under [Diagrams](#data-flow): the inbox, the
per-frame flush, the reducer, the state with its records, request table
and job table, the runner which turns commands into plugin jobs, and the
models and handles the widgets read.

An app is identified by a key, its interned unique ID. For each key the
main thread's store holds one immutable record in two parts: large
metadata that rarely changes, and a small install part that every
operation replaces. Plugins keep working on their own `GsApp` objects; at
the end of a job the job class snapshots the results on the worker and
posts them as a message, stamped with the generations read at dispatch.
Operations are observed as they run. Messages are reduced by one pure
function and applied once per frame. The state a button shows is derived
from the record and the job table. Widgets bind to one read-only handle
per key; lists are models of handles updated by keyed diffs; pages have no
`reload`.

### 4.1 Each concept and what it buys

| Concept | Prevents or saves |
|---|---|
| One record per key, one writer | R5, R8, 01-C1, 01-C2 as seen by the UI; the twelve holders of 01, 1.5; I3 by construction |
| Immutable records | 01-S1, 01-F5: no reader ever sees a half-written app; no locks in records |
| Keys as interned `GRefString`s | 01-S6 (borrowed unique ID pointers freed by a worker), 01-C3, 01-C4; pointer compares in diffs |
| Two record parts | owner's rule: an operation copies the small part (about 60 bytes), metadata stays shared |
| Install generation | R6, including its open remainder; the refine that read before an operation finished loses |
| Provenance (`OPERATION` > `LOOKUP` > `CARRIED`) | stale state carried on a plugin's cached object cannot overwrite an operation's result (R5, 01-C1) |
| Metadata generation | refresh only what changed: an install does not re-fetch descriptions (part of 02-S19) |
| Messages reduced once per frame | 01-F5, 02-S12: a frame shows whole messages, state and progress together |
| Job table with operations only | R1, R2, R3, R7, R11, the unfixed Cancel after an object switch; deletes the job manager |
| Derived state | nothing writes `INSTALLING` or `REMOVING`; deletes bfc34b986's helper state reset |
| Handles | one GObject per key for all widgets; notify once per commit (02-S12) |
| One result model with a keyed diff | B4, B5 and 02-S1 to S4, S15 to S17 without per-page guards |
| Result set status | spinner only on a first load (B4, B5, S17) |
| Watched needs | details page shows from the record at once and fetches the slow fields interactively (B6, 02-S9, S11) |
| `LOOKUP_STATE` refine flag | a lookup really looks up (property 2), without copying any `GsApp` |
| Operation observer bound to the operation's thread | R12 without work inside libflatpak's signal emission; no private copies |
| Memoised sort keys | the cost 94a9e1edf measured (collation per compare); the origin index of 12bf70593 (90,000 iterations for 300 apps) is no longer needed (6.5) |

Concepts the first version of this design had and that are cut, with the
reason, are listed in 15.4.

## 5. Keys and records

### 5.1 Keys

```c
/* gs-app-key.h
 *
 * A key is the app's complete unique ID ("scope/bundle-kind/origin/id/branch",
 * the string gs_app_get_unique_id() builds) as a GRefString interned with
 * g_ref_string_new_intern(). Two keys are equal if and only if their pointers
 * are equal. Interning is safe from any thread. A key has no wildcard parts.
 */
GRefString	*gs_app_key_new		(AsComponentScope	 scope,
					 AsBundleKind		 bundle_kind,
					 const gchar		*origin,
					 const gchar		*id,
					 const gchar		*branch);
GRefString	*gs_app_key_for_app	(GsApp			*app);	/* NULL for a wildcard */
```

There is no key type of its own: a `GRefString` is refcounted, immutable
and hashable with `g_direct_hash`. Wildcard apps (`GS_APP_QUIRK_IS_WILDCARD`)
are requests, not apps; the list jobs already resolve them before they
return, so they never get a key.

**A key is stable for the life of an object.** A unique ID changes when a
refine fills in the origin, branch, bundle kind or scope, and a `GsApp`
notifies none of those. So the key of an object is its unique ID when its
key is first asked for (`gs_app_key_for_app()`, kept on the object), and
it does not change after that: the object's facts, jobs and icons go on
being posted under it, and a handle never has to follow its app to
another key. A new object takes the key of its unique ID at that time, so
objects with the same unique ID, as the AppStream and Flatpak plugins
make for one app, still share a key.

The price: an object first seen with parts of its unique ID unknown (a
list's app without its branch yet, a file or URL opened) keeps that key,
and if another object already holds the complete unique ID as its key,
the app is split across two keys. Each key gets its own facts from its own
object, so both converge on the next refine or lookup, but a transient
state (an install's progress) shows only under the key its job runs on.
Until 2026-10 the store
forwarded the old key to the new one instead (`KEY_MOVED`, a forwards
table in the state and `GsAppHandle:moved-to`); the owner chose the split
over that machinery.

### 5.2 Records

```c
typedef enum {
	GS_PROVENANCE_CARRIED,		/* on an object a list or plain refine returned */
	GS_PROVENANCE_LOOKUP,		/* a refine with GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE */
	GS_PROVENANCE_OPERATION,	/* an operation reported it */
} GsProvenance;

/* Small; replaced by every operation and every lookup. */
typedef struct {
	gatomicrefcount	 ref_count;
	guint32		 gen;		/* the source's install generation it was read at */
	GsProvenance	 provenance;
	GsAppState	 presence;	/* INSTALLED, AVAILABLE, UPDATABLE, ...; never a transient state */
	GRefString	*version;
	GRefString	*update_version;
	GsAppUpdateUrgency urgency;
	guint64		 size_installed;
	guint64		 size_download;
} GsAppInstall;

/* Large; replaced when the source's metadata changes or new fields arrive. */
typedef struct {
	gatomicrefcount	 ref_count;
	guint32		 gen;		/* the source's metadata generation */
	GRefString	*name, *summary, *developer, *origin_ui, *license;
	gchar		*description;
	GPtrArray	*icons;		/* GIcon, shared, never modified */
	GPtrArray	*screenshots;
	GsAppPermissions *permissions;	/* sealed */
	GPtrArray	*addons, *related;	/* keys, never objects */
	GRefString	*runtime;	/* key, nullable */
	gint		 rating;	/* from the review ratings, -1 if unknown */
	GPtrArray	*relations;	/* AsRelation, shared, never modified */
	AsContentRating	*content_rating;
	GPtrArray	*urls;		/* by AsUrlKind, each nullable */
	/* ... the other fields a view reads today through GsApp getters */
} GsAppMeta;

typedef struct {
	gatomicrefcount	 ref_count;
	GRefString	*key;
	AsComponentKind	 kind;
	GsPluginRefineRequireFlags have;	/* which fields have been read */
	GsAppMeta	*meta;
	GsAppInstall	*install;	/* NULL until something reported presence */
} GsAppRecord;
```

Rules:

- **Immutable after publishing.** A record and its parts are built by the
  reducer on the main thread, or by a snapshot on a worker (7.1), and never
  written again. None of these types has a mutex.
- **Copy-on-write, two parts.** An operation or a lookup replaces the
  install part: a new top-level struct (about 40 bytes) and a new install
  part (about 60 bytes). The metadata part, with its strings, icons and
  screenshots, is shared by reference. A split into more parts would save
  nothing measurable: new metadata arrives about once per app per session.
- **Relations are keys.** Runtime, addons and related apps refer to keys,
  resolved through the store when shown. There is no object graph between
  apps.
- **Missing is not unknown.** `have` says which fields were read. A part
  is *fresh* if its generation equals the source's current one and *stale*
  otherwise. Views show stale data until fresh data replaces it.
- **Transient states are not stored.** `INSTALLING`, `REMOVING`,
  `QUEUED_FOR_INSTALL` and `DOWNLOADING` are derived from the job table
  (8.4). A snapshot never copies them into `presence`.

`GsAppRecord` is a boxed type, not a GObject: it has no properties to set,
no signals, and no identity beyond its content. The GObject widgets see is
the handle (9.3).

### 5.3 Generations and precedence

```c
typedef struct {
	guint32	meta;		/* the source's metadata changed */
	guint32	install;	/* the installation changed or an operation on it finished */
} GsGens;			/* one per source: a plugin, and per installation for Flatpak */
```

- Only the reducer increases a generation: `meta` on `SOURCE_CHANGED
  (meta)`, `install` on `SOURCE_CHANGED (install)` and on every
  `JOB_OP_DONE` for that source.
- Every job is dispatched with the generations current at dispatch time,
  and everything it posts carries them. The reducer drops install facts
  older than the current install generation. This closes R6 for every
  object, not only the two the point fixes correct: a refine that read the
  installed refs before an uninstall finished carries the old generation
  and loses.
- Between facts of the same generation, provenance decides: `OPERATION`
  beats `LOOKUP` beats `CARRIED`. And `CARRIED` presence, the state a
  plugin left on its cached object (which property 2 says may be stale),
  never replaces a `LOOKUP` or `OPERATION` presence at any generation; it
  only fills an empty install part or replaces another `CARRIED` one.
- Except for updates, which only a list of updates or an operation
  knows: a lookup the store asks for (a refine with `LOOKUP_STATE`) tells
  installed from not installed, not whether an update is available
  (Flatpak's reads the installed ref, not the remote), and its install
  part says so (`update_unknown`). While the `is-for-update` result names
  the key, such a lookup does not replace an update presence; the list
  decides, as upstream's refines leave an app's update state to its list.
  A key which leaves the list is looked up again, and then the lookup
  applies. An update listed at the generation of such a lookup, or a
  newer one, refines what it found installed. The end of an operation job
  the store did not observe still looks its apps up with full authority.
  Without this, the lookup the reducer asks for when a key enters
  `is-for-update` at a newer generation took the update out again at once
  (fork issue #66).
- So a stale install part is refreshed by a lookup, never by a list. The
  reducer asks for the lookups: for the keys views watch when their
  source's installation changed otherwise than by an operation of the
  application (stage 6, 13), and for a key that enters or leaves an
  `is-installed` or `is-for-update` result at a newer generation.
- A plugin posts `SOURCE_CHANGED` only after its own caches reflect the
  change. That is already the order in `gs_flatpak_claim_changed_idle_cb()`
  (invalidate, then reload); it becomes the documented rule.
- A change of the installation which an operation of the application made
  does not load the Installed and Updates lists again: the operation
  applied it to them (9.5). A plugin often reports it after the job
  ended, from an idle (the dummy plugin's reload, Flatpak's after its
  busy period), so the reducer attributes it by generation, not by time.
  Every change request (`gs_plugin_reload()`, `gs_plugin_updates_changed()`,
  `gs_plugin_repository_changed()`) takes a serial from one counter of all
  plugins, and requests made while an emission is pending join it.
  `JOB_FINISHED` carries the counter at the job's end and `SOURCE_CHANGED`
  the serial of the request it reports; the reducer keeps, per source, the
  serial at the end of its last job whose operation started. A report of
  a request made by then is the operation's, however late it comes; one
  made after it, or of an unknown request (serial 0), is another's, as
  another program installing an app, and loads the lists again. This is
  one number per source, so nothing waits to be consumed; a check for
  updates starting drops them all, as what it finds is no operation's.
- An operation changes the installation, not the catalogues. A plugin's
  reload carries both, as `gs_plugin_reload()` cannot say which changed,
  so the reducer takes a change it attributes to an operation as one of
  the installation only: it bumps no metadata generation, no need goes
  stale, and no result which selects by the catalogues alone (a search, a
  category) is loaded again. The details page shows the operation's app
  from its own lookup and refresh at the end of the operation. Accepted
  lag, until the next change of the metadata: what a plugin reads anew
  from the installed app's own metadata in that reload, as the AppStream
  plugin merging its installed metainfo.

There is no remote generation. The remote refs cache (01-F3) is Flatpak's
internal cache and gets its fixes inside the plugin (14.2).

## 6. The store

### 6.1 State

```c
/* lib/gs-state.c, abridged */
struct _GsState {
	GHashTable	*records;	/* GRefString key → GsAppRecord */
	GArray		*sources;	/* GsSourceId → GsGens */
	GHashTable	*jobs;		/* job id → GsJobRecord (8.1) */
	GHashTable	*requests[GS_REQUEST_KIND_LAST];	/* per kind, key → GsRequest:
					 * result sets, needs, loads (6.7) */
	GHashTable	*op_ends;	/* source → the change serial at its last operation's end (5.3) */
	GHashTable	*upgrades;	/* the keys of downloaded distro upgrades (8.4) */
	gboolean	 online;
	gboolean	 metered;
	guint64		 version;	/* increases with every commit */
};
```

The environment is the network: online and metered. The filters are
part of the queries (9.1), and whether an app can be launched is read
where it is shown (8.4).

The containers are mutated in place, but only by `gs_state_apply()` on the
main thread between frames. The values in them are immutable. A persistent
map would make the whole state one value, but no reader needs an old
version of the whole map, and the owner's rules exclude copying it.
Workers never see the containers.

How the core rules are held, without machinery:

- `gs_store_flush()`, which reduces and applies, and the store's other
  main-thread calls (handles, watches, binding) start with
  `g_assert (g_main_context_is_owner (g_main_context_default ()))`.
  A write from a worker fails at once in every test run.
- Records and their parts have no setters. Everything outside the reducer
  gets them as `const` pointers; the reducer builds new ones and publishes
  them through the patch.
- The reducer and the derived values do no I/O and call no plugin. That is
  a convention checked in review, and the tests catch a break: they run
  without a main loop, a plugin or a display.

The plugins' own `GsApp` objects, which the store hands back to a plugin
when it runs a job for a key, live in a separate main-thread table in
`GsStore` (7.1), not in the state: they are plugin working objects, not
app state.

### 6.2 Messages and the reducer

A message is a tagged struct: its type (section 16), the source, the
generations the job was dispatched with, and a union of payloads.

```c
/* Pure: reads @state, writes @patch. No I/O, no plugin calls, no signals. */
void	gs_reduce	(const GsState	*state,
			 const GsMsg	*msg,
			 GsPatch	*patch);
```

A patch holds replaced records, result sets and jobs, bumped generations,
and commands. Later messages of the same batch read through the patch
(`gs_patch_lookup_record (patch, state, key)`), so a batch reduces exactly
as if each message had been committed alone.

```c
static void
reduce_facts (const GsState    *state,
	      const GsFactsMsg *msg,
	      GsPatch          *patch)
{
	const GsGens *current = gs_state_get_gens (state, msg->source);

	for (guint i = 0; i < msg->facts->len; i++) {
		GsAppFacts *facts = g_ptr_array_index (msg->facts, i);
		const GsAppRecord *old = gs_patch_lookup_record (patch, state, facts->key);
		g_autoptr(GsAppRecord) merged = NULL;

		/* drops parts older than @current, applies quality and
		 * provenance rules, shares the untouched part; returns a new
		 * reference to @old if nothing changed */
		merged = gs_app_record_merge (old, facts, current);
		if (merged == old)
			continue;

		gs_patch_set_record (patch, g_steal_pointer (&merged));
	}
}
```

The merge rules are the ones GsApp has today (`GsAppQuality` for name,
summary, description and license; "first wins" for lists), moved into one
pure function. A table test pins today's behaviour before anything reads
the store.

### 6.3 Posting from any thread

`gs_store_post (store, msg)` is thread-safe and takes ownership of the
message. The inbox is the store's `GMutex`, a `GQueue` and a `GSource`
whose ready time is set to 0 on the first post after a flush. The source
only asks for a flush, which the shell ties to a frame (6.4). Nothing is
coalesced: every message is reduced, in the order it was posted, and a
burst of progress costs one commit per frame, not one per message.

User intents come from event handlers on the main thread and go through
the same inbox (`gs_store_post_intent_for_apps()`, 8.2), so every change
takes one path.

### 6.4 Commits are tied to the frame clock

```c
/* src/gs-shell.c, the store's scheduler (gs_store_set_scheduler()) */
static void
gs_shell_store_schedule_cb (GsStore  *store,
			    gpointer  user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	if (!gtk_widget_get_mapped (GTK_WIDGET (shell)) ||
	    gs_shell_get_mode (shell) == GS_SHELL_MODE_LOADING ||
	    gs_shell_is_suspended (shell)) {
		gs_store_flush (store);
		return;
	}
	if (shell->store_tick_id != 0)
		return;
	shell->store_tick_id = gtk_widget_add_tick_callback (GTK_WIDGET (shell), gs_shell_store_tick_cb, NULL, NULL);
}

/* lib/gs-store.c, abridged */
void
gs_store_flush (GsStore *self)
{
	/* take every message out of the inbox, under the lock */

	for (guint i = 0; i < msgs->len; i++)
		gs_reduce (self->state, g_ptr_array_index (msgs, i), self->patch);
	changes = gs_state_apply (self->state, self->patch);

	update_handles (self, changes);		/* notify, frozen per handle */
	update_result_refs (self, changes);

	run_loads (self, commit.commands);	/* the views' watched loads */
	g_signal_emit (self, signals[SIGNAL_COMMITTED], 0, &commit);

	drop_unwatched_specs (self);
	prune_objects (self);
}
```

The tick callback (`gtk_widget_add_tick_callback()` on the main window) is
added when the inbox becomes non-empty and removes itself, so an idle app
does not keep the frame clock running. It runs in the update phase, after
input and before layout and paint, so everything reduced in a tick is drawn
in the same frame. The models and the runner follow the commit through
`GsStore::committed`: each `GsQueryView` applies the keyed diff to its
model (9.2), and the runner (`GsStoreRunner`) runs the commands. Without
a mapped window (`--gapplication-service`), and while the loading page is
shown, the store flushes at once, from the inbox source at
`G_PRIORITY_DEFAULT`. So it does while the compositor suspends the window
(`GDK_TOPLEVEL_STATE_SUSPENDED`): a window the user cannot see, on
another workspace or minimized, gets no frames, and the loads, the queued
operations and the notifications must not wait until it is shown again.
A tick asked for before the window was suspended is replaced by a flush
when the state changes.

There is no time budget per flush. A budget can split a batch but not a
message, and the largest cost, the 763 keys of Games, arrives as one result
message. "Games first time: longest frame" gates it; if that metric fails,
the list job posts its result in chunks.

### 6.5 Derived values and memoisation

Derived values are pure functions of the record, the key's active job and
the environment: the state a button shows, the progress, whether the
details page offers Install, Cancel, Open or Remove, whether Cancel is
sensitive, whether Open is possible. They cost a few comparisons each, so
they are computed on every commit for the handles whose record or job
changed, and not memoised. A handle keeps the last values it notified, so
it emits `notify` only for values that differ.

Memoisation is used where a cost was measured:

- **Sort keys.** 94a9e1edf measured collating the name on every compare.
  `GsSortKeys` (`lib/gs-app-record.c`) keeps the collated name per key
  and builds it again only when the record's name changed. The
  Installed, Updates and Category pages use it.
- **The origin index.** 12bf70593 measured 90,000 iterations for 300 apps.
  No page builds it any more: `GsAppFuzzyIndex` in `src/gs-common.c` has
  no caller.
- **Search match values**, computed by the search job today, stay where
  they are.

### 6.6 What a view needs: `need`

A view does not start refines. It watches what it needs:

```c
/* Main thread. Every watch needs one unwatch with the same arguments. */
void	gs_store_watch_need	(GsStore *self, GRefString *key, GsApp *app,
				 GsPluginRefineRequireFlags flags);
void	gs_store_unwatch_need	(GsStore *self, GRefString *key, GsPluginRefineRequireFlags flags);
GsNeedStatus	gs_app_handle_get_need_status	(GsAppHandle *self, GsPluginRefineRequireFlags flags);
```

The reducer drops what is already fresh or in flight at the current
generation, and merges the rest per key into one refine command per
flush, of all the fields asked for. The only view which watches needs is
the details page, for its subject (the fields the slow refine fetches
today: permissions, sizes, addons, related, runtime, reviews), so the
runner refines interactively. The lookups of 5.3 and 8.4 (after an
operation, at the end of a job) are not needs: the reducer asks for them
as `GS_COMMAND_LOOKUP_STATE`.

Lists keep their own refine flags, `REFINE_AS_NEEDED` and the search
presort as they are: those carry the measured startup and search numbers
(07d8019c3, 6d74b9c0a), and a tile already gets its data from the list.
A refine that is already queued when a view stops watching finishes and
its facts land in the store, where they are correct and cheap to keep
(R10).

**What the state keeps per key.** The record holds only some fields
(`GS_APP_RECORD_FIELDS`): the reviews, the history, the URLs or the setup
action are never in it. So the state keeps a need entry per key a need
asked for (`GsNeedEntry`, a request of kind `NEED`, 6.7): the fields a
refine read since the entry was last stale, the refines which run, and
the needs views watch. The entry
goes stale when a source's metadata changes or an operation on the key
ends; a need is fresh if the record and the entry have its fields between
them. A refine asked for a need is tagged with its serial, and the loader
posts its end after its facts (`NEED (done)`); the runner posts it when it
has no object to refine. Only that end takes the refine off the running
ones, so one which failed does not block the need, and a list which read
the key meanwhile does not end it. An entry no view watches is dropped
once what it read is stale.

The reducer asks for a watched need again whenever it goes stale: one refine of it at a time, one more
after it if it went stale meanwhile, none after one which failed until it
goes stale again. Needs of a key which go stale together are refined
together. The handle holds the entry (`GsAppHandle:need`, notified in the
commit which replaced it), and says the status of the fields a view needs:
`NEVER`, `LOADING` (the first refine runs), `READY`, `REFRESHING` (stale,
a refine runs; what was read is shown meanwhile) or `FAILED`, as a result
set's status does (9.5).

### 6.7 One table of requests

A view asks the store for three kinds of thing: the result set of a
query (9.1), the fields of an app (6.6) and a watched load, something it
loads itself which is not a list, as the overview's categories, the
distro upgrades or the repositories (9.5). Each is a request
(`GsRequest`), and the state keeps one table of them, found by kind and
key. The table has a part per kind, so that a pass over the queries or
the loads never walks the needs, of which there is one per app shown:

```c
struct _GsRequest {
	GsRequestKind	 kind;		/* QUERY, NEED or LOAD */
	GRefString	*key;		/* interned: the query's, the app's, the view's name */
	GsSourceChanged	 deps;		/* the generations its answer can change with */
	GsGens		 gens;		/* the sums of the generations its answer read */
	guint		 serial;	/* increases when what it read changed otherwise */
	guint		 answered_serial;
	guint		 n_running;	/* jobs dispatched and not ended */
	guint		 n_watchers[GS_QUERY_PRIORITY_LAST];
	guint64		 last_used;
	guint		 loaded : 1, failed : 1, requested : 1, rerun : 1, forced : 1;
	union {
		struct { GPtrArray *keys; GHashTable *alternates; ... };	/* QUERY */
		struct { answered, ever, failed_fields, stale, running, watches };	/* NEED */
		struct { GRefString *subject; GsGens started_gens; ... };	/* LOAD */
	};
};
```

What every kind shares is reduced once:

- **Staleness.** A request is stale if it was never answered, if its
  answer read a generation older than the sums of the sources' current
  ones in a part it depends on (`deps`), or if its `serial` passed the
  one its answer started at: the end of an operation on its app, or an
  invalidation of a load, increases it.
- **Watching.** Views count per priority; a need entry counts its
  watches (6.6). A watch asks for a stale
  request nothing runs for; one asked for at a lower priority which did
  not start is asked for again at the view's; an unwatch keeps the
  answer.
- **Rerun.** A change asks again for every watched request it made
  stale, and marks one which runs to run once more after it ended: a
  burst of changes during a run costs one more run. A run which failed is
  tried again only after a change.
- **The batch.** A second ask of the same request in one batch merges
  into the first command, at the higher priority (and, for a need, with
  the union of the fields).
- **Pruning.** What no view watches and nothing runs for may be dropped,
  by kind: up to `GS_STATE_MAX_UNWATCHED_RESULTS` result sets stay, the
  least recently used dropped first, and none while no window is shown
  (`SHOWN`); a need entry goes once what it read is stale; a load only
  when its view removes it.

Only what a kind answers is its own: a result set's keys, duplicate
groups and truncation; a need's fields read, its refines and its
watches, which are per field (6.6) and so go stale by an event rather
than by a comparison of generations; a load's subject and what the load
which runs started at. The changeset lists the requests a commit
replaced or removed (`gs_changeset_has_request()`).

## 7. The plugin boundary

### 7.1 Plugins keep their objects

Plugins are the edge of the system and most of their code is sound. They
keep `GsApp` as their working object, their caches and their vfunc
signatures. What changes is what the job classes do with the objects at
the end of a job, and that no page ever reads one again.

- **The plugin object table.** `GsStore` keeps, on the main thread, a
  `GHashTable` from key to the `GsApp` a plugin last returned for that key.
  When the store runs a job for a key (a refine, an operation), it passes
  that object, exactly as a page passes its object today. Views never read
  it, and never note one into it themselves: a view whose object a job is
  to run on hands it to the call which asks for the job,
  `gs_store_post_intent_for_apps()` for an operation and
  `gs_store_watch_need()` for the refines of a need, which note it before
  they post.
- **Snapshots at the end of a job.** The 17 job classes keep their
  fan-out, merging, deduplication and filtering. At their end they call
  `gs_app_snapshot_facts()` for each result on the worker, which takes the
  object's lock once and copies a consistent set of fields, and post one
  `FACTS` message (and, for a list, one `RESULT` with the keys) stamped
  with the generations the job was dispatched with. A caller of the job
  still gets its `GsAppList`, as the shell search provider and the page
  jobs (file to app, URL to app) do, so the adapter is permanent code, not
  a bridge. The plugin object
  table remembers which metadata generation and fields it was sent from
  the object it holds, so a list that returns the same object again, at
  that generation and with no new fields, sends only its install part.
- **Provenance.** A snapshot's presence is `CARRIED`, unless the job was a
  refine with `GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE`, which makes it
  `LOOKUP`.

```c
/* lib/gs-app.c. Takes the app's lock once; the result shares no mutable
 * memory with @app. Transient states are not copied into presence. */
GsAppFacts	*gs_app_snapshot_facts	(GsApp				*app,
					 GsPluginRefineRequireFlags	 fields,
					 GsSourceId			 source,
					 const GsGens			*gens,
					 GsProvenance			 provenance);
```

### 7.2 A lookup really looks up

Property 2 is the rule "refine looks the state up only when it is
`UNKNOWN`" (`gs_flatpak_refine_app_state_internal()`). The Flatpak plugin
already has a parameter to bypass it, `force_state_update`, which its
end-of-job refines use. A new refine flag passes it through:

- `GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE`: look the install state up from
  the installation, whatever the object says. Flatpak maps it to
  `force_state_update`. Plugins with the same "only when unknown" rule
  (stage 2 audits AppStream, PackageKit and rpm-ostree for it) honour it;
  a plugin that sets the state on every refine needs no change.

With this flag and the precedence rule, a plugin object whose state went
stale, or was written by a refine that lost R6's race, can no longer reach
a view: a list carries its state as `CARRIED`, which cannot overwrite an
operation's result, and the next lookup ignores it. No `GsApp` is copied
for this (15.3 says why the first version's copies were dropped).

### 7.3 Operations are observed, on their own thread

An operation job (install, update, uninstall, the downloads of updates
and of a distro upgrade, the preparation of an upgrade's install) runs
on the plugin's objects as before, so the plugin's
caches stay updated by the operation, as they are now. Before calling the
plugin, the job registers an observer on each of its objects:

```c
/* lib/gs-app.c. The observer binds to the thread that sets the object's first
 * transient state (INSTALLING, REMOVING, DOWNLOADING), which is the thread the
 * plugin runs the operation on; a refine never sets a transient state. From
 * then on it is called from gs_app_set_state() and gs_app_set_progress() only
 * on that thread. Writes from any other thread are not operation reports. */
void	gs_app_set_operation_observer	(GsApp			*app,
					 GsOperationObserver	*observer);
```

- The observer turns `INSTALLING`, `REMOVING`, `DOWNLOADING` into
  `JOB_OP_STARTED`, a progress change into `JOB_PROGRESS`, and a final
  state into `JOB_OP_DONE` with a snapshot taken right then, provenance
  `OPERATION`. An uninstall that sets `UNKNOWN` posts presence unknown
  (8.4).
- The Flatpak transaction's handlers run on the thread that called
  `flatpak_transaction_run()`, the long running worker, so the observer
  sees them as they happen, including `operation-done` (R12), without any
  code of ours running inside libflatpak's signal emission. The
  transaction code itself is unchanged.
- The thread check is what makes the plugin's shared objects safe to
  observe: a refine on the main worker writing to the same object is not
  mistaken for the operation.
- Related refs the transaction pulls in (a runtime, the app of an updated
  extension) are not the job's objects and are not observed. At
  `JOB_FINISHED` the reducer posts a lookup for every key of the job whose
  operation did not report done, which covers them and
  `set_skipped_related_apps_to_installed()`.

### 7.4 Vfuncs and signals

Signatures stay. What changes:

| Vfunc or signal | After |
|---|---|
| `refine_async` | unchanged; honours `LOOKUP_STATE` where the plugin had the "only when unknown" rule |
| `list_apps_async`, `file_to_app_async`, `url_to_app_async`, `list_distro_upgrades_async` | unchanged; the job's end posts `FACTS` and `RESULT` |
| install, update, uninstall and upgrade operations | unchanged; observed as in 7.3 |
| repository operations | unchanged; page jobs, not store jobs: the repository row refreshes when its job ends (stage 6) |
| `refresh_metadata_async` | unchanged; its end reaches the store through the plugin's `reload` |
| `reload` signal | posts `SOURCE_CHANGED (meta, install)` instead of fanning out to pages |
| `updates-changed` signal | posts `SOURCE_CHANGED (install)` |
| `repository-changed` | posts `SOURCE_CHANGED (install)`, which looks up the shown apps of the plugin; `gs_plugin_update_cache_state_for_repository()` is gone (6.3) |
| `reload` vfunc (AppStream and PackageKit set every cached app `UNKNOWN`, 01-S7, 02-S2) | the resets are gone (6.2): a refine looks up the states read before the plugin's last change (`gs_plugin_app_needs_state_lookup()`) |
| `basic_auth_start`, `ask_untrusted`, events, `setup`, `shutdown`, `adopt_app`, `launch` | unchanged |

### 7.5 Worker lanes and claims

A task on a `GsWorkerThread` cannot be interrupted once it runs, so an
interactive refine queued behind a long background list waits for it. The
workers of AppStream, Flatpak and rpm-ostree are made with
`gs_worker_thread_new_with_lanes()`: two threads and queues, the
interactive lane for tasks at `G_PRIORITY_DEFAULT` or higher and the
background lane for the rest, such as a prefetch or the list of updates
(`lib/gs-worker-thread.c`). The lanes run at the same time, so what their
tasks share must be thread-safe: the silo wrapper, the Flatpak
installations and the plugin cache already are. A task which changes an
object the other lane may change too, in steps which only hold together if
nothing else changes it in between, claims it first
(`gs_worker_thread_claim()`); a claim is per object and per thread, and
nests.

## 8. Operations

### 8.1 The job table

```c
typedef enum {
	GS_JOB_QUEUED_OFFLINE,	/* waits for the network; persisted */
	GS_JOB_WAITING,		/* behind another operation on the same installation */
	GS_JOB_RUNNING,
	GS_JOB_CANCELLING,
} GsJobStatus;			/* finished jobs leave the table */

typedef enum {
	GS_OP_PENDING,
	GS_OP_RUNNING,
	GS_OP_DONE_AWAITING_FACTS,	/* done, presence unknown: a lookup is on its way */
	GS_OP_DONE,
	GS_OP_FAILED,
} GsOpStatus;

typedef struct {
	gatomicrefcount	 ref_count;
	guint64		 id;
	GsJobKind	 kind;		/* install, uninstall, update, upgrade download,
					 * update download, upgrade trigger */
	GsJobStatus	 status;
	guint		 source;	/* the source it runs on; 0 if unknown */
	gboolean	 finished;	/* the loader job ended; kept while a lookup is on its way */
	GPtrArray	*keys;		/* what the user asked for */
	GHashTable	*ops;		/* key → GsOpState: status, type, progress (unknown at start) */
} GsJobRecord;
```

The job's `GCancellable` is held by the runner while the loader job
runs, never by a page or an app.

Job records are immutable like app records; a progress message replaces
one (a few dozen bytes). Only operations are jobs. Refines and lists are
not in the table, so they cannot make an app look busy; that is R1 by
construction, where the job manager tracked every job and the details page
had to guess which ones meant "busy".

What a kind does is a property of the kind, next to the operation type
it shows (`gs_op_type_for_job_kind()`): `gs_job_kind_changes_installation()`
says whether its end changes the membership of the live results (9.1).
Install, uninstall and update do; a download of updates or of a distro
upgrade, and the preparation of an upgrade's install, only prepare a later
change, and a distro upgrade is no app of the installation: their end
keeps the live results as they were, and current.

How a job ended reaches the views with the commit of its `JOB_FINISHED`,
as the job may be gone from the table by then: the changeset lists a
`GsJobEnd` per job which ended (`GsChangeset.ended`), with its kind, its
keys, the outcome (ok, cancelled, failed), the error and the loader's job,
which the error is claimed with. A page which shows the end of an
operation, as the updates section does for its Update All and its
download and the updates page for the upgrade's jobs, reads it from
`committed`; none sniffs the loader's `operation-finished` by job type.

### 8.2 Intents

`gs_page_install_app()`, `gs_page_update_app()` and `gs_page_remove_app()`
in `gs-page.c` are the entry points every page uses, and they post
intents. Every intent for apps goes through one store call, which notes each
object as the one its job runs on (7.1) and posts the keys:

```c
guint64		 gs_store_post_intent_for_apps	(GsStore *self, GsIntentKind kind,
						 GsApp * const *apps, guint n_apps);
```

It returns the id of the job the intent makes, which the store chooses
when it posts the intent and carries on it, so a view which follows its
job, as the updates section follows its Update All and its downloads,
knows the job without a flush and without searching the table. The
reducer gives the job that id; it chooses one itself only for an intent
posted without one, as the unit tests post them. An intent whose keys all
have a job already makes none: the commit lists its id in
`GsChangeset.refused`, and the view stops following it.

| Intent | Reducer |
|---|---|
| `INSTALL (keys)` | at most one active job per key: a key already in one is left out (R3). Network down and the source needs it: `QUEUED_OFFLINE` plus a command to persist the queue. Otherwise `WAITING` or `RUNNING` by the installation's current job |
| `UNINSTALL (keys)` | a `QUEUED_OFFLINE` or `WAITING` job for the key is removed (R2); otherwise a new job as above |
| `UPDATE (keys or all)` | keys already in an active job are left out |
| `DOWNLOAD_UPDATES (keys)` | as `UPDATE`; the job downloads the updates for a later install (`GS_JOB_KIND_UPDATE_DOWNLOAD`) |
| `DOWNLOAD_UPGRADE (key)`, `TRIGGER_UPGRADE (key)` | the download of a distro upgrade, and the preparation of a downloaded one's install, which the reboot does (`GS_JOB_KIND_UPGRADE_DOWNLOAD`, `GS_JOB_KIND_UPGRADE_TRIGGER`) |
| `CANCEL (job id)` | `QUEUED_OFFLINE` or `WAITING`: removed. `RUNNING`: `CANCELLING` and a command to cancel the job's `GCancellable`. By job id, so it works whatever object a page shows (the unfixed case in the races notes) |
| environment: network back | each `QUEUED_OFFLINE` job moves to `WAITING` once; there is no second path that could start it again (R3) |

A command runs the existing loader job with the plugin objects of its
keys. Operations on one installation stay serial, as the long running
worker makes them today; the difference is that a waiting operation is
visible in the table and shows as "Pending".

### 8.3 Cancellation

- Cancelling is an intent. The reducer marks the job `CANCELLING`, the
  command cancels its `GCancellable`, the plugin returns, `JOB_FINISHED
  (cancelled)` removes it.
- An operation that completed before the cancel reached it still reports
  `JOB_OP_DONE`, and the reducer applies it. Only progress from a
  `CANCELLING` job is dropped.
- A page never cancels a refine (6.6).

### 8.4 Derived state

```c
GsAppState
gs_compute_state (const GsAppRecord *record,
		  const GsJobRecord *job,	/* the active job for this key, nullable */
		  const GsOpState   *op)
{
	if (job != NULL && op != NULL) {
		switch (job->status) {
		case GS_JOB_QUEUED_OFFLINE:
			return GS_APP_STATE_QUEUED_FOR_INSTALL;
		case GS_JOB_WAITING:
		case GS_JOB_RUNNING:
		case GS_JOB_CANCELLING:
			if (op->status == GS_OP_DONE || op->status == GS_OP_FAILED)
				break;
			return gs_op_type_to_state (op->type);	/* INSTALLING, REMOVING, DOWNLOADING */
		default:
			break;
		}
	}

	if (record == NULL || record->install == NULL)
		return GS_APP_STATE_UNKNOWN;

	return record->install->presence;
}
```

An uninstall knows the app is gone but not whether it can be installed
again ("we don't actually know if this app is re-installable",
`_transaction_operation_done()`). So `JOB_OP_DONE` with presence unknown
marks the operation `DONE_AWAITING_FACTS` and asks for a lookup (`GS_COMMAND_LOOKUP_STATE`).
That status is not one of the two the function treats as finished, so the
uninstall's own state and its indeterminate progress stay until the lookup
lands: the header is never empty (R7, invariant I2), and Install appears in
the frame the lookup is applied. The pending action, the offered buttons,
whether Cancel is sensitive and the progress value are computed the same
way. Nothing writes `INSTALLING` or `REMOVING`, nothing can be left in a
helper state, and there is nothing to recover.

An upgrade whose install is being prepared shows `PENDING_INSTALL` while
its job runs, whatever state the plugin passes through meanwhile: the
banner shows it pending, with Cancel, as the plugins set it for that time.
The page needs no flag of its own for it.

A downloaded distro upgrade is out of date once the updates change, as it
may lack what they bring: when the keys of the live result of the updates
change, the reducer reports every downloaded upgrade available again, as
an operation would (provenance `OPERATION`, so a later list carrying the
plugin's stale presence does not undo it). The reducer does not guess
which records are downloaded upgrades from their shape: the state keeps
the keys whose `GS_JOB_KIND_UPGRADE_DOWNLOAD` job reported its operation
done, and the keys the list of the distro upgrades reports updatable, as
it reports an upgrade a previous run of the application downloaded (the
loader flags the `FACTS` of that job, `facts.upgrades`; not while the
record keeps another presence, as after a reset). It drops a key when the
preparation of its install is done, when the reset or anything else gives
it a presence other than updatable (a lookup which finds it available),
or when the updates reset it. The keys
sit beside the records, so the records stay shared. One on which a job
runs is left to the job's end. The page is not involved. The reducer also
asks the runner to set the plugin's object available
(`GS_COMMAND_RESET_UPGRADE`): a plugin recovers the object's state after
a failed or cancelled download, and must not recover the stale one, which
its observer would report as the download's end.

An uninstall which is done keeps showing until its job ends, whether or
not the lookup landed (`gs_job_record_op_shows()`). Flatpak reports the
app's own ref removed long before it is done with the app: it removes the
related refs after it, prunes the repository, and the plugin refreshes and
refines the app. Showing Install at the operation's end made the uninstall
impossible to watch and said the app was gone before it was. So the app
shows `REMOVING`, with no progress, and the Installed page keeps it among
the apps being removed, until `JOB_FINISHED`. When several jobs have the
app, an operation still to come is the one it shows, before one which is
done: an install asked for while an uninstall job ends shows as pending.

Open is offered when the system's app info knows the desktop file. The
details page reads it when it draws its buttons
(`gs_details_page_get_launch_state()`) and draws them again on the
`GAppInfoMonitor`'s `changed`; it is not store state. The header shows
Open insensitive until then: one sensitivity change, no layout change,
and no wait in the progress logic (R13, without 9ce3b3533).

### 8.5 The offline install queue

It was the loader's `pending_apps` list, a file, and state writes on
the main thread; dequeuing was by object pointer, so another object of the
same app was not dequeued (audit 01, cache 26). Now it is the
`QUEUED_OFFLINE` jobs. A command writes the file
(`~/.cache/gnome-software/install-queue-keys`, one key per line) whenever
that subset changes; once the plugins are set up, the runner refines its
keys and they become `INSTALL` intents. The loader's old file is read
the same way once, then removed. Dequeuing is by key.
`gs_plugin_loader_get_pending()` and `pending-apps-changed` remain as views
of the job table: the apps of its install and uninstall jobs, and a commit
that added or removed one.

## 9. Lists and pages

### 9.1 One list model

`GsResultModel` implements `GListModel` over the keys of one stored
result set: the keys of a query (installed apps, updates, a search, a
category, an overview section, alternates, developer apps). It stores
keys, not items; `get_item()` calls the model's item function, which on
every page is `gs_store_handle_item_func()` or a wrapper of it, so the
items are the store's `GsAppHandle`s, and a model of 763 keys creates
handles only for the items GTK asks for. A `GsQueryView` watches the
query and changes the model's keys by the keyed diff (9.2).

- The free and verified filters are part of the query
  (`license-type`, `developer-verified-type`), so a filter change shows
  another result set, which keeps its keys while it loads (02-S20). The
  sort is the query's (`sort-func`), or the page's own over the keys a
  view without a model hands it.
- The reducer keeps installed and update results live without a query: a
  `JOB_OP_DONE` that installs a key adds it to a stored `is-installed`
  result, an uninstall removes it, an update removes it from
  `is-for-update`. A `SOURCE_CHANGED (install)` re-runs those queries for
  models that are shown (and marks the others stale) to catch changes made
  outside the app.
- A result depends on the generations that can change its keys
  (`gs_query_get_deps()`, from the query's key alone), and only those make
  it stale. Every result depends on the metadata; the install state only
  where a part of the key selects by it: the live results,
  `is-installed`, `is-for-update`, `is-historical-update`, the sources
  (`component-kinds` with `repository`), `license-type` (the free filter
  keeps installed non-free apps), `alternate-of`, `provides`,
  `provides-files`, a `filter` function (it may read anything) and any
  part the rule does not know. A category, a search, the featured,
  curated, recent and deployment sections and developer apps are not
  loaded again after an install.
- Which of a group of duplicates `PREFER_INSTALLED` keeps is derived, not
  loaded: the list job notes each kept app's duplicates
  (`gs_plugin_job_list_apps_get_dedupe_groups()`), the result keeps them
  as `alternates` (each key → the group's keys in priority order) with
  their records posted, and the reducer lists the first installed one,
  else the first, whenever a record's install state changes. The order
  and the truncation stay those of the load until the next one.
- Accepted lag, until the next metadata change: an app which enters or
  leaves a catalogue-selected result only with its install state, as one
  installed from a bundle or a `.flatpakref` without a catalogue entry
  (Flatpak merges installed desktop files into its silo), or one hidden
  unless installed (`HIDE_FROM_SEARCH`, `PARENTAL_FILTER`). Its tile shows
  the right state from its record; only its membership lags. With
  `REFINE_AS_NEEDED`, a duplicate beyond the refined batches is not noted.
- Sections (the Installed page's groups, the Updates page's sections) are
  `GtkFilterListModel`s over the one model, filtered by stable facts: kind,
  special kind, live or offline update. State is not a section criterion,
  except for the "In progress" group, which the owner keeps (15.2): it is
  derived from the job table.

### 9.2 The keyed diff

When a result set's keys change, the model emits the minimal set of
`items-changed`: one per contiguous run of removed keys and one per
contiguous run of added keys. A key that moved is removed and added again.
Keys are unique within a result (the job classes' deduplication already
guarantees it; GTK warns about duplicates).

```c
/* Pure part, tested on its own: turns @old and @new, arrays of unique
 * interned keys, into splices that transform one into the other. Keys that
 * are in both and keep their relative order (the longest increasing
 * subsequence of their new positions, taken in old order) stay; every
 * other key is removed or added. O(n log n). */
void	gs_key_diff	(GRefString	**old,
			 guint		  n_old,
			 GRefString	**new,
			 guint		  n_new,
			 GArray		 *splices);	/* GsSplice: position, removed, new_index, added */

```

The model applies the splices in order, each followed by its
`items-changed`; the diff orders them so that every position is valid
after the ones before.

Why several splices and not one: `GtkListView` and `GtkGridView` reuse the
widget of an item removed and added within one emission (`GtkListItemChange`
in `gtklistitemmanager.c`, GTK 4.24), but `GtkListBox` with
`gtk_list_box_bind_model()` destroys and creates a row for every item in a
changed range. A single splice from the first difference to the last would
rebuild every row in between on a boxed-list page. With minimal splices,
row creations equal keys that entered plus keys that moved, on every kind
of list, and no row-keeping helper for `GtkListBox` is needed. In sorted
lists (installed, updates) keys never move unless their sort key changed.

### 9.3 Handles: what widgets see

```c
#define GS_TYPE_APP_HANDLE (gs_app_handle_get_type ())
G_DECLARE_FINAL_TYPE (GsAppHandle, gs_app_handle, GS, APP_HANDLE, GObject)

GRefString		*gs_app_handle_get_key		(GsAppHandle *self);
const GsAppRecord	*gs_app_handle_get_record	(GsAppHandle *self);	/* current, borrowed */
GsAppState		 gs_app_handle_get_state	(GsAppHandle *self);	/* derived */
guint			 gs_app_handle_get_progress	(GsAppHandle *self);	/* derived */
GsAppActions		 gs_app_handle_get_actions	(GsAppHandle *self);	/* derived */
```

- The store keeps at most one handle per key, in a table of weak
  references, created on first request. Every model and page that shows an
  app gets the same handle.
- Properties are read-only (`G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY`):
  `key`, `name`, `summary`, `description`, `license`, `developer`,
  `origin-ui`, `icons`, `version`, `update-version`, the sizes, `state`,
  `progress`, `actions`, `kind`, `quirk`, `permissions`, `rating`,
  `relations`, `content-rating`, `urls` and `need`.
- On commit the store swaps the record pointer and emits `notify` only for
  properties whose part or derived value changed, inside one
  `g_object_freeze_notify()` and `g_object_thaw_notify()` pair. A state
  change and its progress arrive in the same frame, with the values they
  were committed with (01-F5).
- Handles live on the main thread only and are never passed to a worker.
  Widgets never write to a handle; a button dispatches an intent.
- The key of an object does not change while it lives (5.1), so a widget
  binds its handle once per object, with `gs_store_bind_handle()`, and
  again only when it is given another object. Widgets listen to the
  handle, never to the `GsApp`, which notifies nothing (stage 6, 13).
  While the store does not know an app, as in the dialogs which show apps
  no store knows, the handle's `_or_app()` readers show the object's own
  values, and the handle notifies once the store learns of the app.
  Every list, refine, file and URL job posts the apps it returns, and a
  refine for the addons posts the addons too.

### 9.4 Binding

- Low-frequency widgets (the details header, context bars, the Installed
  page's section headers) bind with `GtkExpression` or
  `g_object_bind_property()`.
- Hot paths (grid tiles and rows bound while scrolling) keep their current
  `set_app()` shape: one function that reads the record and sets labels
  directly, plus one `notify` handler. Several expression watches per bind
  cost more than the scroll budget allows (a8f9b7122 cut the slowest frames
  from 16 ms to about 12 ms by avoiding unbind work). Reading a record
  takes no lock, where the GsApp getters take the app's mutex once per
  field.
- A tile posts nothing in `bind` and releases nothing in `unbind`: a
  stale install part is looked up by the reducer (5.3), not by the
  tile.
- The icon downloader stays as it is, queued by the tile's `bind`
  (3dc123bd3); when the icons of an app become available, downloaded or
  with nothing to download, it posts `ICON_READY (key)`. The reducer
  changes nothing of the state; the commit's changeset lists the key in
  `icons`, and its handle notifies `icons`. The tiles read the icon and
  its download state off the object when they draw.

### 9.5 Each page

A result set has a status (`GsResultStatus`): `LOADING` (first load),
`READY`, `REFRESHING` (a newer generation is being fetched; the old keys
are still shown), `FAILED`. A query the store has no result set for was
never asked for, or was dropped, and a view shows it as `LOADING`. Only
`LOADING` shows a spinner, after a short delay, as the search page
did before. No page has a `reload` vfunc, a load
function, `waiting`, `action_cnt`, `loading_*` flags or stamps.

| Page | Models and derived values | What it no longer does |
|---|---|---|
| Details | one handle; watched queries for the alternates and the developer apps (a result model for the latter); the addons and reviews read from the store's object of its key when its needs arrive; derived header actions and context bars; watched needs. It shows as soon as the record has what a tile shows, which the clicked tile already had | stage 1 and 2 loads, the slow refine and its cancellable, the remembered unique ID (9aa3735b5), switching to another GsApp from the alternates callback, the per-notify `refresh_all()` idles (02-S12), the full reload on "back" (02-S11), the reload after an install (02-S14) |
| Installed | `is-installed` model, sections by stable facts; sort keys memoised | clearing rows and the spinner on reload (02-S1), unrevealed rows (02-S2), `waiting` (02-S5), the keep-row-while-unknown and reload-after-invalidation fixes, the per-row sort key qdata |
| Updates | `is-for-update` model, sections by kind and live or offline; distro upgrade and OS update from their result sets | both reload paths, the 6 s rule, `action_cnt`, the ignore-reload-during-update fix, section rebuilds (02-S6, S8) |
| Search | model of the `keywords` query, sorted by match value; "more results" from the result's truncated flag | re-searching on every reload, list rebuilds (02-S15), stale results while hidden (01, cache 15) |
| Category | models for the featured subcategory and the category | `CachedCategory` and its invalidation rules, `same_apps()`, tiles bound to old objects (01, cache 14) |
| Overview | models for the featured, curated, recent and deployment-featured queries; the carousel is a view of the featured model | five list jobs per reload, `loading_*`, the `empty` reset (02-S17), rebuilt sections |

The update monitor lists with the Updates page's query and reuses a
current result instead of listing updates itself (at startup the same
query used to run twice, audit 02, 1.5). The shell search provider still
runs its own list job and keeps the list it returns; like every list
job, it also posts its result to the store.

### 9.6 Leaving rows

The row of an app which leaves a list slides shut before it goes
(`gs_app_row_unreveal()`), and its key stays in the model until then, at
the place it had. Two rules make this safe in any order of events:

- A row reports that it is shut (`GsAppRow::unrevealed`) exactly once, and
  always: when it stays mapped, when it was never mapped, and when it is
  unmapped while it slides, as when the page is left or the window closed.
  GTK ends the transition of an unmapped revealer at once and notifies
  while the row is unmapped; ignoring that left a shut row on screen for
  good, an empty strip which could still be clicked (fork issue #64).
- A list shows a key at most once. The Updates sections and the
  Installed page keep their current keys and their leaving keys in
  `GsSectionKeys`, a pure helper:
  the keys shown are unique, are exactly the current and the leaving
  ones, and show the current ones in their order. A key which comes back
  while its row slides shut is shown by that row until it is shut, then by
  a new one; if the diff replaced the sliding row (the key moved), the
  key stops leaving if it is current, and its new row slides shut if it
  is not. Its test runs every sequence of five events over three keys.
  The Installed page keeps one helper for all its sections, in their
  order, and puts each key shown into the section of its app; a leaving
  app keeps its section. `GsResultModel` refuses a key given twice for
  every page: it is reported and shown once.

A list of updates read while the network is down misses the updates of
the remotes it could not reach: libflatpak resolves their refs to the
installed commits, without an error. The pages show that they are offline
meanwhile, as upstream; when the network is back, the plugin loader posts
an install change for every plugin, so the store loads again the lists a
view shows, which upstream keeps until the next reload.

An update keeps the section it was placed in by its record when the
record last was an update (9.1): a record which is no update for a while,
during an operation or after a lookup, does not move it, also not if it
left the list and came back meanwhile. The flows F43 and F44 make updates
leave and come back with the page shown and left, live, offline and of
the operating system, and the invariant I6 checks the rows of every flow. F49 does the same on the
Installed page, with an app uninstalled and installed again by another
program.

## 10. What disappears

"By construction" means the design has no code path that could produce the
failure, not that a guard catches it. The stage column refers to section
13.

| Bug | Mechanism | Stage |
|---|---|---|
| B1 Cancel on open (R1, R2) | only operations are jobs; a dequeued job leaves the table | 3 |
| B2 Remove comes back (R5, R6, R8) | one record per key; install generation; precedence | 3 |
| B3 no uninstall progress (R7, R11) | derived state; progress per operation starts unknown; `DONE_AWAITING_FACTS` | 3 |
| B4 Installed flicker (02-S1 to S4) | one model, keyed diff, spinner only on the first load | 4 |
| B5 Updates spinner twice (02-S6) | one change path; refreshes are `REFRESHING` | 4 |
| B6 slow details pages (02-S9 to S11, S14) | visible work first; shows from the record; no back reload | 1, 3 |
| R3 queued app installed twice | one active job per key, checked on every intent | 3 |
| R4 cache emptied mid-transaction | the plugin cache no longer defines what the UI shows | 3 |
| R6 remainder (any object) | install generation drops reads from before an operation | 2, 3 |
| R9 Install insensitive on every reload | permissions persist across refreshes; no reloads | 3 |
| R10 file opened while loading an app | no page callbacks; late facts land in the store | 3 |
| R12 result only at the end of the job | the observer posts `operation-done` as it happens | 3 |
| R13 Open after the state | "can launch" derived from the app info index | 3 |
| R14 refine behind a remote listing | stays fixed by 96d48a266; the listing's bound is plugin-internal (14.2) | none |
| Cancel after an object switch (unfixed) | cancel by job id | 3 |
| 01-S1 unlocked `state_recover` | kept, because plugins still write transient states and the operation observer reads them; it takes the app's lock, and the recovered state is not reported to the observer | 6 |
| 01-S2, S3, S4 check-then-act, forced lookups mid-transaction | generations; c1059d105 goes in stage 3b, b78d85802's correction in stage 6 | 0, 3, 6 |
| 01-S5 lost `changed_while_busy` | made atomic, as audit 01 B2 proposes; plugin-internal | 2 |
| 01-S6 borrowed unique ID pointers | keys are refcounted, immutable strings | 2 |
| 01-S7 AppStream reset to `UNKNOWN` | reset removed | 6 |
| 01-C1 to C3, F1, F2 identity from the plugin cache | identity is the store's key table | 3 |
| 01-C5, C6 uncached and cross-plugin objects | facts from several sources merge into one record per key | 2 |
| 01-F4 global resync removed | not needed: views are live | 5 |
| 01-F5 no consistent snapshot in notifications | handles notify once per commit, frozen | 3 |
| 02-S7 background load not promoted | a shown page posts its query at visible priority | 4 |
| 02-S12 per-notify idles | handles notify once per commit | 3 |
| 02-S13 origin button blinks | the alternates result keeps its keys while refreshing | 3 |
| 02-S15, S16 lost scroll on search and category | keyed diff | 5 |
| 02-S17 overview empty flash | result sets keep keys while refreshing | 5 |
| 02-S18 rows blank for a frame | rows read the record in `bind` | 4 |
| 02-S19 12 to 15 jobs per operation | one `SOURCE_CHANGED`; only shown results re-run | 5 |
| 02-S20 direct reload emissions | filters are part of the query | 5 |

Of audit 01's 26 caches, these go: the category page cache (14), search
results (15), the Installed sort key qdata (16, replaced by the memoised
sort key), the unique ID string outside plugins (23), the GsAppList watch
tables (24, in the drop set), the search provider metas (25, a result
set), the install queue (26, the `QUEUED_OFFLINE` jobs). The icon
downloader's dedupe (17) stays keyed by object; double downloads of one icon
are cheap through the file cache. All other caches are plugin-internal or
tied to an immutable silo and stay. Audit 03's risky designs are in the
table above and in 11.2.

## 11. Performance

### 11.1 Costs

These are estimates; the merge gate measures the real ones.

- **Size.** The top-level struct is about 40 bytes, the install part about
  60, the metadata part 200 to 400 plus strings, mostly shared with the
  silo's interned strings. Today's `GsAppPrivate` is about 700 bytes before
  any string, and the fork often holds two or three objects per app (01,
  1.5). For 10,000 keys: about 5 MB, less than the remote refs cache alone
  (about 14 MB for Flathub).
- **Churn.** An operation allocates one top-level struct and one install
  part; progress replaces a job record, at most twice a second per
  operation. The 763 keys of a Games result make about 2,300 small
  allocations, around 100 µs. No container and no `GsApp` is copied.
- **Freeing.** Records are kept for keys in a result set, with a handle or
  in an active job; others are pruned by an LRU bound, with their plugin
  objects. Today the plugin cache grows until the next invalidation.
  Records are pruned only while no window is shown, as the app goes on
  in the background after its window is closed: the store keeps no
  unwatched result set then (6.7), drops the objects of the keys they
  named (`prune_objects()`) and asks the reducer to forget the records
  no handle, result set, job or need names (`FORGET`); the application
  drops the plugins' caches too, unless an operation runs. What the
  closed window showed keeps its handles and so its records. The
  categories are prefetched again when the window is shown. Measured
  with the README's test case and a close: 104 MB of private memory
  15 s after the close before, 83 to 85 MB after (upstream main: 80 MB,
  which has not loaded the TLS trust store in that test, 14 MB here).
  While the window is shown a record stays. What is built instead keeps records from being made at
  all: a job marked with `gs_plugin_job_set_store_posts_nothing()` posts
  neither facts nor a result. The refine a list runs before its end is marked
  (the list posts the same apps, filtered, with its result), and so are
  the category page's prefetch, which fills the page's own cache, and the
  overview's lists of each category, which only count the apps: before,
  they gave the store a record of nearly every app of the catalogue at
  startup (about 3,000: 1.8 MB of heap, and the fragmentation of their
  allocations).
  The background prefetch of a category's list (15.2) is not one of
  these: it posts its apps' records with its result, as any list does. A
  keys-only prefetch, which noted the objects and promoted them to records
  when a view showed the result, was tried and removed. Measured: the
  records of the prefetched catalogue are now built at startup, which
  costs 2 to 3 MB of private memory at the peak (95-96 to 97-99 MB), and
  opening Games finds them already posted and so skips the second list
  job (first tiles 115 ms to 66 ms, startup and search unchanged within
  noise).
- **Diff and notify.** The diff over 763 keys takes microseconds. An update
  of 20 apps makes at most 20 splices for a list of any length, where today
  it rebuilds the page. Notify is one burst per changed handle that exists,
  where today every property change of every object queues its own idle
  (01, 2.3).

### 11.2 Where the fork's speedups fit

| Speedup | Fate |
|---|---|
| `REFINE_AS_NEEDED`, search presort (07d8019c3, 6d74b9c0a, 7f1d14d8b) | kept as they are; lists keep their refine flags |
| Remote refs cache (eba8a58cd, 12222545d, 19687a381, 96d48a266) | kept in Flatpak; its staleness fixes are 14.2 |
| Early details page (9694eb927) | its effect becomes the default: the page shows from the record, slow fields as a watched need |
| Category prefetch (65ff7bef8) | kept, as background work (15.2) |
| Category cache (8966314ab) | replaced by result sets in the store |
| Icon downloader (da1e73d0f, cd14cd05b, 542cfcdbb) | kept; completion posts `ICON_READY` |
| Silo indices, merge silos, ODRS cache, rpm-ostree caches | kept |
| Grid view, header scrollable, shadow CSS, screenshot loading | kept; the grid's model is a `GsResultModel` |
| FIFO worker order (4a5e96fd6), interactive refines (53b5596a6) | kept; stage 1 adds the priorities that put visible work first, and the workers' two lanes keep interactive work from waiting for background work (7.5) |

## 12. What stays, and where the design departs from GNOME practice

### 12.1 What stays

- **Plugins**: their internals, `GsApp` as their working object,
  `gs_plugin_cache_*`, the vfunc signatures, and the Flatpak transaction
  code, which is observed, not changed.
- **AppStream and libxmlb handling**: `gs-appstream.c`, the silo wrapper
  and the fork's silo indices, merge silos, the category manager.
- **The job classes**, whose ending gains the snapshot; `GsWorkerThread`,
  `GsAppQuery`, `GsAppPermissions`, `GsPluginEvent`, the event and
  user-question paths.
- **Downloads and caches**: `GsRemoteIcon`, the icon downloader,
  screenshot loading, the 304 handling, ODRS.
- **Widgets that only draw** (tiles, `GsProgressButton`, context bars,
  dialogs, review widgets, the screenshot carousel, the header scrollable
  and grid view, the shadow CSS): `set_app()` still takes the object, and
  the widget binds the handle of its key (9.3); the drawing does not
  change.
- **Shell and navigation**: the `.ui` files, CSS, and `AdwLeaflet` with
  the fork's swipe fixes (0556639f8, 1c2a9bdef, 97448649e).
- **The fork's upstream bug fixes** that audit 03 rates KEEP, unless a
  stage deletes the code they patch, and the test harness and benches.

### 12.2 Departures from common practice

| Common practice | This design | Why |
|---|---|---|
| Model objects are GObjects with setters, shared with workers | Immutable boxed records; read-only GObject handles for views | A mutable GObject shared between a worker and the UI is the root of every race in the audits |
| Objects notify as they change | Messages applied once per frame, one notify burst per handle | A frame shows whole messages; a handler never reads a value newer than its notification (01-F5) |
| Async callbacks update the page | Job ends post messages; pages hold no load callback or cancellable | Stale results, NULL apps and dropped reloads come from page callbacks (R10, 02 finding 4) |
| `GListStore` with `GtkSortListModel` | A result model with a keyed diff | The store knows which keys changed; re-sorting a whole list per change is what makes today's pages cost O(n) per event. `GtkFilterListModel` is still used for sections, and `GListStore` stays right for small static lists |

Everything else follows common practice: `GListModel` and item factories,
GObject properties with `G_PARAM_EXPLICIT_NOTIFY` and frozen notify,
expressions and property bindings where binding is enough, `GTask` and
`GCancellable` on the existing workers, `g_autoptr`, boxed types with
`G_DEFINE_BOXED_TYPE`, `GRefString`, libadwaita widgets, the HIG (existing
content is never replaced by a spinner; buttons do not change layout while
an action settles). Navigation, focus, selection and scroll positions stay
widget state.

## 13. Migration plan

Each stage leaves a working app that passes the merge gate (2.2). Pages
that have not moved keep working through their existing callbacks, because
the adapter posts to the store and still returns lists. Sizes are estimates
of lines added and removed and of working days for one developer who knows
the code, without review.

The order puts user-visible work first where the dependencies allow it:
visible-first priorities (a week or two in), then the details page, where
the open races, the unfixed Cancel and the riskiest fork code are, then the
pages whose point fixes can be deleted.

### Stage 0: harness and drop set

- **Do:** audit 04's items 1 to 10 (Flatpak `TESTDATADIR`, dummy teardown
  fixes, UI trace hook, per-page describe functions, script runner, dummy
  catalog mode with the Flatpak profile, checker, flows F1 to F11). The
  swipe and scroll benches added to the gate's routine run. Audit 03's
  drop set (21 commits, including 8cbd08f17, the app list watching chain
  and f513f9ada). c1059d105 and 9ce3b3533 stay until stage 3 (section
  15.2).
- **Proof:** each flow fails on the commit before its fix and passes after
  (audit 04, step 11). F7 to F9 passed on `wip/next` when the plan was
  written (B4 and B5 were point-fixed); they are the baseline the later
  stages keep green.
- **Size:** about +3,500 lines of tests and tooling, 8 to 9 days.
- **Deletes:** the dead dogtail scripts; the 21 dropped commits.
- **Untouched:** all production code outside the dropped commits and the
  `#ifdef` trace hooks.

### Stage 1: visible work first

Can land before stage 0; it needs only the perf gate.

- **Do:** three small changes for 02-S9 (B6), the fork-specific reason the
  details page waits:
  - the Installed page lists with the non-interactive flag while hidden,
    as f9b5f01c7 did for the Updates page;
  - a refine flag for the details page's first refine that the Flatpak
    plugin maps to a priority more urgent than `G_PRIORITY_DEFAULT`;
  - `GsWorkerThread` gives niceness 0 to every priority value of
    `G_PRIORITY_DEFAULT` or less; today only exactly `G_PRIORITY_DEFAULT`
    gets 0 (`gs-worker-thread.c`, "Simplistic mapping"), so a more urgent
    priority would run at niceness 15.
- **Proof:** a new perf-gate scenario, Firefox details opened 1 s after
  the overview shows and 1 s after an install finished, before and after
  (audit 02, 4.3). If it does not improve, the stage is dropped, since the
  gain is its only reason.
- **Size:** about +60 / −10 lines, 2 days.
- **Untouched:** everything else.

### Stage 2: the store and the adapter

- **Do:** keys, records, `GsState`, messages, `gs_reduce()` with the merge
  rules, the inbox, frame-tied commits, `gs_app_snapshot_facts()`, the job
  classes' snapshot at their end, the plugin object table,
  `GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE` in the Flatpak plugin (audit
  AppStream, PackageKit and rpm-ostree for the same rule), the atomic
  `changed_while_busy` (01-S5). The trace records each commit's messages
  (the message log) and, per commit, the number of distinct legacy objects
  per key and whether their states differ from the record (audit 01's A0
  metric; only a build with `-Dui_trace` keeps the weak references this
  needs). Nothing in the UI reads the store yet.
- **Proof:** table tests of the merge, provenance and generation rules; a
  test that applies shuffled message orders and checks the invariants;
  replays of the message logs of flows F1 to F11 through `gs_reduce()`
  with I1 to I3 checked on every state; all flows still pass; the merge
  gate, in particular startup (the snapshots run on the workers).
- **Size:** about +2,500 lines (half of them tests), 10 days.
- **Deletes:** nothing.
- **Untouched:** all plugins except the one-line flag mapping, all pages,
  the loader, the job manager.

### Stage 3: operations and the details page (the core)

- **Do:** the job table, intents through `gs_page_*_app()`, the offline
  queue as `QUEUED_OFFLINE` jobs, the operation observer, derived state,
  `GsAppHandle`, `GsResultModel` with the keyed diff, `need`. The details
  page becomes a view of one handle with result models for its sub-lists.
  Handles also go to the rows and tiles that start operations
  (`GsAppRow`, the summary tile), since they must show derived state;
  pages that have not moved pass the handle for their object's key.
- **Proof:** F1 to F6 on the dummy catalog and F2b and F3b against real
  Flatpak; I1 to I3 on every frame. The R6 remainder: a new flow that
  refines on the main worker while an uninstall finishes (the btntrace
  delay patch), which fails on the base. Cancel after an origin switch: a
  new flow. Firefox details ready in the gate.
- **Size:** about +2,500 / −3,000 lines, 15 days.
- **Deletes:** the job manager (738 lines) and its watches; the install
  queue code in `gs-plugin-loader.c`; the details page's pending-action,
  keep-buttons and no-reload-while-queued logic (fce6db3f1, 56e0fe621,
  84e510071); the fast and slow refine split and its cancellable
  (9694eb927, 07efd3ce9, 3439b840e), the Install gate bookkeeping
  (6d07a9fcf, 9aa3735b5), instance switching in the alternates callback,
  the per-notify `refresh_all()` idles, `refresh_addons()` rebuilds; the
  `app_installed` and `app_removed` page vfuncs.
- **Untouched:** the Flatpak transaction and every other plugin; the
  details page's `.ui`, context bars, dialogs, screenshot carousel,
  description box; every other page apart from its rows' `set_app()`.
- **Status:** the loader's install queue is deleted, and the offline queue
  is loaded at startup (8.5); the Installed page no longer starts the
  queued installs itself. The job table, intents, the observer, derived
  state and handles are in, and the job manager is gone. The details page
  is a view of its handle and its needs (next paragraph).
- **Status of the details page on `need`** (2026-10-02, after stage 5):
  the page watches two needs of its key while it is shown: the fast
  fields, then the slow fields with the ratings and reviews once the fast
  ones arrived, as one refine. It shows the spinner until the fast fields
  are there (at once if they are), and refreshes in place when a need
  arrives again, as the store asks for it after new metadata or an
  operation on the app; the "not while busy" gate is gone. The object it
  shows is the store's object of its key, the one the store refined, so
  the alternates no longer switch it to another object of the app; they
  still switch it to another source, as a change of key. Whether it shows
  the app or that it cannot is `gs_compute_details_failed()`. Its watched
  load (`DETAILS_LOAD`), the stage 1 and 2 refines, the slow refine's
  cancellable and its own notify handlers on the `GsApp` are deleted.
  File-to-app and url-to-app stay page jobs: they make the app, which the
  page then needs like any other; so does a refine of an app without a
  key. A metainfo file stays outside the store. The addons list is still
  rebuilt by `refresh_addons()` when the page refreshes its app.
- **Status of stage 3b** (after stage 4): c1059d105's lookup after an
  operation is deleted, as the observer and the lookup at
  `DONE_AWAITING_FACTS` do it. b78d85802's correction of the cached
  instance is left for stage 6. `GsPage` has no `app_installed` and
  `app_removed` vfuncs any more, and the trace reads the pending
  operations from the job table. What the details page kept at this stage
  (the stage 1 refine, the fast and slow split, `reload`) went with its
  move to needs, above; alternates and developer apps are watched
  queries.

After stage 3, B1 to B3 hold by construction, R6 and the unfixed Cancel are
closed, B6 has its structural fix, and the riskiest fork chain is gone.

### Stage 4: Installed and Updates

- **Do:** both pages on result models with sections; the update monitor
  counts the updates model.
- **Proof:** F7, F8, F9; zero spinner frames after the first load; row
  creations equal keys that entered; scroll offset kept.
- **Size:** about +700 / −1,000 lines, 6 days.
- **Deletes:** the pages' reload paths, `waiting`, `action_cnt`, the 6 s
  rule, the point fixes of `fix/installed-flicker` and
  `fix/updates-double-load` (keep-row-while-unknown, reload after an
  invalidation during a load, ignore reloads during an update),
  `gs_updates_section_remove_all()` rebuilds, the per-row sort key qdata,
  the monitor's own `is-for-update` list.
- **Untouched:** `GsUpdatesSection`'s layout, the upgrade banner, the
  update monitor's timing and notifications, `GsAppRow`'s drawing.
- **Status:** both pages are views of their result sets, and result sets
  have the status of 9.5 (the loader posts `RESULT_STARTED` and
  `RESULT_FAILED` next to `RESULT`). A result read before a change it
  could not see no longer replaces the keys there, and operations and
  lookups keep the installed and updatable results live (a lookup for
  the operations the store does not run, such as the update monitor's
  auto-updates). The section's Update All is an `UPDATE` intent now, so
  its rows show the job's progress and the Installed page shows its apps
  as in progress. The pages' `reload` was one line that loaded, until
  stage 5 removed it. Two things the plan did not foresee stay: the
  Installed page keeps one row per key, which it hands to the list box of
  whichever section the key enters, as its sections are five list boxes
  and a move between them is a removal and an insertion; and the Updates
  page keeps the spinner through the load after a check for updates,
  which the user waits for. The update monitor lists with the page's
  query and reuses a current result instead of listing again. F7 to F9
  count the rows made and F8 checks the scroll offset.

### Stage 5: search, category, overview, extras; one change path

- **Do:** result models for all of them; `SOURCE_CHANGED` becomes the only
  change path.
- **Proof:** F10, F11; the full merge gate (startup, Games first and again,
  scroll, swipes, search are all touched here).
- **Size:** about +1,300 / −2,500 lines, 10 days.
- **Deletes:** `gs_shell_reload_cb()`, `GsPage::reload`, the loader's 5 s
  and 3 s throttles, the category page cache and its invalidation
  (8966314ab, c1002e8cf), `same_apps()`, the search page's quiet reload
  and hidden-stale logic, the overview's `loading_*`, the direct `reload`
  emissions.
- **Untouched:** the grid view and header scrollable, tiles, the carousel,
  the search sort functions, the category tree code, the category
  prefetch (kept, 15.2).
- **Status:** the overview, category, search, extras, details, Installed
  and Updates pages show their lists through `GsQueryView`, and
  `GsPage::reload` is gone. Every list job
  has a key (`gs_app_query_dup_key()`: the selecting properties in a
  fixed order, released-since in whole days), so every list posts its
  result, which records the metadata generation next to the install one,
  whether it was truncated and its peak size. Views watch queries
  (`gs_store_watch_query()`, `WATCH`/`UNWATCH`); the reducer asks for a
  load (`RUN_QUERY`) when a watched result is stale and no load runs, and
  a burst of changes during a load costs one more load. Unwatched keys
  stay, up to 64 result sets, the least recently used dropped first.
  `BACKGROUND` loads run one at a time, as the prefetch.
  `repository-changed` posts `SOURCE_CHANGED (install)`, for the plugin
  and for AppStream, which caches the state of the repository's apps.

### Stage 6: delete the legacy paths

- **Do:** remove what existed only because the UI shared `GsApp` with
  workers. The plan's goal was that after this stage `src/` does not
  include `gs-app.h`; the stage closed with a narrower goal instead
  (**Closed**, at the end of this stage).
- **Proof:** everything above; `nm` shows none of the deleted symbols.
- **Size:** about +100 / −2,000 lines, 5 days.
- **Deletes:** `gs_app_queue_notify()` and its idles where nothing
  connects to them, the per-app cancellable,
  `gs_plugin_cache_lookup_by_state()`,
  `gs_plugin_update_cache_state_for_repository()`, b78d85802's
  cached-instance correction, the AppStream and PackageKit `reload` resets,
  `GsAppList`'s mutex where lists became single-owner.
- **Untouched:** GsApp's data API used by plugins.
- **Status (6.9):** `GsApp` notifies nothing:
  `gs_app_queue_notify()`, its idle and its lock are gone, its property
  specs are `G_PARAM_EXPLICIT_NOTIFY`, and so are `GsAppList`'s watch
  flags and its `app-state-changed` signal. What listened to an app before
  reads the store: the download of a distro upgrade is a job
  (`GS_JOB_KIND_UPGRADE_DOWNLOAD`, `GS_INTENT_DOWNLOAD_UPGRADE`), and the
  upgrade banner shows its handle; the firmware dialog follows the
  handle's quirk; the tiles hear of their icons through `ICON_READY`; the
  record holds the relations, the content rating, the URLs and the rating
  for the context dialogs, the license tile and the search rows; the
  tiles and rows have no fallback to the object any more. The operations
  the store does not run report their end to their page: the repository
  row refreshes when its job ends. The download of updates and the
  preparation of an upgrade's install are jobs too
  (`GS_JOB_KIND_UPDATE_DOWNLOAD`, `GS_JOB_KIND_UPGRADE_TRIGGER`): the
  updates section shows the download's progress from the handles, the
  banner shows the preparation as pending from its handle, and Cancel is
  always the `CANCEL` intent. The pages follow the end of these jobs from
  the changeset (`GsJobEnd`, 8.1), and the reducer resets a downloaded
  upgrade when the updates change (8.4).
- **Status (6.1 to 6.3):** a change of a source's
  installation which no operation of the application made, such as a
  disabled repository, looks up the state of the keys of that source
  which views watch (`lookup_watched_keys_of_source()`), and no other:
  one `LOOKUP_STATE` per key and batch. Such a lookup waits until the
  source reported no further change for 250 ms (at most 1 s,
  `GsCommand.settle`): PackageKit reports one repository disabled three
  times (two `RepoListChanged`, from its repository file monitor and
  from the transaction's end, then `UpdatesChanged` 100 ms after it),
  which cost two lookups of the shown app and now cost one. The runner
  runs one lookup of a key at a time, so a change reported once a lookup
  started costs one more once it ended, and an operation's own change is
  left to the lookup at its end, which does not wait. PackageKit honours `LOOKUP_STATE` as
  Flatpak and the dummy plugin do: it resolves the packages of an app in
  a settled state as a reload would, and an app none of whose packages
  the enabled repositories hold is unavailable (not tested against a
  daemon). AppStream manages no installation, so it has nothing to look
  up. `gs_plugin_update_cache_state_for_repository()` and the AppStream
  `SOURCE_CHANGED` the loader posted with a repository change are gone;
  F27 passes. `GsApplication::repository-changed` and its emission are
  gone: nothing connected to it.
- **Status (6.2):** the AppStream and PackageKit `reload`
  resets are gone. They set every cached app to unknown so that the
  next refine read its state again, and the AppStream one did so on
  every plugin's reload, which is what kept the states of PackageKit,
  rpm-ostree and Epiphany apps current. Instead, each plugin's
  installation has the time of its last change on a clock of such
  changes (`gs_plugin_states_changed()`, called by `gs_plugin_reload()`,
  `gs_plugin_repository_changed()` and the loader's fan-out of a
  reload), and each `GsApp` the time its state was last read, or it was
  made (`gs_app_set_state_read_at()`, 4 bytes an app). A refine looks the
  state up for exactly the apps whose state was read before the last
  change (`gs_plugin_app_needs_state_lookup()`), in the same plugin call:
  no extra job and no extra plugin call, and the same resolves the reset
  caused, now only for the apps a refine reaches. PackageKit,
  rpm-ostree (a new default deployment is its change), Epiphany and
  AppStream (for the apps no plugin manages, whose state is its own)
  follow it; a lookup which finds an app nowhere makes it unavailable.
  The facts of such a refine are still carried, not looked up: a key
  whose looked-up state they would contradict is looked up by the store
  when it enters or leaves the installed list (5.3) or a view watches it
  (6.1). An unknown state counts as due too, as a lookup PackageKit
  cancelled leaves one. Checked with real PackageKit daemons (Fedora 41,
  PackageKit 1.2.8; Debian testing, 1.4.0) in containers: a repository
  disabled and enabled through PackageKit, and an app installed and
  removed by another program while its details page or the Installed
  page shows, follow without a reload of the page. On Fedora 41 an
  external `dnf` (dnf5) transaction reaches PackageKit not at all, so no
  version of the application sees it. rpm-ostree and Epiphany are not
  checked against the real services.
- **Status (6.4 to 6.11):** Flatpak corrects no other
  object after an operation (6.4) and leaves running installs out of the
  updates list (6.5); `gs_app_set_state_recover()` recovers under the
  app's lock (6.6, kept, as plugins still write transient states); the
  per-app cancellable (6.10) and `GsJobManager` (6.11) are gone. Every
  `app-clicked` signal carries a key and `gs_shell_show_key()` takes the
  object from the store at the call (6.8); the callers of
  `gs_shell_show_app()` left hold an object no view has a key for: the
  command line and D-Bus, the search page's app to show, the metainfo
  preview, the extras page's placeholders and the UI trace. No `src/`
  code writes a shared `GsApp` any more: the ODRS provider removes a
  removed review from the app as it adds a submitted one, the update
  details page no longer marks an app's details as read (an app without
  a description is refined again when its details are shown again), and
  the Fedora third party section offers no removal instead of adding
  the provenance quirk to the plugins' repository objects. The
  screenshot carousel and the DKMS dialog take values instead of an
  app. Two planned deletions stay, as the plan decided:
  `gs_plugin_cache_lookup_by_state()` (Epiphany's own installed set) and
  `GsAppList`'s mutex (lists are still filled on workers).
- **Closed** (2026-10-03, the owner's decision), with the narrower goal
  it meets:
  - no code in `src/` writes to a shared `GsApp`;
  - `GsApp` notifies nothing;
  - operations are store jobs;
  - items 6.1 to 6.11 are done or deliberately kept. Three things stay
    on purpose: `gs_plugin_cache_lookup_by_state()`, for Epiphany's own
    installed set; `GsAppList`'s mutex, as lists are still filled on
    workers and merged across plugins; and `gs_app_set_state_recover()`,
    as plugins still write transient states, which the operation
    observer reads.

  The stage 5 and 6 plan already recommended this goal (its question
  7.1, option b).
- **Not pursued: `src/` without `gs-app.h`.** 16 files in `src/` include
  it directly. All the others get it anyway, through `gnome-software.h`
  and through the store's own headers (`gs-store.h`, `gs-app-handle.h`,
  `gs-app-record.h`). The direct includes, by reason:
  - the details page's children fall back to the page's object, because
    the metainfo preview never enters the store and the record lacks
    some of what they read (end of life, the runtime's name and version,
    size types, metadata items): the context bar and the safety,
    storage, hardware support and age rating dialogs (`.c` and `.h`
    each), the translation dialog (`.c` and `.h`) and the license tile
    (`.h`);
  - the feature tile (`.h`): the featured carousel also shows apps the
    store does not know (the metainfo preview), and the tile reads key
    colors and branding colors, which the record does not hold;
  - the repositories section (`.h`): repositories are not in the store,
    and the repository jobs take the objects;
  - the progress button (`.c`): only for `GS_APP_PROGRESS_UNKNOWN`.

  The app rows, summary tiles and pages get `gs-app.h` through the
  headers above and read objects for fields the record lacks (icons
  readiness, update details) and for page-local objects (extras
  placeholders, historical updates). Reaching the literal goal would
  need about 45 record fields copying `GsApp` data, those page-local
  objects in the store under keys of their own, and store headers
  split so that a widget header can name a handle without `gs-app.h`:
  about +2,500 / −1,500 lines. That works against the aim of less code
  and less memory, so it is not done.

### Stage 7: names and documentation

- **Do:** the naming decision (15.3, question 1), `README.md`,
  `UPSTREAM-BUGS.md`, a short guide in `doc/` (when to use a result model
  and when a plain `GListStore`).
- **Size:** 2 days.
- **Status:** the owner decided the open questions of 15.3: no rename,
  no refreshing state, and the COPR builds carry the new core. The guide
  is [doc/store-views.md](doc/store-views.md), and `README.md` describes
  the store, the flow tests and the performance gate.

### Summary

| Stage | Content | Lines (+/−) | Days | Proves | Visible change |
|---|---|---|---|---|---|
| 0 | harness, drop set | +3,500 / −(21 commits) | 8 to 9 | F1 to F11 baseline | none |
| 1 | visible work first | +60 / −10 | 2 | details timing scenario | faster details page after start and after installs (B6), if measured |
| 2 | store and adapter | +2,500 / 0 | 10 | reducer tests, log replays | none |
| 3 | operations, details page | +2,500 / −3,000 | 15 | F1 to F6, F2b, F3b, new R6 and Cancel flows | R6 and the unfixed Cancel closed; B1 to B3 by construction; details page without reloads and flicker |
| 4 | Installed, Updates | +700 / −1,000 | 6 | F7 to F9 | fewer structural changes; point fixes deleted |
| 5 | search, category, overview, one change path | +1,300 / −2,500 | 10 | F10, F11, full gate | scroll kept on search and category; far fewer jobs after an operation |
| 6 | delete legacy (closed with a narrower goal) | +100 / −2,000 | 5 | all | none |
| 7 | names, docs | small | 2 | | none |
| | **total** | about +10,700 / −8,500 | about 60 | | |

The sizes and days in this table are the plan's estimates. As built,
stages 0 to 6 are done; stage 6 is closed with a narrower goal than
planned (its **Closed** item).

About three months of one developer's time, of which about a third is
tests. Stage 1 is independent. Stage 2 precedes everything after it;
stage 3 precedes 4 and 5 (both need handles and the job table); 4 and 5 can
swap; 6 follows 5.

**The smallest core** is stages 2 and 3: the store, the adapter, the job
table, handles, one model kind and the details page. It is about 25
working days after the harness. With stage 1 in front, the first
user-visible change ships in the first two weeks.

## 14. Optional items, outside the core plan

Each is decided by its own measurement or by the owner, and none is a
precondition of the core.

### 14.1 `AdwLeaflet` to `AdwNavigationView`

Only for the deprecation. The leaflet works, and the fork's swipe fixes
(0556639f8, 1c2a9bdef, 97448649e) are what carry "24 of 24 swipes"; a
migration rewrites them. Gate: swipes 24 of 24 and the full merge gate. Not
before stage 5, so the pages it touches are already views.

### 14.2 Flatpak remote refs cache

Plugin-internal, fork-only, rated high by audit 01 (cache 4, 01-F3), and
independent of the store: drop the refs of an origin when a transaction
ends and when the file monitor fires for the remote configuration, and
treat a negative answer from an old listing as unknown (audit 01, 5.3). Can
land at any time; proof: a ref published after a listing resolves in the
next transaction; search and details in the gate.

### 14.3 Metadata refresh off the main worker

02-S10 (details slow while a refresh runs) is unmeasured. The fork moved
the update listing to the long running worker (c3e04ba94) and back
(8ffd0d3f2), because installs then blocked it; `refresh_metadata` would
make the same trade. Only if a trace shows refines waiting behind a
refresh.

### 14.4 Startup snapshot

The overview's result sets and the metadata they need depend only on the
AppStream data, identified by the silo GUIDs. Writing them to a `GVariant`
file and reading it at startup when the GUIDs match would let the first
frame show the overview before any plugin runs. The gain is an estimate
(startup perhaps well under 1 s), not a measurement. Build a prototype and
measure before planning it; about +500 lines, 4 days.

### 14.5 Separate silos for the remotes and the installation

The Flatpak plugin compiles one silo from every remote's AppStream and the
installation's exported desktop files. libxmlb keys its cache on the
sources' paths and ctimes, and every install, update or uninstall adds,
removes or re-points a desktop file, so every operation re-parses all of
Flathub: about 1.6 s, during which a search or a refine that needs the
silo waits (measured 2026-09-26; upstream compiles exactly as often, and
after an uninstall also downloads the AppStream data again first).

The two parts cannot simply be split: the `ApplyMerges` fixup in
`gs-appstream.c` copies each installed app's desktop data into the remote's
component at compile time, so the compiled remote components depend on what
is installed. The fix is a silo per remote, rebuilt only when its AppStream
changes, and a small one for the installation, rebuilt on every operation,
with the merge moved from compile time to the queries that need it. Serving
the old silo while the new one compiles was considered and rejected: apps
built from it would stay in the plugin cache after the rebuild. With the
store (stage 3 on), a view no longer waits for a refine, so the cost moves
off the screen; measure again then, and plan this only if a search or a
refine still visibly waits. About +800 lines, 5 days.

## 15. Risks and open questions

### 15.1 Risks

- **Upstream.** After stage 3, upstream changes to the details page no
  longer apply and are ported by hand; after stage 5 the same holds for
  every page. Plugin changes still apply, because plugin code is kept, and
  the Flatpak transaction is no longer touched at all. The COPR builds
  on 51.0 carry the new core from 51.0-31.next on (15.3).
- **Merge rules.** Moving GsApp's quality and "first wins" rules into one
  pure function can change which value wins in rare cases. The table tests
  pin today's behaviour first.
- **`LOOKUP_STATE` coverage.** A plugin with the "only when unknown" rule
  that is missed in stage 2 would report carried state as a lookup. The
  stage 2 audit of AppStream, PackageKit and rpm-ostree, and a dummy
  catalog flow with a stale object, cover it.
- **Key drift (01-C4).** An object whose unique ID changes keeps its key
  (5.1), so a view of it never has to follow it. What remains is the split:
  an object whose unique ID comes to be another object's key leaves the app
  under two keys. Flow F30 shows one (an installed list's object of
  `org.flows.Second` beside the details page's object without its
  branch).
- **Out-of-tree plugins.** Signatures stay; a plugin that relied on the UI
  seeing its objects directly would show stale data until a lookup. None is
  known in tree.
- **Large commits.** One result message of thousands of keys is reduced in
  one frame. The gate's longest-frame metric catches it; the fix is to
  chunk the result in the job.
- **Observer binding.** The operation observer binds to the thread of the
  first transient state (7.3). A plugin whose refine sets a transient state
  would break that; stage 3 checks the in-tree plugins with an assertion
  in the observer (a second thread reporting a transient state for the same
  job).

### 15.2 Decided by the owner

- **The Installed page's "In progress" group stays,** as a section derived
  from the job table. A row moves in once when its operation starts and
  out once when it ends.
- **Install is sensitive at once.** The page no longer waits for the
  permissions before allowing an install (52ad14f35 goes); the
  permissions show when they are known.
- **The category prefetch stays,** as background work that fills the
  store.
- **Upstream:** keep rebasing onto upstream `main` until stage 3, then
  freeze at a release and cherry-pick plugin and security fixes by hand.
- **c1059d105 and 9ce3b3533 stay until stage 3** replaces what they do
  with derived state. The owner reported that the buttons work well with
  them, so they are not part of stage 0's drop set.

### 15.3 Questions for the owner, decided

These were open while the core was built. The owner decided them in
stage 7.

1. **Names.** Keep `GsApp` for the plugins' working object and call the UI
   type `GsAppHandle`, or rename in stage 7 (`GsApp` for the handle,
   `GsAppBuilder` for the plugin side)? The rename is mechanical but
   touches every plugin.
   **Decided:** no rename. `GsApp` stays the plugins' working object and
   `GsAppHandle` the type widgets see.
2. **Stale while revalidate.** After a metadata refresh, old descriptions
   and screenshots stay on screen until the new ones arrive. Acceptable, or
   should the details page show a subtle refreshing state?
   **Decided:** the old content stays until the new content arrives, with
   no refreshing state.
3. **COPR.** Keep shipping the 51.0 series on the old core while the new
   core matures, or switch the COPR build once stage 5 is in?
   **Decided:** switched. The COPR builds carry the new core from
   51.0-31.next on.

### 15.4 Cut from the first version of this design

| Concept | Why cut |
|---|---|
| Ten facets per record | no bug or number needs more than two parts (5.2) |
| `GsAppKey` as a type of its own | a `GRefString` is already refcounted, immutable and interned |
| Scratch `GsApp` copies for refines and operations | a `GsApp` per refined app; every plugin-private field (Flatpak keeps its ref and installation data as metadata) must survive a round trip through a record; and operations on copies leave the plugin's cached objects un-updated, so a list between the end of an operation and the plugin's cache invalidation carries the old state at the new generation. Replaced by `LOOKUP_STATE` (7.2) and the observer (7.3) |
| Remote generation | the remote refs cache is fixed inside Flatpak (14.2) |
| Demand table with owners, release on unbind, batching of tile refines | tiles get their data from lists; `REFINE_AS_NEEDED` already carries the measured numbers |
| Predicate model over all records | the store holds only listed keys; a patched `is-installed` result is as immediate (9.1) |
| `GtkListBox` row-keeping helper | minimal splices give the same row reuse (9.2) |
| Effect runner with lanes and a pull scheduler | worker priorities already order queued work; stage 1 fixes the priorities that were wrong. The lanes came later, inside the plugins' workers rather than in the runner (7.5) |
| Flush time budget | cannot split the one large message it was meant for (6.4) |
| Memo slots for derived values | a few comparisons each; memoisation kept only where a cost was measured (6.5) |
| Rewrite of the Flatpak transaction handlers | the observer sees their writes as they happen (7.3) |
| Reply slots for user questions | the existing path works and no bug names it |
| `JOB_PLANNED`, icon and event tables in the state | no bug names them |
| Single-flight remote listing effect (R14) | R14 is fixed by 96d48a266 |
| `AdwNavigationView` in the core | only a deprecation; optional (14.1) |
| Startup snapshot as a stage | unmeasured; optional (14.4) |
| The question about rarely built plugins | the design no longer changes plugins beyond a flag, so they cost nothing new; it is an ordinary maintenance question |

## 16. Appendix: messages

| Message | Posted by | Reducer |
|---|---|---|
| `FACTS (source, gens, facts[])` | job ends, operation observer | merge into records; drop older install facts; precedence |
| `RESULT (query, gens, keys[], truncated)` | list, file-to-app, url-to-app job ends | store the result set; status `READY`; lookups for keys entering or leaving installed results |
| `RESULT_STARTED (query)`, `RESULT_FAILED (query)` | loader, when a list job for a query is dispatched or fails | status `LOADING` or `REFRESHING`; `FAILED`, keeping the keys (9.5) |
| `SOURCE_CHANGED (source, what, cause, serial)` | plugin `reload`, `updates-changed`, `repository-changed` | bump generations; mark parts and results stale; re-run shown queries, but keep the live results current for an operation's change (5.3) |
| `INTENT (kind, keys, job id)` | UI | job table (8.2); the id of the job it makes, or the job to cancel; the kinds are install, uninstall, update, download of updates, download of a distro upgrade, preparation of its install, and cancel |
| `NEED (watch or unwatch, key, flags)` | details page | count the watches; a refine command unless fresh or in flight, one per key and batch; asked for again when stale |
| `NEED (done, key, serial, ok)` | loader, at the end of a refine for a need; runner, with no object | the refine leaves the entry; what it read answers the need if nothing went stale since |
| `WATCH (query, priority)`, `UNWATCH` | views of result sets | count the watchers; a load (`RUN_QUERY`) if stale and none runs; the keys stay on unwatch |
| `LOAD (watch, unwatch, invalidate, end, remove)` | views with a watched load | as a watched query (6.7); a load (`RUN_LOAD`) the view runs itself |
| `JOB_OP_STARTED (job, key, op type)` | operation observer | operation running, progress unknown |
| `JOB_PROGRESS (job, key, percent)` | operation observer | progress, never going down |
| `JOB_OP_DONE (job, key, facts)` | operation observer | merge with `OPERATION`; bump the install generation; lookup if presence is unknown |
| `JOB_OP_FAILED (job, key)` | runner, with no object of the key to run on | operation failed; the record is unchanged |
| `JOB_FINISHED (job, serial, outcome, error)` | runner, at the loader job's end | job leaves the table; lookups for keys that reported no result; the change requests made by then are the job's (5.3); the changeset lists how it ended (`GsJobEnd`, 8.1) |
| `REFRESH_STARTED` | loader, adding a check for updates | no change reported from then on is an operation's (5.3) |
| `ICON_READY (key)` | icon downloader | nothing of the state; the changeset lists the key, and its handle notifies `icons` |
| `ENVIRONMENT (online, metered)` | runner, when the loader's network state changes | environment; jobs waiting for the network may move on (8.2) |
| `SHOWN (shown)` | application, when the window is shown or hidden | while hidden no unwatched result set is kept (6.7) |
| `FORGET (keys[])` | store, after a commit while hidden that removed result sets | drops the records of keys no request, job or upgrade names by then (11.1) |
