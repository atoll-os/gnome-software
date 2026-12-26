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
| open the menu | a popover in the upper right corner with rows 32 px high |
| look for updates | a button in the upper left corner |
| read why system updates wait | the details open scrolled down to the first package |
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
| The main menu is a sheet at the bottom (Priel's `PrielMenuSheet`), without "Keyboard Shortcuts" | the shortcuts of its entries |
| The buttons in the header bars, also of dialogs, are 44 px for a finger in a window narrower than 600 sp (Priel's `priel-touch`) | - |
| With nothing installed, the Installed page says so and leads to Explore; it was blank | the same page |
| The tab of the updates can have a shorter title than the page: "Updates" in German | the longer title, in a wide window |
| Updates can be pulled down to look for new ones (`PrielRefreshView`), whenever the button can be used | the button |

Everywhere, not only on a phone: the details of the system updates open at their beginning, and a repository says in full
whose installation it is and how many apps come from it, also with large text.

Two of these reach further: the screenshot viewer fits a phone held sideways, which cut off its buttons, and a
screenshot is only put into a landscape frame in a window of 636 px or more.

Priel is optional: `-Dpriel=disabled` builds without it, and then the menu is a popover and the button looks for updates.

The flows `f64` to `f78` in `tests/flows` check this in a window of a phone's size.

## Already there

Tapping a screenshot opens it large; one can swipe to the next, pinch to zoom, or use buttons for both
(read in the code, the gestures were not tried). The size of the download and what an app may do are tiles on its page.
Uninstalling asks first and says that the data stays.

## Left out

- **Priel's media viewer.** Software has one.
- **The list of sources on the page of an app as a sheet.** It is not a menu but rows with details, and it fits a phone.
- **Undo after uninstalling.** The question is clear, and undoing it would download the app again.
- **Switches for camera, microphone or network on the page of an app.** Permissions are changed in Settings, and two places
  for one switch would have to agree.

## Known limits

- A tab at the bottom has at most 88 px on 360 px, about ten letters. A language whose word for "Updates" is longer needs
  a short one of its own in its translation; without it the usual word is there and may end in "…". German has one.
- At 150 % text a description in a tile ends after three lines with "…"; tapping the tile shows all of it.
- Held sideways a phone is 780 px wide and also gets the bar at the bottom.
- Not measured on a phone: how fast Software starts and scrolls. On a PC with Flathub's catalogue, software rendering and
  a window of a phone's size, the overview is ready 0.2 s after the window with a warm cache and 1.8 s with an empty one;
  a frame while scrolling it takes 1.3 to 2.1 ms (median) and 9 to 15 ms (95th percentile). Nothing was changed for that.
