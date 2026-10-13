# Bugs we found in upstream GNOME Software and libadwaita

While working on this fork we ran into bugs and slow spots that are also in
upstream GNOME Software `main` and in libadwaita. They are collected here and
as issues in this fork's tracker, labelled
[upstream-main](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues?label_name[]=upstream-main).

We don't report them upstream. This fork, and the digging behind this list,
was done with the help of generative AI, which GNOME Software (see
[their policy](https://gitlab.gnome.org/GNOME/gnome-software#use-of-generative-ai)) and libadwaita don't
accept. If one of these bothers you and you want to take it upstream, please
check it yourself and write the report in your own words, following the
[GNOME issue reporting guidelines](https://handbook.gnome.org/issues/reporting.html).
Don't copy text from here or code from this fork.

Each entry says how we found it: seen on a real system, measured, or found by
reading the code. The last kind hasn't been reproduced, so treat it as a lead.

Code references are for GNOME Software `main` at 4b2513e01 (2026-09-23).
Measurements were taken on that commit, built in a Fedora 45 container, with
GTK 4.24 and libadwaita 1.10 under a headless mutter at 1920x1080 with
software rendering (llvmpipe), three runs each, unless said otherwise. On a
real GPU everything is faster, but the ratios hold.

## GNOME Software: bugs

### Remove button comes back after uninstalling a Flatpak app

Found: seen on a real system (Fedora 45, Flatpak app from Flathub, system
installation), with this fork's build based on 51.0. The code involved is the
same in `main`.


Steps to reproduce:

1. Open the details page of an installed Flatpak app.
2. Click Remove and stay on the page.

What happens: now and then the Remove button comes back a bit later, as if the
app were still installed. Clicking it again does nothing visible, and the log
shows `application system/flatpak/flathub/<app>/stable left in removing helper`.

What I expected: the page shows Install once the app is gone.

How often: not every time, it depends on timing.

The uninstall runs on the flatpak plugin's long running worker
(`uninstall_apps_thread_cb()` in `plugins/flatpak/gs-plugin-flatpak.c`).
Between the undeploy and the refresh at the end, a refine on the main worker
can find the ref in the `installed_refs` cache, which still has it, and set
the app back to installed. The file monitor only sets `changed_while_busy`
while the installation is busy, and the refine after the uninstall passes
`force_state_update=FALSE`, so nothing corrects it. The second click fails in
`flatpak_transaction_add_uninstall()` with `FLATPAK_ERROR_NOT_INSTALLED`, which
is cleared without a message, and the app stays in the removing state.

There is a second way to get there. After an install, a query from another
page can create and cache a second copy of the app, marked as installed,
while the details page keeps the copy it was opened with. The uninstall only
updates the page's copy. When the page reloads afterwards, it lists the
app's alternates and gets the cached copy, whose state isn't looked up again
because refining only does that when the state is unknown, so the page
switches to it and shows Remove. The plugin cache is only invalidated at the
end of the busy period, from an idle callback in `gs_flatpak_set_busy()`,
which runs after the reload when the main loop is busy.

This fork fixes the second way in the Flatpak plugin: once an install,
update or uninstall is done, it also looks up the state of the copy the
plugin cache holds, if that isn't the copy the job was given ("flatpak:
Look up the state of the cached instance after an operation"). An earlier
attempt emptied the whole plugin cache each time an operation of the
transaction was done. That left the pages with even more copies which no
job updates, and was reverted.

### Details page jumps to the top and reloads the screenshots after installing

Found: seen on a real system while testing this fork, before it was fixed
here. The code is the same in `main`.

Related upstream: [#2370](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2370) (closed), [#3004](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3004) (closed), [#2983](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2983) (closed).

Steps to reproduce:

1. Open the details page of an app that isn't installed and scroll down a bit.
2. Click Install and stay on the page.

What happens: about five seconds after the install finishes
(`GS_PLUGIN_LOADER_RELOAD_DELAY`), the page jumps to the top, shows the
loading spinner for a moment, and the screenshots start over from the first
one.

What I expected: the page stays where it is and only the buttons change.

How often: every time.

`gs_details_page_reload()` (`src/gs-details-page.c:2182`) goes through
`gs_details_page_load_stage1()`, which scrolls up (2160) and shows the loading
state. The screenshot carousel removes all screenshots and downloads them
again on every load (`src/gs-screenshot-carousel.c:210`).

### Cancelled back swipe on the details page opens it again and loses the back history

Found: seen on a real system (two-finger touchpad swipe) while testing this
fork. The code is the same in `main`.

Related upstream: [#2052](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2052) (closed), [#1969](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1969) (open).

Steps to reproduce:

1. From the overview, open an app's details page and scroll down a bit.
2. Start a back swipe and let go before it goes through.

What happens: the details page scrolls to the top as if it had been opened
again, and the back button no longer leads to the overview.

What I expected: the page stays as it was.

How often: every time a swipe is cancelled.

The leaflet changes its visible child before the swipe threshold and back
again, and `src/gs-shell.c` handles both changes as page switches. Acting on
visible-child changes only once the leaflet's transition has finished avoids
it.

### rpm-ostree: second and later packages in one install job are marked as done too early

Found: by reading the code, not reproduced.

Steps that should show it: on an rpm-ostree system, queue two or more layered
package installs while offline, then go online so the queue is flushed as one
job.

What should happen: the second package is marked as installed while the daemon
is still working on it, and an error for it is lost.

In `install_apps_thread_cb()` (`plugins/rpm-ostree/gs-plugin-rpm-ostree.c:1910`)
`tp` is created once, before the loop over the apps (1921), and the wait loop
(821) stops once `tp->complete` is set. After the first app it stays set.
`options` and `local_filename` also carry over from one app to the next.

### rpm-ostree: cancelling can freeze the window for up to 25 seconds

Found: by reading the code, not reproduced.

`cancelled_handler()` (745) calls `gs_rpmostree_transaction_call_cancel_sync()`
(749) with the default D-Bus timeout, in the thread that cancelled, which is
usually the main thread. If the daemon is slow to answer, the window hangs
until it does or the call times out.

### Installs of the same priority run in reverse order

Found: by reading the code, not reproduced.

Steps that should show it: start installing three apps quickly one after the
other.

What should happen: they install newest first. I'd expect the order I clicked
them in.

`g_queue_insert_sorted()` in `lib/gs-worker-thread.c` puts a new task before
the first one with the same priority.

### Queued installs are installed a second time when the network comes back

Found: by reading the code, not reproduced. Related upstream:
[#2845](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2845) (open),
a tracker that lists this code for checking; it doesn't report a double install.

When the network comes back, the queue flush also picks up apps whose install
job is only waiting, and installs them again.

### Install queue is not flushed again after a failed or cancelled refine

Found: by reading the code, not reproduced.

If refining the queued apps fails or is cancelled during a flush, the "flush
in progress" cancellable in `lib/gs-plugin-loader.c` is never cleared. Later
flushes are skipped until GNOME Software restarts, so queued installs wait
that long.

### A newly installed featured apps list is ignored until the AppStream data changes

Found: by reading the code, not reproduced.

Related upstream: [#1649](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1649) (closed), [!1309](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1309) (merged).

The merge components (the featured apps list) are applied as a fixup and are
not part of the silo GUID. Installing a new featured list doesn't rebuild the
silo, so the overview keeps the old list until the AppStream data changes for
some other reason.

### Flatpak self-test sometimes fails with an assertion on plugin dispose

Found: seen in test runs, about once in 40 runs of `app-with-runtime`.

The flatpak plugin can ask for a reload after shutdown, from the file monitor
or a finished operation. Disposing the plugin then hits
`g_assert (priv->reload_source == NULL)` (`lib/gs-plugin.c:189`), and the test
fails before any transaction runs.

### Details page shows Cancel instead of Install while the app is being refined

Found: seen on a real system (Fedora Silverblue, this fork's build based on
51.0), where the fork shows the page earlier and so makes it last longer. The
code is the same in `main`. Upstream already has
[#2953](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2953).

Related upstream: [#2983](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2983) (closed).

Steps to reproduce:

1. Open the details page of an app that isn't installed.

What happens: the page shows a Cancel button instead of Install for as long
as the refines started for the page run. With a slow network that can take a
while.

What I expected: Install from the start.

`gs_details_page_app_has_pending_action()` (`src/gs-details-page.c:252`)
counts every job in the job manager that contains the app.
`job_contains_app_by_unique_id()` (`lib/gs-job-manager.c:147`) also matches
refine jobs (165), so the refine for the reviews and sizes that
`gs_details_page_load_stage2()` (1952) starts once the page is shown counts as
a pending install, as does a refine of the same app started by another page.

### Cancelling a queued install leaves a job in the job manager for good

Found: by reading the code, while looking into a Cancel button that stayed
on the details page of this fork's build. Checked with a test on the dummy
plugin in this fork. The code is the same in `main`.

Related upstream: [#1830](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1830) (closed), [#2845](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2845) (open).

Steps that should show it:

1. Go offline.
2. Open the details page of an app that isn't installed and click Install.
   The app is queued.
3. Click Cancel.
4. Go back and open the app's details page again.

What should happen: the page shows a Cancel button, which does nothing,
instead of Install, until GNOME Software is restarted. `gnome-software --quit`
doesn't finish either.

What I expected: Install, and quitting to work.

The Cancel button of a queued app runs an uninstall job
(`gs_details_page_app_cancel_button_cb()`, `src/gs-details-page.c:2295`).
`gs_plugin_loader_job_process_async()` adds every job to the job manager
(`lib/gs-plugin-loader.c:3023`), and the job manager only drops a job when it
emits `completed`. For an uninstall which only takes the app out of the
install queue, `job_process_cb()` returns early (3091) and the job never
runs, so it never emits `completed` and stays in the manager. The details
page counts it as a pending action for the app. On quit,
`gs_job_manager_shutdown_thread()` (`lib/gs-job-manager.c:652`) waits until
the manager has no jobs left.

### No buttons and no progress on the details page at the end of a Flatpak uninstall

Found: by reading the code, while looking into "no progress while
uninstalling" reported on this fork's build. The code is the same in `main`.

Related upstream: [#3004](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3004) (closed).

Steps that should show it:

1. Open the details page of an installed Flatpak app.
2. Click Remove and stay on the page.

What should happen: once the app itself is removed, the header shows no
button and no progress until the rest of the transaction and the refresh
after it are done, and then Install.

What I expected: the Cancel button and the progress stay until Install can
be shown.

When the uninstall operation is done, `_transaction_operation_done()` sets the
app to the unknown state (`plugins/flatpak/gs-flatpak-transaction.c:675`). The
real state is only looked up in `uninstall_apps_thread_cb()` after the
transaction's triggers and pruning, `gs_flatpak_refresh()` (1778 in
`plugins/flatpak/gs-plugin-flatpak.c`) and the refine after it (1796). For the
unknown state, `gs_details_page_refresh_buttons()` (`src/gs-details-page.c:1034`)
hides Install and Remove, `gs_details_page_refresh_progress()` (338) hides
Cancel and the progress, and `gs_details_page_app_has_pending_action()`
returns FALSE for it (258), so nothing is left.

### Details page loses the progress of an install that waits behind another one

Found: by reading the code, not reproduced.

Related upstream: [#3004](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3004) (closed).

Steps that should show it:

1. Start installing a Flatpak app.
2. While it installs, open the details page of a second one, click Install
   and stay on the page.

What should happen: when the first install ends, the page reloads and
switches to another copy of the second app. The install job doesn't update
that copy, so the page shows no progress and doesn't notice when the install
is done.

What I expected: the page shows the progress of the second install and its
end.

An install job sets its apps to the queued state before it runs, and they
stay queued while the job waits. `gs_details_page_reload()`
(`src/gs-details-page.c:2182`) skips the reload while the app is installing,
removing, downloading or purchasing, but not while it is queued. The reload
lists the alternates of the app, and `gs_details_page_get_alternates_cb()`
switches the page to the matching copy if it isn't the one shown (915). After
the plugin cache was emptied at the end of the first install, that is a new
object which the waiting job doesn't know.

### Opening a file or URL on the details page doesn't cancel loading the previous app

Found: by reading the code, not reproduced.

Related upstream: [#2260](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2260) (open).

Steps that should show it: open an app's details page, and before it has
loaded, open a `.flatpakref` file or an `appstream:` URL.

What should happen: the refine of the first app finishes while the page has
no app, and the page shows the "failed to retrieve information" page with
"(null)" as the app ID, with criticals like
`gs_app_get_kind: assertion 'GS_IS_APP (app)' failed`, until the file is
loaded.

What I expected: the first app's loading is cancelled.

`gs_details_page_set_local_file()` (`src/gs-details-page.c:2118`) and
`gs_details_page_set_url()` (2134) set the page's app to NULL and start their
job with `self->cancellable`, but don't cancel it first, as
`gs_details_page_load_stage1()` does for a new app (2163).
`gs_details_page_load_stage1_cb()` then checks the kind and state of a NULL
app (2023).

### Uninstalling an app installed earlier in the same session shows the progress of its install

Found: by reading the code, here and in libflatpak, not reproduced.

Steps that should show it:

1. Install a Flatpak app.
2. Without restarting GNOME Software, remove it from its details page.

What should happen: while the app is being removed, the page shows the
progress the install ended with, for example a full bar with "100 %".

What I expected: an indeterminate progress with "Uninstalling…", as for an
app that wasn't installed in this session.

libflatpak reports no progress for an uninstall operation, and
`uninstall_apps_thread_cb()` (`plugins/flatpak/gs-plugin-flatpak.c:1584`)
sets the apps to removing (1615) without touching their progress. The
progress is only reset in `gs_app_set_state_recover()` (`lib/gs-app.c:1101`),
so an app installed earlier keeps the progress of its install, and
`gs_details_page_refresh_progress()` (`src/gs-details-page.c:431`) shows it.

### After installing, the remove button is first a text button and then changes into Open and a trash icon

Found: by reading the code, not reproduced.

Related upstream: [#1265](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1265) (closed).

Steps that should show it: install a Flatpak app with a desktop file and stay
on its details page.

What should happen: when the install is done, the header shows only an
"Uninstall…" text button. A moment later it changes into Open and a trash
icon.

What I expected: one change, from the progress to Open and the trash icon.

`_transaction_operation_done()` sets the app to installed as soon as it is
deployed (`plugins/flatpak/gs-flatpak-transaction.c:668`). Flatpak exports
the desktop file at that point, but GLib's desktop file index only learns
about it from a file monitor a little later, and
`gs_details_page_can_launch_app()` (`src/gs-details-page.c:992`) needs the
index. Until then Open is hidden, and with no other button visible
`gs_details_page_refresh_buttons()` turns the remove button into the
"Uninstall…" text button (1176). `gs_details_page_app_info_changed_cb()`
(2246) then refreshes the buttons.

### Details page shows the preferred source with Install for an app installed or being installed from another source

Found: seen on a real system (Fedora 45 Silverblue, 0 A.D.), then reproduced
on `main` at e6a469ccb (2026-09-27), on a category tile and on a search
result, and on this fork.

Related upstream: [#2983](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2983) (closed).

With an app offered by two sources, such as Flathub and Fedora's Flatpaks,
and Fedora's `packaging-format-preference` (`flatpak:fedora-testing`,
`flatpak:fedora`, `rpm`):

1. Open the app from a category or a search. The page shows Fedora's source.
2. Pick Flathub in the source popover and install.
3. Go back and open the app again from the same tile or search result,
   while it installs or after.

What happens: the page shows Fedora's source with an Install button, and
keeps it after the install from Flathub is done.

What I expected: Flathub's source, with Cancel and the progress while it
installs, and Open and Remove after.

The tile and the search result hold the object of the source they listed
before the install. When the details page picks the source itself,
`gs_details_page_get_alternates_cb()` (`src/gs-details-page.c:795`) only
counts the object it was given as installed (889); any other source the app
is installed or being installed from is ignored, so it keeps Fedora's
source, or moves to it as the preferred packaging format. In a fresh session
the lists prefer the installed source, which is why it only shows within the
session of the install.

### The system bus connection is unreffed once too often on every priority change

Found: seen in the log at quit in this fork's benchmark runs; the cause was
found by reading the code. The code is the same in `main` at e6a469ccb (2026-09-27), where it was
introduced by 902d3fada ("gs-application: Change threads' CPU niceness if
window is hidden", January 2026).

Related upstream: none known.

Steps to reproduce:

1. Start GNOME Software and open its window.
2. Hide the window and show it again a few times (close it and open it from
   the shell search or the launcher; with `--gapplication-service` the
   shell-loaded and window-visibility changes do the same).
3. Quit.

What happens: at quit the log has three
`g_dbus_connection_signal_unsubscribe: assertion 'G_IS_DBUS_CONNECTION (connection)' failed`
criticals and a failed `g_object_unref()`. They come from the update
monitor's UPower proxy (`g_dbus_proxy_new_for_bus_sync()` on the system bus,
`src/gs-update-monitor.c:1637`), which is being disposed after the plugin
loader released the last reference to the connection.

What I expected: no criticals, and the system bus connection stays alive for
as long as the plugin loader and its users need it.

How often: depends on the number of priority changes. Every
`gs_application_update_priority()` call takes one reference away, so a few
hide/show cycles are enough. In a long session the connection could be gone
in the middle of the session, for the update monitor's UPower proxy and for
every other user of the system bus connection.

`gs_application_update_priority()` (`src/gs-application.c:238`) declares
`g_autoptr(GDBusConnection) connection` (245) and assigns it from
`gs_plugin_loader_get_system_bus_connection()` (284). That function is
documented `(transfer none)` (`lib/gs-plugin-loader.c:2598`) and just returns
`plugin_loader->system_bus_connection`, so the application never owned a
reference, but the autoptr unrefs one when the function returns. The function
runs when a window is shown or hidden (307, 316), when the shell loaded (326)
and when the plugin loader's `system-bus-connection` property changes (336).

This fork fixes it by making `connection` a plain, unowned pointer
(432982755, "gs-application: Do not unref the system bus connection it
borrows").

### The Source button on the details page hides and reappears on every reload

Found: seen on a real system while testing this fork, before it was fixed
here. The code is the same in `main` at e6a469ccb (2026-09-27).

Related upstream: [#2983](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2983) (closed).

Steps to reproduce:

1. Open the details page of an app that isn't installed and is offered by a
   Flatpak remote, so that the Source button is shown in the header.
2. Click Install and stay on the page.

What happens: when the install is done, the page reloads and the Source
button disappears and comes back, first insensitive and then sensitive again.
With Flatpak the installation's file monitor causes several reloads after one
install, so the button flickers a few times. Each reload also sets a new
alternates query and can switch the page to another instance of the app,
which loads the page again.

What I expected: the button stays where it is and only changes when the list
of sources really changes.

How often: every install, and every other reload of the page.

`gs_details_page_reload()` (`src/gs-details-page.c:2182`) goes through
`gs_details_page_load_stage1()` (2153), which hides `origin_box`
unconditionally ("hide the alternates for now until the query is complete",
2167) on every reload, also the one after an install. Stage 2
(`gs_details_page_load_stage2()`, 1952) shows it again with
`gs_details_page_update_origin_button (self, FALSE)` (1969), which makes it
insensitive, until the alternates query returns and
`gs_details_page_get_alternates_cb()` (795) calls it with `TRUE`.

The callback also starts from scratch each time: it sets
`origin_by_packaging_format` to `FALSE` and empties the popover's list box
(812 to 813), and when an alternate that matches the page's app is a
different object ("This can happen on reload of the page"), or the packaging
format preference picks one, it calls `_set_app()` and refines, refreshes the
screenshots and the whole page again.

This fork fixes it by keeping the button and the list of alternates across a
reload of the same app (99303d8f2, "gs-details-page: Keep the origin button
across a reload of the page"). Its UI flow F30 (a8faf9312, "tests: Add a flow
for the origin button across installs") installs an app from its details
page, then a second one, and checks that the button stays shown and usable
once the page is loaded. Before the fix it failed with the button greyed out
after each reload.

### rpm-ostree: Restart & Update after a manual Download waits a long time with no progress

Found: seen on a real system (Fedora Silverblue), with this fork's build
based on 51.0; the cause was found by reading the code. The code is the same
in `main` at e6a469ccb (2026-09-27). The time it takes was not measured.

Steps to reproduce:

1. On an rpm-ostree system with OS updates available, open the Updates page
   and click Download.
2. When it is done, click "Restart & Update…".

What happens: for a long time nothing seems to happen and no progress is
shown, then the system restarts.

What I expected: a quick restart, as the update was already downloaded, or
at least progress.

How often: seen after a manual Download; not counted.

Download runs the update job with `NO_APPLY` and `INTERACTIVE`
(`src/gs-updates-section.c:454-455`), "Restart & Update…" runs it with only
`INTERACTIVE` (496-497). In the rpm-ostree plugin `update_apps_thread_cb()`
(`plugins/rpm-ostree/gs-plugin-rpm-ostree.c:1441`) the second job runs a
download-only `Upgrade` again (1479, 1483), then
`trigger_rpmostree_update()` (1332) runs an `Upgrade` with
`RPMOSTREE_OPTION_CACHE_ONLY` (1362), which deploys the update. That second
call has no progress: its `TransactionProgress` (1343) has neither an app nor
a download list, which is where the signal handler reports progress (693,
708-710). The background download is started without `INTERACTIVE`
(`src/gs-update-monitor.c:671-672`), so it does a full `Upgrade` (1479) and
the update is ready on reboot (comment at 1476-1478).

This fork doesn't change it. A fix would stage the update during Download,
or skip the repeated download and report progress for the deploy step.

### Back swipe from the details page fails when the pointer reaches a carousel on the page underneath

Found: seen on a real system (two-finger touchpad swipe) and measured on this
fork; the cause was found by reading the code. The leaflets and carousels are
the same in `main` at e6a469ccb (2026-09-27).

Steps to reproduce:

1. Open a category page with the featured carousel and wait until it shows
   the second app.
2. Open an app's details page.
3. Swipe back with two fingers, with the pointer where the carousel of the
   category page is.

What happens: the carousel takes the swipe first and goes back to the first
app, and only then does the details page follow the fingers again and the
swipe completes.

What I expected: the details page slides away, and the carousel stays.

How often: in this fork's bench before the fix, the carousel moved from app 2
to app 1 in 8 of 8 swipes with the pointer over it; after the fix it stayed
in 8 of 8. A swipe that starts on a carousel with nothing laid over it still
moves the carousel.

During the swipe the details page lies over the category page, and the
category page's widgets come under the pointer. Once that is the featured
carousel and it can move back, its swipe tracker gets the scroll events first
and takes the gesture until it reaches its first app; only then do the
events reach the leaflet again. In `main` the `details_leaflet` holds the `main_leaflet` and the
details page (`src/gs-shell.ui:113-124`, 343), the category page is on the
`main_leaflet`'s "sub" page (277, 315) and has a `GsFeaturedCarousel`
(`src/gs-category-page.ui:29`), and nothing sets the carousels' `interactive`
property. Also, the end of the swipe can start a second one on the
`main_leaflet`, which has `can-navigate-back` too (124) and keeps it during
the transition, and leaves the user on the overview.

This fork binds the carousels' `interactive` to the shell's
`transition-running` property while they are mapped ("gs-common: Keep
carousels still while a page slides over them", e58795ac5), which needs that
property (97448649e, "gs-shell: Add a property telling whether a page
transition runs"); `main` has no such property. The second swipe is fixed
separately in "gs-shell: Swipe one leaflet at a time" (129b6de80).

### rpm-ostree: a staged update of layered or overridden packages is not listed

Found: seen on a real system (Fedora Silverblue 45) with this fork, then
reproduced with `main` at f165e3d20 (2026-10-12) on the same system, using
`gnome-software-cmd updates`.

Steps to reproduce:

1. On an rpm-ostree system with no base OS update available, stage a change
   to layered packages, for example `rpm-ostree install cowsay`.
2. Run `gnome-software-cmd updates`, or open the Updates page.

What happens: no update is listed, though `rpm-ostree status` shows the
staged deployment (62 added packages here).

What I expected: System Updates with the packages of the staged deployment.

How often: 1 of 1 on `main`; on this fork before the fix it follows from the
code (the same `CachedUpdate` path), not counted.

`list_apps_for_update_sync()` (`plugins/rpm-ostree/gs-plugin-rpm-ostree.c:3107`)
builds the list only from the daemon's `CachedUpdate` property (3134, its
`rpm-diff` at 3189), and returns nothing when it has no checksum. That
property describes an update of the base commit; after a layering-only change
it is empty. A check (`rpm-ostree upgrade --check`, or one Software starts)
also rewrites it as a diff of the base commits only, so next to a base update
the overridden and layered packages (for example a Copr build of a package)
come and go from the list depending on which operation wrote it last. That
part was seen on this fork, not reproduced on `main` (it needs a new base
compose). The staged deployment is only used for the offline update state
(3849, 3872).

This fork lists a staged update from `GetDeploymentsRpmDiff` of the booted
and the staged deployment ("rpm-ostree: List a staged update from the
deployments' diff", fda656185). Related upstream reports:
[#1728](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1728) (layered
packages reported as updates, traced to
[rpm-ostree#1579](https://github.com/coreos/rpm-ostree/issues/1579), `--check`
being unreliable).

### Installed Updates lists every firmware update fwupd ever recorded

Found: seen on a real system (Fedora Silverblue 45, Dell Latitude 5310) with
this fork, then reproduced with `main` at f165e3d20 (2026-10-12) on the same
system, using the Installed Updates dialog's query from a local build of
`gnome-software-cmd`.

Steps to reproduce:

1. Install a firmware update with fwupd, at any time in the past.
2. Install an OS update and restart.
3. Open the "Software Updates Installed" notification, or run
   `gnome-software --mode=updated`.

What happens: the dialog lists, next to the OS update, firmware updates
installed long ago; here an SSD update from 2025-10-27, a system firmware
update from 2026-08-18 and a dbx update from 2026-09-17, under "Installed on"
the date of the OS update.

What I expected: only the updates installed since the last time.

How often: 1 of 1 on `main`; on this fork it was seen after OS updates until
the fix. The old results stay until fwupd drops them.

For historical updates the fwupd plugin asks fwupd for the result of every
supported device (`plugins/fwupd/gs-plugin-fwupd.c:810`) and lists each one
it gets (657). fwupd keeps a device's last result until a client clears it
with `fwupd_client_clear_results()`, which Software never calls, so old
results come back forever. Their install date is the device's creation time
in the history (`plugins/fwupd/gs-fwupd-app.c:162-163`), so they don't make
the notification appear on their own, but they fill the dialog it opens.

This fork lists a result only if fwupd recorded it in the current boot
("fwupd: List only firmware results recorded in this boot as installed",
27bd38a44). Upstream reports:
[#2419](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2419) (open),
[#2860](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2860) (open;
the maintainer suggests using the device's last-modified time), and
[#3008](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3008) (closed).

## GNOME Software: performance

### Scrolling a large category runs at about 6 fps because of the blurred icon shadow

Found: measured.

Steps to reproduce: open Games (763 apps) and scroll to the bottom and back.

What happens: 5.9 fps, paint median 154 ms per frame. Without the blurred
shadow layer it's 48.9 fps (17.0 ms), with no shadow at all 57.6 fps
(14.3 ms). The cost goes with the number of icons on screen, not the size of
the category. The same shadows make the first frame after clicking a tile
take about 200 ms.

`src/gs-summary-tile.ui:104` gives the tile icon the `icon-dropshadow` class,
and Adwaita's version has five layers, one blurred by 12 px. Icon shadows
aren't cached the way box shadows are, so every icon on screen is blurred
again for every frame.

To try it: in GTK Inspector add
`image.icon-dropshadow { -gtk-icon-shadow: none; }` and scroll.

### Firefox's details page takes about 2 seconds because the Flathub summary is validated for each lookup

Found: measured.

Steps to reproduce: start GNOME Software, open Firefox's details page from
Flathub (not installed).

What happens: about 2.3 s until the spinner goes away. Most of it is libflatpak
loading and validating the Flathub summary again for each lookup
(`g_variant_is_normal_form`): about 1.1 s in
`flatpak_installation_fetch_remote_ref_sync()` (called at 2055, 2255, 2993,
3229 and 3936 in `plugins/flatpak/gs-flatpak.c`) and 0.66 s in
`flatpak_installation_fetch_remote_size_sync()` (2759). Builder takes about
0.45 s the same way.

The size lookup isn't needed, since `FlatpakRemoteRef` already has the
download and installed size.

### Setting the install progress restyles the whole window

Found: measured.

`gs_progress_button_set_progress()` (`src/gs-progress-button.c:42`) sets the
progress through `gs_utils_widget_set_css()`, whose CSS provider belongs to
the whole display. It reloads the provider on every call, even when the value
hasn't changed, and every reload makes GTK check the style of every widget.
Opening Builder's details page, this was 95 of the 211 ms spent on style
validation in the first two seconds.

### Search fetches the permissions of every result, which the results don't show

Found: by reading the code, not timed on its own.

The search page asks for `GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS`
(`src/gs-search-page.c:309`), so the flatpak plugin fetches the remote
metadata of up to 50 results that aren't installed. The result rows don't
show permissions. The only thing it changes is the last tie-breaker when
sorting.

### Installing, updating or removing an app makes the next query refresh all metadata

Found: measured. Related upstream:
[#2913](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2913) (open), which is
broader: updates blocking searches in general.

After any change to an installation, the next query refreshes the AppStream
data of every remote older than 60 seconds, on the worker that serves all
other queries. Search and details pages wait for that download after every
install.

### rpm-ostree: every metadata refresh runs two daemon transactions, whatever the cache age

Found: by reading the code, not reproduced.

`gs_plugin_rpm_ostree_refresh_metadata_in_worker()` (1170) only looks at
`cache_age_secs` for the `G_MAXUINT64` case (1235). Every refresh runs
refresh-md and an update check, even if the last refresh was a minute ago.

### rpm-ostree: every refine reads the package database of the booted deployment again

Found: by reading the code, not reproduced.

Every refine calls `Sysroot.Reload` (2406) and `rpm_ostree_db_query_all()`
(2426) on the booted commit. That only changes with a new deployment, so the
result could be kept per commit checksum.

### rpm-ostree: details pages and searches wait for an OS update to finish

Found: measured, on Fedora Silverblue 45 with this fork, whose rpm-ostree
plugin is upstream's in this respect.

The plugin runs all its work on one worker thread
(`gs_worker_thread_new()`, 522), and an update, install or metadata refresh
holds it for the whole rpm-ostreed transaction (`update_apps_thread_cb()`,
1442). A refine job calls the refine of every plugin, even for Flatpak apps,
and this one is queued on that thread (`gs_plugin_rpm_ostree_refine_async()`,
2545), so a details page opened during an OS update loads only once the
update has finished. A search waits the same way: `list_apps_thread_cb()`
(3489) turns the queries it doesn't support down only once it runs (3526).

With the plugin's first refresh transaction held for 45 s, as a long update
would, a details page opened 0.4 s after the refresh started loaded after
46.9 s.

### rpm-ostree: category pages wait for the daemon's lookups of available packages

Found: measured, on Fedora Silverblue 45 with this fork.

`gs_rpm_ostree_refine_apps()` (2336) calls `Sysroot.Reload` (2406) and, for
the packages which are not installed, `OS.GetPackages` (2467) on every
refine. rpm-ostreed loads all the enabled repositories for each GetPackages
call, which takes about a second, and answers one call at a time. A
category's refine asks about desktop apps which the plugin then hides from
the lists anyway (2524), and about addons and generic components (26 in
Fedora's catalogue, such as Colobot in Play), which lists never show; the
loads of other categories send more such calls, and a page's refine, its
Reload included, waits behind them in the daemon.

Categories opened right after startup took 1.5 to 2.5 s with the plugin
and 0.1 to 0.8 s without it.

### Memory freed at startup and by page loads isn't returned while the window is open

Found: measured, on this fork and on upstream `main` at e6a469ccb.

The heap is only trimmed right after an AppStream silo is built
(`plugins/flatpak/gs-flatpak.c:1631`, `plugins/core/gs-plugin-appstream.c:659`,
`lib/gs-appstream.c:3404`) and when the priority is lowered because no
window is visible (`src/gs-application.c:298`). A start with cached silos
builds none, so while the window is open nothing is trimmed, and glibc keeps
what startup and the page loads allocated and freed. Upstream `main` used
181 MB of private memory 60 s after a cached start, and 74 MB after one
`malloc_trim (0)`, which takes 2 to 9 ms.

### Screenshots: the If-Modified-Since header is localized, so servers never answer 304

Found: checked against dl.flathub.org.

`src/gs-screenshot-image.c` formats the If-Modified-Since date with
`g_date_time_format()`, which gives localized day and month names and "UTC".
Servers ignore it and send the whole image again. With a date in HTTP format
dl.flathub.org answers 304. `soup_date_time_to_string()` is already used in
`lib/gs-download-utils.c`.

### Screenshots: a 304 doesn't refresh the cache age, so old screenshots are checked on every view

Found: by reading the code, not reproduced.

The cached file's mtime is its cache age, and a 304 doesn't touch it. Once a
screenshot is older than `screenshot-cache-age-maximum`, it is checked again
every time it's shown.

### Screenshots are decoded and re-encoded on the main thread

Found: measured.

Related upstream: [#2879](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2879) (open), [!1773](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1773) (merged), [#2849](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2849) (open).

Each screenshot is decoded, scaled onto a 16:9 canvas with
`GDK_INTERP_HYPER`, encoded as PNG, saved, and decoded again, all on the main
thread. Flathub screenshots are never exactly 16:9, so all of them go this
way. Showing a cached one takes 5.8 to 8.6 ms of the main thread, against 0.2
to 0.5 ms when it's decoded in a thread.

### Icons: a 304 doesn't refresh the cache age, so old icons are checked on every view

Found: by reading the code, not reproduced.

In `lib/gs-remote-icon.c` a 304 doesn't reset the icon's mtime. After 30 days
the icon is checked on the server every time it's shown.

### Icons: a cancelled download counts as a failure and isn't tried again for a day

Found: by reading the code, not reproduced.

Related upstream: [!2421](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/2421) (merged), [#2966](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2966) (closed).

When an icon download is cancelled, for example because the search changed,
it is recorded as failed. The icon isn't tried again for a day, so the app
shows the generic icon until then.

### Icons are downloaded one at a time: each uncached icon costs a full round trip, and cached icons wait behind them

Found: by reading the code, then measured on `main` at e6a469ccb (2026-09-27).

Related upstream: [!1607](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1607) (merged), [#2966](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2966) (closed), [#3028](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3028) (open).

`lib/gs-icon-downloader.c` downloads icons one after the other with blocking
requests. The category page's query asks for the icons' content of all its
apps (`GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON` in `src/gs-category-page.c:725`),
so the list job queues every app of the category for the icon downloader
(`lib/gs-plugin-job-list-apps.c:547`), in no order related to what is on
screen. With an empty icon cache the icons on screen wait behind most of the
others: opening Socialize, `main` downloaded 550 icons at 15 to 18 per
second, the first 9 tiles' icons were numbers 100 to 448 in that queue (the
same every run), and the first screen took 24 to 29 s, as in #3028. Apps
whose icons are already cached wait in the same queue too, and show a
placeholder until the downloads before them are done.

This fork downloads icons for up to 8 apps at a time, and the category page
asks only for the icons' metadata in its query, and for the icons of the
tiles it shows when they are shown, so those are the only ones queued.

### Icon downloads can't be cancelled

Found: by reading the code.

The icon downloader's cancellable is never created, so its downloads can't be
cancelled, for example when GNOME Software shuts down.

### Overview, category and search are refined at idle I/O priority

Found: by reading the code.

Related upstream: [#3028](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3028) (open).

The pages mark their list jobs as interactive
(`GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE`), but the refine inside the job and
the icon downloads only look at the refine flags, where no page sets it. So
these run at idle I/O priority in the flatpak plugin and the icon downloader,
and cached icons can take seconds while the disk is busy.

### Overview sections refine all matching apps before cutting to the few they show

Found: measured.

Related upstream: [#2966](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2966) (closed), [!2421](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/2421) (merged).

All apps that match a query are refined before the list is cut down to
max-results. The recently updated section refined 665 apps, which took more
than 3 s, to show 5 to 12 of them.

### Category pages query and refine all their apps every time they're shown

Found: measured.

Related upstream: [#1342](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1342) (closed), [!1820](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1820) (merged), [!1748](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1748) (merged), [#3028](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/3028) (open).

Opening a category queries and refines all its apps every time, more than a
second for Create, and builds a tile for every app before the page appears,
more than half a second for several hundred tiles.

### Adding apps to a list compares each one with every entry

Found: measured.

`lib/gs-app-list.c` compares a new app's unique ID with every entry using
`as_utils_data_id_equal()`, hundreds of wildcards included. That was about a
sixth of the time to list a category.

### Category components are queried once per desktop group

Found: by reading the code.

Related upstream: [#1342](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1342) (closed), [!1820](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1820) (merged).

Finding the components of a category queries the silo once per desktop group,
and each query visits every component.

### Featured apps: every app in a category is checked for a hi-res icon

Found: measured.

`app_has_hi_res_icon()` is checked for every app in a category, although only
featured apps with a hi-res icon go into the carousel. That was almost half a
second for large categories.

### Refining an app for the first time refines its AppStream data twice

Found: by reading the code.

Related upstream: [!2455](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/2455) (merged).

The version is only set once the state is known, so for an app refined for
the first time the AppStream data is refined a second time after the state
changes.

### ODRS ratings are parsed on every start even when they haven't changed

Found: measured.

Related upstream: [!1053](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/1053) (merged), [!554](https://gitlab.gnome.org/GNOME/gnome-software/-/merge_requests/554) (merged).

`lib/gs-odrs-provider.c` parses the ratings JSON on every start and refresh,
even when the file is unchanged. That takes about as long as listing a large
category.

### Install button comes back only after Flatpak's triggers, pruning and refresh at the end of an uninstall

Found: by reading the code, not timed on a real system.

Related upstream: [#2360](https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2360) (closed).

Steps that should show it: open the details page of an installed Flatpak app,
click Remove and stay on the page.

What should happen: Install comes back only after the whole uninstall job is
done, seconds after the app itself was removed.

The app is set to the unknown state as soon as its uninstall operation is
done (`plugins/flatpak/gs-flatpak-transaction.c:675`), but
`uninstall_apps_thread_cb()` only looks up its real state after the rest of
the transaction (other operations, triggers, pruning), `gs_flatpak_refresh()`
(1778 in `plugins/flatpak/gs-plugin-flatpak.c`) and the refine after it
(1796). Until then the page can't show Install. In this fork, with the dummy
plugin made to wait 2 seconds after the operation in place of that clean-up,
Install came 3.2 to 3.5 s after the click. Looking the state up as soon as the
operation is done brought it to 1.2 to 1.3 s, a few milliseconds after the
operation.

### A row that leaves while the page is being switched away stays as an empty, clickable strip

Found: seen on a real system (Fedora Silverblue 45, the Updates page of this
fork's build based on 51.0), then the GTK behaviour behind it measured with a
small test program (GTK 4.24, headless mutter). The code involved is the same
in `main`.

Steps that should show it:

1. Have a list with rows that leave with an animation: the Installed page
   while an app is being removed, or the Updates page while an update
   finishes.
2. Within the quarter second the row takes to slide shut, switch to another
   page, or close the window while GNOME Software keeps running.
3. Come back to the page.

What happens: where the row was, there is a thin empty row. It can still be
clicked, and opens the details of the app that left.

What I expected: the row is gone.

`gs_app_row_unreveal()` (`src/gs-app-row.c:727`) wraps the row in a
`GtkRevealer` and waits for its `child-revealed` to turn false.
`child_unrevealed()` (685) ignores that notification when the row is not
mapped (694), meant for rows being destroyed. But when a revealer is unmapped
in the middle of its transition, GTK ends the transition at once and sends
`child-revealed` while the widget is already unmapped: in the test, the
notification came in the same main loop iteration as the page switch, with
`gtk_widget_get_mapped()` false, and none came after the page was shown
again. So `finish_unreveal()` never runs, the row is never hidden, and the
`unrevealed` signal the pages wait for (`src/gs-installed-page.c:189`,
`src/gs-updates-section.c:129`) is never emitted, so the row is never removed
either. The case of a row that is unmapped when the unreveal starts is
handled (743), the one of a row unmapped during it is not.

## Not confirmed

Things we noticed in the rpm-ostree plugin but didn't check well enough to
list as bugs: progress stays at 0 for minutes during updates and can jump
backwards; update apps are cached by their old NEVRA, so a long-running
session can show an old version; read-only refines wait behind long
transactions on the one worker thread.

## libadwaita

### Touchpad back swipe snaps back when a frame is slow

Found: seen on a real system (two-finger touchpad swipe, libadwaita 1.10),
and measured.

Steps to reproduce:

1. In GNOME Software, open a category and then an app's details page.
2. Swipe back with two fingers on the touchpad.

What happens: sometimes the page moves a little and snaps back. It happens a
lot on the details page, which is expensive to draw, less on category pages,
and never in GNOME Settings with the same libadwaita.

What I expected: the swipe goes back whenever I swipe far enough.

How often: about half the time on the details page, starting at the same
pointer position.

When a frame is slow, GTK merges the queued scroll events, the stop event
included (`gdk/gdkevents.c` 608 to 720). The whole swipe then arrives as one
or two events, the last a stop event carrying most of the movement.
`handle_scroll_event()` in `src/adw-swipe-tracker.c` (around 891 to 898, 1.10
and `main`) ends the gesture on a stop event without adding its delta, and
doesn't read `gdk_scroll_event_get_history()`. The swipe ends at about 8 %
and snaps back.

### Slow touchpad back swipe goes back when it should snap back: the first scroll event is handled twice

Found: measured on the bench with an instrumented libadwaita 1.10.0. Fork
issue: [#63](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/work_items/63).

What happens: a slow, short two-finger back swipe on the details page, which
should snap back, goes back in 5 of 8 tries. Identical input gives different
results.

GTK emits `scroll-begin` and then `scroll` for the same first event, so
`handle_scroll_event()` in `src/adw-swipe-tracker.c` (909 and 920) runs twice
for it. The event is added to the history three times (868, 895 and the second
call) and `gesture_update()` (897) runs twice, so the first step of progress
is doubled. `calculate_velocity()` takes the first entry only as the time
reference, so the copies add the first delta to the sum twice more. The
velocity is never 0 (0.5 to 2.9 px/ms measured); it is too high. A 0.5 px/ms
swipe is measured at 0.56 to 0.70 px/ms, around the 0.6 px/ms touchpad fling
threshold, depending on how GTK's scroll compression sized the first delta.

With the first event handled once, the same slow swipe snaps back 8 of 8
times, and fast swipes still land. Their velocity, and so the end animation,
is 10 to 25 % too high today.

Possibly related: libadwaita#19 (asking GTK for the velocity instead of
calculating it) may be the same issue from another angle.

## Elsewhere

Things we found in GTK and Flatpak aren't in this list.
