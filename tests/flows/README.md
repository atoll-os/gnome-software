Flow tests
==========

The commit hashes in this document refer to the history of `wip/next`
before it was streamlined on 2026-09-25. That history is kept under the tag
`archive/wip-next-pre-streamline`, so the links still work.

A flow test drives the real application through a short scenario, such as
"open the Updates page, press Update All, go to the Installed page", records
what the UI shows in every frame, and checks the recording afterwards. The
checks describe behaviour as the user sees it (which buttons are shown, when
a spinner appears, whether a list is rebuilt), not the code behind it, so
they hold across a rework of the internals.

Running
-------

The application must be built with `-Dui_trace=true` and installed; the
option is off by default and adds nothing to other builds. Each flow needs a
session bus and a Wayland or X11 display:

    FLOW_SESSION_WRAPPER="dbus-run-session -- <start a compositor and run>" \
        tests/flows/run.sh --log /tmp/flows --all
    tests/flows/run.sh --log /tmp/flows f3 f7      # some flows by name
    FLOWS=f3,f7 tests/flows/run.sh                 # the same

Run them headless, which needs `mutter`:

    tests/flows/run.sh --headless --log /tmp/flows --all

Each flow then runs in a headless Mutter with a virtual 1920x1080 monitor
(`headless-session.sh`), inside its own session bus. On the desktop the
results depend on what else happens there: a flow's window behind other
windows is suspended by the compositor and gets no frames, and the flows'
waits run on the frame clock, so they time out; input can reach the window,
and other load shows up in the frame times.

The GPU driver's shader cache is kept across flows and runs, in
`~/.cache/gnome-software-flow-tests/` or `MESA_SHADER_CACHE_DIR`. Every flow
gets a fresh `XDG_CACHE_HOME`, and with cold shaders the first frames take
600 to 800 ms, which the frame budget check (I5) would report. The first run
on a machine fills the cache; run the suite a second time before judging
frame times.

`FLOW_TIME_SCALE` multiplies every time bound and wait (default 1; use 3 on
slow machines).

A flow which fails only on the frame budget (I5) runs once more: a frame
over the budget can be a slow moment of the machine, which the flows share
with whatever else runs, while a slow frame the code causes fails both runs.
If the second run passes, the flow is `FLAKY`, which doesn't fail the suite,
and its report names the slow frame of the first run; the first run's files
are kept as `<flow>.try1.*`. Set `FLOW_NO_RETRY=1` to run each flow once.
A flow which keeps coming up `FLAKY` is worth a look. The log directory gets, per flow, the trace (`.jsonl`), the
application's stdout and stderr, and the checker's report, plus a
`results.tsv` summary.

In the fork's tooling, `ui-tests.sh` runs them after the smoke test, each
flow under its own `dbus-run-session` and headless mutter.

How it works
------------

- `src/gs-ui-trace.c`, active when `GS_UI_TRACE=<file>` is set, writes one
  JSON object per line: a `frame` whenever the visible state differs from
  the previous frame (so every recorded state was on screen), job manager and
  plugin loader `event`s, a `toast` event with the title of each in-app
  notification, such as an error, a `notification` event with the ID of
  each desktop notification, a `reboot` event for each call to the session
  manager to reboot, and the `step`s of the script. The pages describe
  themselves in `gs_*_page_describe_ui()`.
- With `GS_UI_SCRIPT=<flow file>`, the same module runs the flow's steps in
  the main loop and quits the application at the end.
- The backend is the `dummy-catalog` plugin, fed with the `[catalog]` part
  of the flow file through `GS_TEST_DUMMY_CATALOG`. `run.sh` also sets an
  empty `GS_TEST_APPSTREAM_XML` and a plugin allowlist, so the application
  sees exactly the flow's apps.
- A flow with a `[flatpak]` group instead runs against the real Flatpak
  plugin: `run.sh` gives it a user installation whose remote `test` is one
  of the test repositories of `plugins/flatpak/tests` (from
  `flatpakrepos.tar.gz`), and an empty system installation of its own. It
  needs the `flatpak` command.
- `check.py` (standard library only) checks the invariants below and the
  flow's `[expect]` rules.

Flow files
----------

A `.flow` file has three parts: the steps, then `[expect]`, then
`[catalog]` and one `[app <id>]` group per app, or a `[flatpak]` group.
Lines starting with `#` are comments. An optional `[settings]` group before
`[catalog]` sets keys of `org.gnome.software` for the flow, in the GVariant
text format, such as `packaging-format-preference=['flatpak:fedora']`. An
optional `[window]` group sets the size of the window, `size=360x780` for that
of a phone, how large the text is, `text_scale=1.5`, and the language,
`locale=de_DE.UTF-8`, which the system needs to have.

Steps:

| Step | Meaning |
|---|---|
| `mark <name>` | start a named segment; rules refer to it as `@<name>` |
| `tab overview\|installed\|search\|updates` | press the tab of a page, failing if it has none |
| `mode overview\|installed\|updates` | switch to a page |
| `search <text>` | search, as `gnome-software --search` does |
| `type <text>` | set the text of the search entry, as typing does (the search starts 500 ms later) |
| `category <id>` | open the category page of a main category, such as `play` |
| `extras <mode> <resource>…` | open the extras page for what provides the resources, as another application asks over D-Bus: `extras install-mime-types text/x-flow` |
| `details <id>` | open the details page of an app: from its row or tile when the search or category page shows one, else from a search for the ID |
| `action <name>` | activate an action of the application without a parameter, as the main menu does: `action sources` |
| `back` | go back, as the back button does |
| `click <page>.<button>` | press a button, failing if a user could not (hidden or insensitive): `details.install`, `details.update`, `details.remove`, `details.cancel`, `details.open`, `details.bar` (the button of the action bar at the bottom of a narrow window), `updates.update-all`, `updates.cancel` (the Cancel of a section), `updates.download` (the Download of a section), `updates.refresh`, `updates.pull` (pull the page down, in a build with Priel), `updates.details` (the first row, which opens what its update says), `shell.menu` (the button of the main menu), `shell.close-dialog` (closes the open dialog), `updates.upgrade-download` and `updates.upgrade-cancel` (the Download and Cancel of the upgrade banner), `extras.install <id>` (the button of the app's row), `details.source:<origin>[:<scope>]` (the row of that source in the origin popover, as `details.source:fedora:user`), `details.addon:<id>` (the button of the row of that addon on the details page), `details.screenshot` (the screenshot the carousel shows, which opens the screenshot viewer), `details.screenshot-previous` and `details.screenshot-next` (the carousel's arrows), `details.viewer-previous`, `details.viewer-next`, `details.viewer-back`, `details.viewer-zoom-in`, `details.viewer-zoom-out` and `details.viewer-zoom-reset` (the buttons of the screenshot viewer); the step `back` closes an open viewer |
| `auto-confirm on\|off`, `confirm` | answer every (or the next) uninstall dialog |
| `wait <predicate> [seconds]` | wait until the predicate holds (default 10 s) |
| `sleep <ms>` | wait for a while |
| `fake updates-changed\|reload` | the dummy plugin says its list of updates, or its data, changed (`gs_plugin_updates_changed()`, `gs_plugin_reload()`), as a real plugin does; the trace records the plugin's signal as the event `updates-changed` or `reload` |
| `fake source-changed` | the dummy plugin says its data changed (`gs_plugin_reload()`), as a real plugin does: the store gets `SOURCE_CHANGED`, which is all the pages see. The same as `fake reload` since the plugin loader's own `reload` signal is gone (Stage 5, 5.9) |
| `fake repository <name> off\|on` | disable or enable a repository of the dummy catalogue: its available apps become unavailable, or available again, when their state is looked up; the plugin reports the repository changed and asks for a reload |
| `fake network off\|on` | take the network away or give it back |
| `fake refresh` | run a background check for updates |
| `fake invalidate-cache` | empty the plugin cache, as Flatpak does |
| `fake fail next install\|uninstall\|update\|upgrade` | make the next operation fail (`upgrade`: the download of a distro upgrade) |
| `fake fail list-updates on\|off` | make every list of updates fail as cancelled by the plugin (a list job drops the other errors of a plugin), or stop doing so |
| `fake updatable <id>` | give an installed app an update, silently |
| `fake installed <id>` | take the update of an app away, silently, as if it was installed elsewhere |
| `fake icon <id>` | give an app the icon `folder` and tell the store its icons can be drawn, as the icon downloader does when a remote icon arrives |
| `fake uninstalled <id>` | uninstall an installed app, silently, as another program does |
| `fake reinstalled <id>` | install an app again, silently, as another program does |
| `scroll <page> <pixels>\|end` | scroll the visible page |
| `focus <page>` | move the focus into the list of the visible page, as Tab does (`category`: the first tile of the grid) |
| `remote <arguments>` | run a second `gnome-software <arguments>`, in the directory of the flow file, as another program does: `remote --local-filename=FILE` opens a file, `remote appstream://ID` a link |
| `checkpoint [pages…]` | record every page, for invariant I3 |
| `window minimize\|present\|<width>x<height>` | hide the window, as switching to another app does (use `sleep` meanwhile), show it again, or give it another size, as turning a phone does |
| `quit` | end the flow |

A predicate is `<path>=<value>`, `<path>!=<value>` or `<path>~<text>`
(in `[expect]`, several joined with `&` must all hold),
where the path names a member of the frame (`mode`, `updates_badge` (the
number on the Updates tab), `fits` (the page is no wider than the window),
`menu-items` (the entries of the open main menu), `menu-target` (how many
pixels high its button is for a finger), `dialog-target` (the same for the
first button in the header bar of the open dialog, 0 without one), `tabs` (the titles of the tabs at the
bottom of a narrow window), `tabs-cut` (those which end in an ellipsis),
`search_focus` (typing goes into the search entry), `details.buttons`,
`details.app.state`, `details.source` (`<origin>:<scope>` of the app
shown), `details.bar` (the label of the button of the action bar, or
`hidden`), `details.translation` (the banner of an app which is not
translated: `hidden`, `shown` or, with its button, `button`),
`details.addons` (the addon rows: `id`, `label`, the state label
or none, `button`, `install` or `remove`, `(off)` while it cannot be
pressed, and `progress`, `none`, `unknown` or a percentage),
`details.carousel` (the screenshot carousel: `page`, the index of the one
shown, `pages`, `unloaded`, the pages not downloaded yet (only in the
viewer), `visible`, `shown`, whether that one shows its image,
`placeholder`, whether it shows the image of the carousel the viewer was
opened from until its own is loaded,
`height`, that of the carousel in the page, `width`, the width the image is drawn at, 0 while there is none, and
`zoom`, in percent), `details.viewer` (the screenshot viewer over the
window: `open`, and while it is open `closing`, `progress`, in percent from
the screenshot in its place to the viewer, `grows`, the screenshot is
drawn growing or shrinking rather than the viewer only fading,
`source_hidden`, the screenshot
in its place is hidden, `caption` and the members of a carousel), `dialog`
(a dialog is open), `dialog-cut` (the texts in it which end in an
ellipsis), `dialog-scrolled` (it is not at its beginning), `menu` (what the
button of the main menu has opened: `closed`, `popover` or `sheet`),
`updates.pull` (whether the page can be pulled down: `on`, `off` or
`refreshing`), `updates.fills` (what the page shows has its height),
`installed.stack`, `updates.n_rows`, `updates.sections` (the sections
offline-firmware, offline, online and online-firmware, each with `kind`,
`title-cut` (its title does not fit and is cut off),
`visible`, `button`, which is `update`, `download` or `cancel`, `progress`,
that of its Cancel, and `rows`), `updates.upgrade` (the upgrade banner: `visible`, `box`, which is `download`, `downloading`, `install` or `pending`, and `progress`, `none`, `unknown` or a percentage), `search.ids`,
`category.tiles`, …; a list is compared as its items joined with commas,
and in `[expect]` a number picks an item of a list, as in
`extras.rows.0.app.state`)
or `jobs`, `ops` (pending install, uninstall, update and upgrade jobs) or
`network`.

The category page is described by counts rather than by its tiles, as it
has hundreds: `state` (`loading` while it shows only loading tiles,
`ready`, `empty`), `tiles` (tiles with an app, in all sections),
`placeholders`, `distinct` and `duplicates` (apps shown more than once),
`first` (the first app of the grid), `scroll` and `at_end`, plus `rows`,
one per tile on screen with an app (the tiles the grid has bound, and those
of the sections above it), for `rows-kept`. A category row is identified
by the app object its tile shows, as the grid binds its tiles to other apps
while it scrolls. Its events are `load-start`, `refresh-start` and
`tiles-replaced`.

The search page has `stack`, `rows`, `ids`, `scroll` and `more` (the row
saying how many more matches there are is shown).

The overview has `stack` (`empty` when it says there is nothing to show,
`loading` while no section shows an app, `ready`), `featured`, `curated`
and `recent` (the IDs each section shows, none while it is hidden), `tiles`
(their number) and `rows`, one per tile with an app, identified by the
tile widget, so that a tile made again for the same app counts as rebuilt.
Its event is `load-start`.

The extras page has `stack` (`spinner`, `results`, `no-results`,
`failed`), `rows` and `ids`.

The Installed page has `stack`, `scroll` and `sections` (`progress`,
`apps`, `system`, `addons`, `web`), each with `visible` and `rows`. A row
of an app list (Installed, Updates, search, extras) has `app` (the object's
own `state` among its members), `state` (the state the row shows, which
the store derives while an operation runs), `progress` (the progress it
shows, which the store derives too: `none`, `unknown` while it pulses, or
a percentage), `visible` and `button`.

Rules of `[expect]`:

| Rule | Meaning |
|---|---|
| `sequence <path> [@mark] <regex>` | the de-duplicated values of the path over the segment, joined with spaces, match; a list is written as its items joined with commas, `(off)` as `:off`; for `details.*` only frames of the ready page of the app shown last count, starting with the frame on screen when the segment began |
| `rising <path> [@mark]` | the percentages of the path over the segment never go down, whatever it shows between them |
| `never <predicate> [@mark]` | never holds in the segment |
| `eventually <predicate> [@mark]` | holds at some point of the segment |
| `count <event>[:<detail or job type or app id>] [@mark] <op> <n>` | number of events; `count job-added:GsPluginJobListApps @op <= 2` counts the jobs of one type the job manager got, `count job-added @op <= 8` all of them |
| `spinner-phases <page> [@mark] <op> <n>` | times the page's stack went to the spinner while shown |
| `rows-kept <page> [@mark]` | once the page shows its list, no spinner, no empty list and no row rebuilt for an app (installed, updates, search, extras, category and overview; the last two show their list while `state=ready` and `stack=ready`, and an app is compared within its section) |
| `time <predicate> [@mark] <op> <ms>` | time from the start of the segment to the first frame where the predicate holds (scaled) |
| `xfail <reason>` | the flow is expected to fail, for a known bug |

Invariants checked in every flow:

- every step ran and the application quit cleanly;
- I1: the details page never shows Cancel without a pending install,
  update, uninstall or upgrade download for its app (or the app queued for
  install) for longer than 100 ms;
- I2: the ready details page never shows an empty button area;
- I3: at each checkpoint, all objects shown for one app ID have the same
  state (the pages named, or the visible page and the details page);
- I6: a list shows a key at most once within a section, and at most once
  across a page apart from rows sliding shut; a row sliding shut is gone
  or hidden within 1 s (times `FLOW_TIME_SCALE`), also when the page or
  the window was left meanwhile;
- I5: no frame comes more than `FLOW_FRAME_BUDGET_MS` (times
  `FLOW_TIME_SCALE`) after the previous one once the script runs. The
  trace records every frame which took over 50 ms. `run.sh` sets the
  budget to 250 ms unless it is set; set it empty to only report the
  longest frame (see "The frame budget" below).

Catalogue keys (`[catalog]`): `profile=flatpak` turns on the Flatpak-like
behaviour of the switches below; `install_ms`, `uninstall_ms`, `update_ms`
(duration of an operation), `refine_ms`, `slow_refine_ms` (added when the
permissions or the data size are asked for), `list_updates_ms`,
`refresh_ms`, `search_ms` (a search), `category_ms` (the apps of a
category), `upgrade_ms` (the download of a distro upgrade), `job_tail_ms` (the job goes on after the operation),
`state_at=op-done|job-end`, `uninstall_progress=none`,
`new_object_after_op`, `installed_changed_after_op`, `serial_ops`,
`refresh_cached_after_op`, `refine_state_at_start` (a refine sets the
state it read when it started, over one set meanwhile), `export_desktop_ms`,
`refresh_makes_updatable=<id>`, `lookup_ignores_updates=true` (a state
lookup finds an updatable app installed, as Flatpak's does),
`updates_need_network=true` (the list of updates is empty while the network
is off, as libflatpak's), `branch_when_installed=<branch>` (an
installed app has that branch, an available one none, so an install gives
the app another unique ID), and `generate=<n>` with
`generate_categories=<list>` for n available apps `org.flows.Tile001` on.
App groups take `name`, `summary`, `state=available|installed|updatable`,
`offline=true` (an update installed offline, under Requires Restart, whose
download leaves it with nothing more to download),
`needs_reboot=true` (its update needs a reboot),
`kind=desktop|addon|runtime|os-update|os-upgrade|package` (`os-update`: the operating system, whose update is listed as any other, as rpm-ostree's with `offline=true` and `needs_reboot=true`; `os-upgrade`: a distro upgrade, which only the Updates page lists, with its `version=`; `package`: a plain package of the system, a generic component with no desktop file, which the generic-updates plugin groups under its System Updates proxy when it is updatable, as it does PackageKit's; the plugins update the proxy's packages one after the other), `desktop=false` (no desktop file, so no Open
button), `launchers=<list>` (more launchers, exported as
`<id>.<launcher>.desktop` with `X-Flatpak=<id>`, which the app's data does
not list, as LibreOffice's Writer and Calc), `categories=<list>` (desktop categories, such as
`Game;ActionGame`), `featured=true` and `curated=true` (found by the
overview's featured and curated queries; a featured app has a 128 px icon,
which the carousel needs), `released_days_ago=<n>` (its release date,
found by the overview's recent query for up to 30 days), `provides=<list>`
(tags such as MIME types, found by the extras page) and
`repository=<name>` (for `fake repository`), `addons=<list>` (the IDs
of other groups, with `kind=addon`, which the details page lists as the
app's addons) and `screenshots=<list>` (image files, from the directory
of the flow file; each is a screenshot with a 624x351 thumbnail, the
source image with no size, and the caption `<name>-<n>`),
`untranslated=true` (it has translations, but none in the user's language). The overview shows the
curated section with 6 apps or more and the recent one with 12. A group
`[app <id>@<origin>]` is the same app from another source: an alternate
with that origin and the packaging format `flatpak`, as an app offered by
both Flathub and Fedora's Flatpaks (the catalogue's own source is
`dummy-catalog`).

Flatpak keys (`[flatpak]`, instead of `[catalog]`): `remote=<name>` (a test
repository, such as `app-with-runtime`, which has `org.test.Chiron` and its
runtime), `installed=<IDs>` (space separated, installed before the
application starts), `metadata_delay_ms` (added to each fetch of an app's
metadata from the remote, as for its permissions), `list_delay_ms` (added
to each listing of the refs of the remote, as for Flathub) and
`install_tail_ms` (the install job goes on after the transaction, as
flatpak prunes the repository and runs the triggers), `silo_rebuild_ms`
(added to each build of the silo but the first, as for Flathub) and
`refresh_delay_ms` (added to each download of the metadata of a remote by
a refresh, as for Flathub on a slow connection). The delays only exist in a
build with the UI trace. `remote_without_summary=<name>` adds a second
remote, a copy of the repository without its summary, whose metadata
flatpak can never download.

Atoll's system updates (`[atoll-updates]`, beside `[catalog]`): the plugin
`atoll-updates` runs against a state file of its own instead of the
system's. `state=` is that file's JSON, on one line; `looked=` and
`installed=` are what it becomes a second after a look or an installation
was started. `BOOT` stands for the ID of this boot, `NOW` for the time.

The flows
---------

| Flow | Guards against |
|---|---|
| F1 open details | Cancel shown on open (B1, R1), page waiting for the slow refine (B6) |
| F2 install | Install coming back, bare Uninstall before Open (R13) |
| F3 uninstall | Remove coming back (B2), no uninstall progress (B3), Cancel left behind (B1) |
| F3b uninstall, state known at the end of the job | no buttons while the new state is looked up (B3, R7) |
| F4 cancel an install | a cancelled install leaving a job behind |
| F5 queued install, then cancel | Cancel stuck and quit hanging (R2), a second install (R3) |
| F6 install while another runs | a reload switching the waiting app's page (R8) |
| F7 update all | Updates spinner again after the update (B5) |
| F8 Installed during an update | Installed page flicker (B4) |
| F9 Updates during a background check | Updates spinner twice (B5), list kept stale (8873ddeaf) |
| F10 category open and scroll | a second load or a rebuild of the tiles, apps missing or shown twice, the scroll position lost on the way back |
| F11 search | results of an earlier term overwriting the last one, rows rebuilt for an unchanged term, the result row and the details page disagreeing after an install |
| F12 refresh twice | the refresh button doing nothing after the first check |
| F13 refresh after a failed list | the page taking a failed load for running forever |
| F14 refresh after an update | the refresh button or Update All dead after an update which finished, failed or was cancelled |
| F15 refresh during a load | a check lost in a background load |
| F16 refresh after a load done again | a load done again leaving the page stuck |
| F17 leave the page during a check | the page stuck in the checking state, the badge of the Updates tab not counting what the check found |
| F18 install before the permissions are known (real Flatpak) | an Install button which does nothing while the permissions are fetched |
| F19 uninstall right after an install (real Flatpak) | an uninstall during the end of the install job taken for leaving the install queue, so never run, and no sign of it on the page |
| F21 details page after an uninstall (real Flatpak) | the refs of the remote listed again after the uninstall, once or more, which the reload of the pages and a details page opened meanwhile wait for |
| F23 search kept across a change | the search rows made again, the scroll position lost or the spinner shown when the plugin's data changes (02-S15) |
| F24 category kept across an install | the tiles replaced, the page loading again or losing its scroll position after an install from a details page opened from it, every query run again for the install (02-S16, S19) |
| F25 overview without an empty flash | a section of the overview empty, its tiles made again or the page loading again after an install (02-S17) |
| F26 far fewer jobs after an operation | every page loading again after an install (02-S19: 12 to 15 jobs) |
| F26b the same with the real Flatpak plugin | the burst of changes the installation's monitor reports running the shown queries once per change, once the loader's 5 s delay is gone |
| F27 a repository disabled | an app of a disabled repository shown as available until its page is loaded again |
| F28 extras kept across an install | the extras page searching again and making its rows again after an install from one of them |
| F29 category after its prefetch | the category listed again when it opens, to get the records of the apps the prefetch kept only the keys of; the sections chosen before the records are there |
| F30 origin button across installs | the origin button (the Source dropdown) greyed out, or hidden, and shown again each time the details page loads its app again after an operation; the page switching to another instance of the app on such a load |
| F30b the same with the real Flatpak plugin | the same, while the installation's file monitor fires after the install |
| F31 details during a rebuild of the silo | the details page opened after an install waiting for the silo to be built again for the installed app (real Flatpak) |
| F32 uninstall shown while it runs | an app shown available, with Install, on the details and Installed pages as soon as the operation on it is done, while its uninstall job still runs |
| F35 details from a file and a link (real Flatpak) | the details page of a Flatpak bundle, or of an appstream:// link, not shown, shown as failed, or shown with Cancel, as the page loads the app first without a key |
| F36 install an addon | the row of an addon on the details page not showing its install or its progress, or showing Install again after it |
| F37 live updates never ask for a restart | a live update, such as every Flatpak update, shown under Requires Restart with Restart & Update while the store has its key but not yet its record; a reboot or a restart-required notification after updating live updates |
| F38 download a distro upgrade | the upgrade banner not showing the download's progress, a Cancel which does not stop it, or the upgrade not ready to install after it; the download running outside the store's jobs |
| F39 download offline updates | the rows not showing the download, a Cancel which does not stop it, or the section not offering Restart & Update after it; the download running outside the store's jobs |
| F40 update the System Updates proxy | the proxy's row, whose packages the plugins update in its place, not showing the update, showing it again for each package, its progress going back with each package, or the row updatable again, with Update, when the last package is done; a Cancel which does not leave it updatable |
| F41 Open after an install (real Flatpak) | Open insensitive after the install is done, as GLib's index of the desktop files has not seen the exported desktop file (#50) |
| F42 install while the details page refines | a click on Install lost while the slow refine of the app runs: no install job, Install shown again (#51) |
| F47 details while refreshing (real Flatpak) | the details page opened while the refresh button of the Updates page downloads the metadata waiting for the download to end |
| F48 category opened again | the category page opened again from the overview scrolled down to a tile which kept the focus, out of view, from an earlier visit, as the page did not scroll up |
| F54 operations with a remote without a summary (real Flatpak) | "Unable to install: invalid app format" after an install and an uninstall that worked, for another remote whose metadata could not be downloaded |
| F55 no stale-check notification with downloads off | "Could Not Check for Updates Recently" every day, as on each resume from sleep, with automatic downloads turned off, blaming a metered network, power saver mode or game mode |
| F56 no repeated stale-check notification after a restart | "Could Not Check for Updates Recently" shown again within the day after Software started again, as the time of the last notification was only kept in memory; shown every hour by a background service which exits and starts again |
| F57 no reminder of known updates with Manual updates | "Updates Available to Download" every 14 days with automatic downloads turned off, although the user checks and downloads updates themselves |
| F58 critical update still notified with Manual updates | none: guards that the reminder of critical updates stays when F57's is gone |
| F59 details icon arrives | the icon of an app, downloaded after its details page was opened, never replaced the generic one (`fake icon <id>` gives the app another icon and says it is ready, as the icon downloader does; `details.icon`, the name of the icon the header shows) |
| F60 details title shows no text cursor | the selectable title of the details page took the focus when the page was opened, and drew a text cursor after the app name (`details.title_focus`, whether the title holds the focus) |
| F61 details of an installed app from a link | the page of an installed app opened from a link switched to another source of the app with the preferred packaging format, and offered to install it: the Firefox snap shown as the Flathub Firefox (#82); a link `catalog://<id>` gives a new object for the app, as the snap plugin does |
| F69 main menu on a phone | the menu as a popover far from the thumb, its button stuck after the sheet is closed (needs Priel) |
| F70 pulling the updates down | not looking for updates, or offering it without a network (needs Priel) |
| F71 repositories with large text | whose installation a repository is cut off |
| F72 up to date on a phone | the page at the top instead of in the middle, inside of what can be pulled |
| F73 details of the system updates | the dialog opening scrolled down to the first package, past what is waiting and why |

Proof: each flow against the fix it guards
------------------------------------------

A flow proves something only if it fails without the fix it guards. Each
one was run on the commit before its fix and on the fix, with the harness
cherry-picked onto both (2026-09-25). F12 to F17 were written with the
harness and run on each of the three fixes, which follow them on the branch;
all six fail before the first:

| Flow | Fix | On the commit before | On the fix |
|---|---|---|---|
| F1 | fce6db3f1 | 3ac2f720f: FAIL, Cancel without a job for 1.5 s on opening an available and an updatable app (I1) | PASS |
| F3b | 56e0fe621 | 6d07a9fcf: FAIL, empty button area while the state is unknown (I2), buttons `open,trash cancel (none) install` | PASS |
| F5 | 0199008f7 | b78d85802: FAIL, the application does not quit (killed after 120 s): the dequeue job stays in the job manager | PASS |
| F6 | 84e510071 | 56e0fe621: FAIL, the page shows an object of the queued app in the available state after the reload | PASS |
| F7 | a89c5f341, 8873ddeaf, c937a6969 | 438252a59: FAIL, a second spinner phase after the update | c937a6969: PASS |
| F9 | the same | 438252a59: FAIL, the update appearing during the first load is never listed, a spinner phase for the background check | c937a6969: PASS |
| F8 | 8a8124fc8 to 97a92af2c | c937a6969: FAIL, the list replaced by the spinner during the update | 97a92af2c: PASS |
| F7, empty list | gs-updates-page: Show up to date once the last update is installed | its parent: FAIL, the list view without a row at 5.4 s and 8.8 s | PASS |
| F12, F14, F15, F16 | gs-updates-page: Allow checking for updates again after a check | its parent: FAIL, the second press of the refresh button starts no check and no load | PASS |
| F13 | gs-updates-page: Finish a load whose list of updates failed | its parent: FAIL, the refresh button after the failed list leaves the page on the spinner | PASS |
| F17 | gs-updates-page: Load the updates after a check on any page | its parent: FAIL, the badge stays at 1 after the check and a reload | PASS |
| F18 | gs-details-page: Allow installing before the permissions are known | its parent: FAIL, `install(off)` for the 3 s of the metadata fetch, the click refused | PASS |
| F19 | gs-plugin-loader: Uninstall an app whose install job has not ended yet, and gs-details-page: Show an uninstall which waits for another job | before both: FAIL, the uninstall job leaves the job manager at once without running, the app stays installed, `open,trash` for good; with the first only: FAIL, `cancel` 3 s after the click | PASS |
| F21 | flatpak: Keep the listed refs of the remotes when no remote changed | its parent: FAIL, the refs of the remote listed twice after the uninstall, the details page opened meanwhile shown after 1.5 s and the jobs done after 1.5 s (0.1 s with the fix) | PASS |
| F30 | gs-details-page: Keep the origin button across a reload of the page | its parent: FAIL, the button greyed out after the install until the alternates were loaded again, `shown shown:off shown` | PASS |
| F32 | gs-state: Show an uninstall until its job ends | its parent: FAIL, the details page shows the app available 2.0 s after the click and the Installed page's row available with the job still running, 1.5 s before the job ends | PASS |
| F40 | gs-store-runner: End the operation on a proxy with its last package | its parent: FAIL, the row's progress goes back to 0% with each package, as the operation ends and starts again, and the row is updatable again, with Update, when the last package is done | PASS |
| F47 | flatpak: Refresh the metadata in the background lane | its parent: FAIL, the details page opened 0.5 s into the 4 s download shown after 3566 ms | PASS, 34 and 69 ms |
| F48 | gs-category-page: Scroll up when the category is opened again | its parent, with the `focus` step: FAIL, the page opened again at 394 px, the focused tile at the bottom of the view | PASS |
| F55 | update-monitor: Don't say updates could not be checked when they are off | its parent: FAIL, `count notification:updates-available is 1, expected == 0`, "Could Not Check for Updates Recently" as the network goes away | PASS, three runs |
| F56 | update-monitor: Notify once a day also across restarts | its parent: FAIL, `count notification:updates-available is 1, expected == 0`, three runs | PASS, three runs |
| F57 | update-monitor: Remind of known updates only when downloads are on | its parent: FAIL, `count notification:updates-available is 1, expected == 0` | PASS |

F6 as first written passed on the commits before 84e510071 as well, and was
changed until it did not. F2, F4, F10 and F11 guard no past fix. F3 was
written for b78d85802, 0e22264e6 and c1059d105, which are in the Flatpak
plugin, where the dummy catalogue cannot see them; b78d85802 is covered by
the `app-with-runtime` case of the Flatpak tests. F30b passes on the parent
of the F30 fix as well: the local test repository loads the page and its
alternates again within one frame, so no frame shows the button greyed out.
F41 and F42 pass on a95cabf1d, the commit #50 and #51 were seen at, as
well (3 runs each, 2026-10-03): the desktop file of the local test
repository is known in the frame the install ends, and the dummy
catalogue's slow refine does not refuse the click. They guard the
symptoms, but do not reproduce them.

F23 to F28 describe the target of Stages 5 and 6 and were written before
it (2026-09-27, on `wip/stage4`); each is marked `xfail` until the commit
named below, which must turn it into a PASS and drop the mark (an XPASS
fails the run). On the base, each fails as follows:

| Flow | On the base | Expected to pass after |
|---|---|---|
| F23 | rows of the search made again 5 s after the change; 6 list jobs for it | 5.3 (rows), 5.9 (jobs) |
| F24 | 7 list jobs while the details page shows, the reload loading every page | 5.4, 5.9 |
| F25 | the overview loads again (`load-start`), its tiles are made again, 5 list jobs | 5.6, 5.9 |
| F26 | @op: 7 list jobs, 14 refines, 24 jobs in all | 5.9 |
| F26b | @op: 6 list jobs, 10 refines, 19 jobs in all (real Flatpak) | 5.9, which must not merge before it passes |
| F27 | the app stays available on its page after its repository is disabled | 6.1 to 6.3 |
| F28 | the extras page's rows made again by the reload after the install | 5.10 |
| F63 Atoll's system updates | the refresh button not looking for them, the restart offered before the installation or as "Restart & Update", a second notification beside the one of atoll-updates |

After 5.9 no page reloads, and only what is shown is loaded again. The
Installed and Updates pages watch their lists in the background for the
tab badge (5.8), and the reducer keeps both current across a change of
the installation which a source reports while it runs an operation of
the application, or after its job ended for a change requested before
the end, however late the report comes (ARCHITECTURE.md, 5.3): the
operation already applied it to them. F24 passes with that. The
metadata part of such a change is no change either, so the details page
does not refresh for the dummy plugin's reload after the install: F26
passes with that. F23 passes since its bound counts the 3 list jobs
(search, installed, updates) such a change runs: it comes from no
operation, as another program installing an app would, and both lists
load again by design. The Updates list must, as the tab badge counts it
(F17); the Installed list does so its page opens without a load.

F26b passes since "flatpak: Report a change of the installation once":
Flatpak reloaded again after each load of the alternates while its file
monitor still fired after the install, 2 to 4 times, and the alternates
and the details page loaded again each time (4 list jobs, 20 refines, 25
jobs in all). The plugin now handles a change once, by the stamp of the
installation's `.changed` file, and one its own operation made and
refreshed its caches for is not reported again.

F27 passes since 6.1: a change of the installation which no operation of
the application made looks up the state of the keys of its source which
views watch, here the app on the details page, and the plugin honours the
lookup whatever state its object has, as Flatpak does.

The frame budget
----------------

I5 is meant to catch a blocked main loop, such as the one-second sleeps the
dummy plugin used to do in the main thread, not to measure smoothness: that
is the job of the scroll bench on the GPU. Under software rendering in the
test container (headless mutter, all cores of an 8 core machine), the
longest frame after the start of the script was 121 ms in 63 flow traces
from 7 runs (2026-09-25), and 46 of them had no frame over 60 ms. The
slowest frames come when a page is first built (the details page in F1,
the category page in F10). The budget of 250 ms leaves twice that margin
and still fails any blocking call of a quarter second or more; with
`FLOW_TIME_SCALE=3`, as in CI, it is 750 ms. If a slower machine fails I5
alone, raise the time scale rather than the budget.
