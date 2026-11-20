You are resolving a merge conflict in gnome-software-next, a fork of GNOME
Software, in a CI job. Upstream released its stable version @TAG@, and
`git merge @TAG@` into the fork's @TARGET@ branch stopped with the conflicts
listed at the end. The merge is still in progress in this checkout.

First read AGENTS.md, ARCHITECTURE.md and doc/store-views.md. The fork
replaced how app state works: it lives in GsStore, written only on the main
thread from messages, and pages read it through GsQueryView, GsResultModel
and handles. Upstream's code still changes GsApp objects directly from
plugins and pages.

Resolve every conflicted file:

- Keep what upstream's release fixes or adds, and keep the fork's design.
  Where upstream's change is written against the old design, port it to the
  store, the way the fork's own code around it does. Never bring back a call
  that blocks the main thread.
- Take upstream's translations (po/, help/), NEWS and metainfo as they are,
  and upstream's version in meson.build.
- Where upstream changed code the fork deleted or rewrote, and the change
  has no meaning in the fork, leave it out, and say so.
- If you can't resolve a file with confidence, stop and say which file and
  why. A wrong resolution costs more than none.

You may change files beyond the conflicted ones when the port needs it.
Remove every conflict marker. Don't stage, commit or abort the merge; the
job does that after it checks your work.

Check that it builds, in the directory `_build_claude` and nowhere else,
with exactly these two commands, one at a time:

    meson setup @MESON_OPTIONS@ _build_claude
    meson compile -C _build_claude

Fix what fails.

Your last message goes into the merge request as it is. Write it in
Markdown, for a maintainer who reviews the merge: for each conflicted file,
what both sides changed and how you resolved it, and anything you left out
or are unsure of.
