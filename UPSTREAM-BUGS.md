# Bugs we found in upstream GNOME Software and libadwaita

While working on this fork we ran into bugs and slow spots that are also in
upstream GNOME Software `main` and in libadwaita. They are collected as issues
in this fork's tracker, labelled
[upstream-main](https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues?label_name[]=upstream-main).

We don't report them upstream. This fork, and the digging behind this list,
was done with the help of generative AI, which GNOME Software (see
[their policy](https://gitlab.gnome.org/GNOME/gnome-software#use-of-generative-ai)) and libadwaita don't
accept. If one of these bothers you and you want to take it upstream, please
check it yourself and write the report in your own words, following the
[GNOME issue reporting guidelines](https://handbook.gnome.org/issues/reporting.html).
Don't copy text from here or code from this fork.

Each issue says how we found it: seen on a real system, measured, or found by
reading the code. The last kind hasn't been reproduced, so treat it as a lead.
Each also says which upstream commit it was checked at.
