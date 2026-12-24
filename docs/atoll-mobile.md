# Software on a phone

What Atoll changes in GNOME Software (gnome-software-next, 51.1) for a phone, and why. Looked at in a window of 360x780
logical pixels, in German and with text at 100 % and 150 %, with the invented apps of the `dummy` plugin; the pictures
are on the `media` branch. A wide window keeps its layout; only the
area around the screenshots is 32 px lower there, the screenshots are as large as before.

## What gets in the way

| On a phone I want to | gnome-software-next 51.1 |
| --- | --- |
| look for an app | the button is in the upper left corner, the farthest one from the thumb |
| look at the screenshots | a landscape one is 160 px high in the middle of 420 px; a portrait one is 107 px wide |
| read about an app, then install it | the button is gone as soon as the page is scrolled |
| see at once which app this is | "not translated" with a button takes two lines above it |
| read the headings of Updates in German | "Neu…" and "Anw…", as the buttons take the room |
| see an app that has an update | Open, Update and Uninstall side by side make the page wider than the phone in German |
| have large text | the page of an app and Updates are wider than the phone and cut off at the right |

## What changes in a narrow window

| Change | Second way |
| --- | --- |
| Search is a tab at the bottom. Pressing it starts a new search, ready to type | Ctrl+F; with large text (window below 300sp) the button in the header stays instead |
| A bar at the bottom has Install, Open, Update, or Cancel with the progress, while the header with these buttons is scrolled away | scroll up |
| The screenshots use the width, and the page is as high as the highest one needs | - |
| "Not translated" is one text without a button | the row "Contribute Translations" further down |
| The button of a section in Updates is as wide as its label, and goes below the heading where both do not fit | - |
| The buttons of an app go into several lines where they do not fit side by side | - |
| Titles break into several lines instead of widening the page | - |

Two of these reach further: the screenshot viewer fits a phone held sideways, which cut off its buttons, and a
screenshot is only put into a landscape frame in a window of 636 px or more.

The flows `f64` to `f68` in `tests/flows` check this in a window of a phone's size.

## Already there

Tapping a screenshot opens it large; one can swipe to the next, pinch to zoom, or use buttons for both
(read in the code, the gestures were not tried). The size of the download and what an app may do are tiles on its page.
Uninstalling asks first and says that the data stays.

## Left out

- **Priel's widgets.** The media viewer: Software has one. The menu sheet and pull to refresh: useful, but the first use
  of Priel here, so a step of its own. Updates has a button to look for new ones.
- **Undo after uninstalling.** The question is clear, and undoing it would download the app again.
- **Switches for camera, microphone or network on the page of an app.** Permissions are changed in Settings, and two places
  for one switch would have to agree.

## Known limits

- With four tabs, the German "Aktualisierungen" is shortened to "Aktualisier…" on 360 px.
- At 150 % text a description in a tile ends after three lines with "…"; tapping the tile shows all of it.
- Held sideways a phone is 780 px wide and also gets the bar at the bottom.
- Not measured: how fast Software starts and scrolls on a phone.
