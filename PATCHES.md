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
| app-row: Show the whole summary of system updates | Atoll | to be offered upstream |
| updates: Let a plugin say who notifies and what is left to do | Atoll | needed by the next one |
| atoll-updates: Show Atoll's system updates | Atoll | Atoll only: a surface for `atoll/updates`, off by default in Meson |
| tests/flows: Run a flow in a window like a phone's | Atoll | to be offered upstream |
| screenshot-carousel: Use the width of a phone | Atoll | to be offered upstream |
| updates, details: Fit large text into a phone | Atoll | to be offered upstream |
| details-page: Keep the main action in reach | Atoll | to be offered upstream |
| shell: Make the search a tab in a narrow window | Atoll | to be offered upstream |
| details-page: A lower translation banner on a phone | Atoll | to be offered upstream |
| repo-row: Show the whole text of a repository | Atoll | to be offered upstream |
| update-details: Open system updates at the top | Atoll | to be offered upstream |
| shell: The main menu as a sheet on a phone | Atoll | Atoll only for now: needs [Priel](https://github.com/atoll-os/priel), `-Dpriel=disabled` builds without it |
| updates: Pull down to look for updates | Atoll | as above |
| shell: Header buttons for a finger | Atoll | Atoll only: needs Priel 0.0.9 |
| shell: Header buttons for a finger after a turn | Atoll | as above; can be squashed into it |
| shell: No shortcuts in the phone's menu | Atoll | as above |
| shell: A shorter title for a phone's tab | Atoll | to be offered upstream |
| shell: Dialog buttons for a finger | Atoll | needs Priel |
| installed: Say when there is nothing | Atoll | to be offered upstream |
| debian: Build with Priel | Atoll | Atoll only |

What the commits after the system updates change on a phone, and what was left out, is in [docs/atoll-mobile.md](docs/atoll-mobile.md).
