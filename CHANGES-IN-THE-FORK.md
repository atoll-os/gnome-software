# Changes in the fork

What Software Next changes compared with upstream GNOME Software, as of
2026-11-19 (`next` compared with `main`, about 700 commits since
2026-09-24). Every commit explains what it does and why: `git log main..next`.
Issue numbers link to the fork's tracker; the ones labelled
[upstream-main](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/?label_name%5B%5D=upstream-main)
are bugs that upstream has too.

## Name and project

- Called **Software** on the desktop, like the Software it replaces, and
  **Software Next** in its About dialog and on FlatPark; its own icon is a
  light, rounded bag. The app ID stays `org.gnome.Software`, because the
  desktop opens that ID for app details and search ([#72](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/72)).
- The metainfo says what the fork does better and that it is unofficial and
  AI-assisted.
- Marked as an unofficial, experimental build; links point to the fork's
  project and issue tracker, not to GNOME.
- Branch `next` holds the fork, `main` mirrors upstream.

## A new core

- App state lives in one store, written only on the main thread, once per
  frame ([ARCHITECTURE.md](./ARCHITECTURE.md)).
- Plugins still work on their own `GsApp` objects; at the end of each job,
  what they found goes to the store as a message.
- Pages are views of the store: lists follow it by keyed diffs and keep
  their rows instead of reloading.
- Installs, updates, removals, update downloads and distro upgrades are jobs
  of the store, so every page shows the same state and progress of an app.
- The page reload, the loader's 5 s reload delay, the install queue and
  `GsJobManager` are gone; pages watch the queries they show.
- `GsApp` no longer notifies widgets; widgets follow a store handle per app.
- Queued installs are held back on a metered network.
- Unused API, GObject properties and write-only fields were removed.
- The heap is trimmed once the store is idle, and caches are dropped while
  the window is hidden.

## Speed

Measured on one laptop, median of ten runs, upstream main of 2026-09-29
compared with the fork (full table in the [README](./README.md#performance-in-this-fork)):

- Start until the overview shows its apps: 3.11 s → 0.63 s.
- Open Games right after the start, icons shown: 3.29 s → 0.32 s.
- Details page of Firefox ready: 2.54 s → 0.01 s.
- Search for "text", results shown: 27.9 s → 0.15 s.
- Longest frame while a category opens: 208–770 ms → 28–53 ms.

What made the difference:

- Search, overview and category pages refine only the apps they show, and
  only the fields they show (no permissions for search results).
- No blurred icon shadow redrawn for every tile on every frame ([#12](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/12)).
- Details pages show at once and fill in slow data (sizes, permissions)
  later.
- Category pages use a grid view that only creates the tiles around the
  shown ones, keep their apps once loaded, and ask only for the icons on
  screen.
- The Flathub summary is no longer validated for each lookup ([#13](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/13)).
- Background work (update checks, metadata refresh, silo rebuilds) runs in
  its own worker lane and no longer blocks pages.
- ODRS ratings are parsed in a thread and kept parsed; the TLS database
  loads in a thread on the first download.
- AppStream silos are cached and indexed per category and per ID; the
  Flatpak plugin keeps remote and installed refs in hash tables.
- Screenshots load in a thread and only the ones next to the shown one are
  decoded; icons and screenshots honour 304 responses.

## User interface

- Screenshots open full screen in a viewer, with zoom at the pointer,
  captions, previous/next, and closing back into the page. A swipe up or
  down closes it, the screenshot following the fingers as the system's
  natural scrolling setting says ([#84](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/84)).
- Swipes move one leaflet at a time and land where they came from.
- Lists update in place; rows that leave slide out instead of the list
  reloading.
- The details page keeps its buttons and progress across state lookups,
  shows the source an app is in use from, and shows the icon when it
  arrives.
- Category pages scroll back up when a category is opened again.
- Carousels stay still while a page slides over them.

## Updates and the background service

- Updates load in the background when the page isn't shown, and after a
  check on any page.
- Update notifications come once a day, also across restarts ([#78](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/78)).
- In manual mode only critical updates are notified.
- A reconnect runs the daily update check once, so an automatically
  updated app is notified about once, not once per network change.
- With downloads off, no "could not check for updates" message and no
  reminder of known updates.
- Offline updates prepared by PackageKit can be cancelled from the Flatpak.
- The Installed Updates list shows only firmware recorded in this boot
  ([#68](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/68)).

## Backends and plugins

- **Flatpak:** fewer metadata downloads after installs, silo rebuilds in the
  background, refresh failures reported only by the refresh job, broken
  remotes without a summary no longer break other operations, launches of
  system and user Flatpak apps from inside the sandbox, the system
  installations refreshed from the sandbox too ([#86](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/86)).
- **rpm-ostree:** no window freeze when cancelling, pages don't wait for the
  daemon or for an OS update, a staged update is listed from the
  deployments' diff, download progress once the size is known, no hang
  when rpm-ostreed crashes ([#69](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/69)).
- **PackageKit:** works from the Flatpak sandbox, removes dependencies an app
  no longer needs, reads apt's catalogs.
- **dnf5:** the Fedora dnf5 plugin is built into the Flatpak and the COPR.
- **snap:** runs in the Flatpak sandbox and reads snap data folders.
- **fwupd:** lists only this boot's results as installed.
- **Web apps (Epiphany):** build-time icon overrides for broken catalog
  entries ([#77](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/77)).
- **Shell extensions:** listed and installed from a signed registry, with
  each release's license; works on a stock Shell; tiers renamed to
  registry-reviewed.
- Uses the host's GSettings overrides and Vendor.conf in the Flatpak.

## Fixes for upstream bugs

Each has an issue with the fix ([UPSTREAM-BUGS.md](./UPSTREAM-BUGS.md)), for
example:

- Remove button comes back after uninstalling a Flatpak app ([#1](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/1)).
- Details page jumps to the top after installing ([#2](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/2)).
- Queued installs installed twice when the network comes back ([#8](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/8)).
- Installs of the same priority run in reverse order ([#7](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/7)).
- Screenshot requests send a localized If-Modified-Since, so servers never
  answer 304 ([#19](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/19)).
- Icons downloaded one at a time ([#24](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/24)).
- System bus connection unreffed once too often ([#57](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/57)).
- An installed app opened from a link shows up as another source with
  Install, such as the Firefox snap as the Flathub Firefox ([#82](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues/82)).
- 61 such issues in all.

## Packaging and distribution

- **Flatpak repository** of its own on GitLab Pages, signed, with the GNOME 51
  runtime from Flathub; it can run in the background in place of the
  system's Software (user unit, autostart before GNOME 49) and gives the
  system's Software back after a failure or when it is removed.
- **FlatPark** listing built from a CI tarball of `/app`.
- **COPR** for Fedora 45 Workstation and Silverblue.
- **apt repository** for Debian testing, signed and pinned.
- A development Flatpak bundle that installs next to the normal Software.
- Publishing the apt repository no longer re-signs the Flatpak summary, which
  caused a short "BAD signature" after each publish.

## Testing

- A UI trace and flow runner: 64 flow tests drive the real app through
  scenarios and check what every frame shows; CI runs some on each push.
- A dummy catalogue plugin that can behave like Flatpak and like plain
  system packages, for the flows.
- A performance gate measures start, categories, details, search, scrolling
  and swipes before each COPR build.
