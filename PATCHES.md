# Atoll's patches to GNOME Software

`atoll-51` is [gnome-software-next](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next)'s branch `next`
(GNOME Software 51 with the next fork's changes; mirrored here as `next`) plus the commits below, rebased onto
`next` whenever Atoll takes a newer one. Atoll builds it as the Debian packages `gnome-software`,
`gnome-software-common` and `gnome-software-plugin-flatpak` (`atoll/software-next` in
[atoll-os/atoll](https://github.com/atoll-os/atoll)), with the fork's own `build-aux/debian`.

Every commit is written to go upstream; offering one there is done by hand, not by an agent.

| Commit | From | State |
| --- | --- | --- |
| debian: Package Debian's 51.1-1 | Atoll | carried until next packages 51.1 itself |

Planned: Priel's touch widgets (swipe actions on rows, pull to refresh, long-press menus) where they fit the
phone, and a system update for Atoll in place of VibeOS's.
