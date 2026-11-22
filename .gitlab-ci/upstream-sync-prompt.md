You are resolving a merge conflict in gnome-software-next, a fork of GNOME
Software, in a CI job. Upstream released its stable version @TAG@, @KIND@.
`git merge @TAG@` into the fork's @TARGET@ branch stopped with the conflicts
listed at the end. The merge is still in progress in this checkout.

First read AGENTS.md, ARCHITECTURE.md, doc/store-views.md and the section
"Resolving a conflict" in UPSTREAM-SYNC.md. Resolve every conflicted file as
that section says. If you can't resolve a file with confidence, stop and say
which file and why: the job then leaves the merge to a maintainer.

Don't stage, commit or abort the merge; the job does that after it checks
your work.

Check that it builds, in the directory `_build_claude` and nowhere else,
with exactly these two commands, one at a time:

    meson setup @MESON_OPTIONS@ _build_claude
    meson compile -C _build_claude

Fix what fails.

Your last message goes into the merge request as it is. Write it in
Markdown, for a maintainer who reviews the merge: for each conflicted file,
what both sides changed and how you resolved it, and anything you left out
or are unsure of.
