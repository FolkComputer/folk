# Mac desktop → Folk ("shlorp")

Pull windows off a Mac and onto paper on the Folk table.

1. **Flip a page over and get a live stream of the Mac's desktop.**
2. **Bring in a blank piece of paper and a window picker.** The picker
   has a whisker. Point it at a window in the desktop stream, and that
   window is highlighted (on the table *and* on the Mac).
3. **Hold still and the window gets shlorped**: it peels off the
   desktop, stretches toward the blank page, and plops into it. Now
   that page shows that window, live.
4. **Cut the paper in half and you get 2 handles** that resize it:
   the window fills whatever rectangle the two halves span.

The code is in `builtin-programs/mac-desktop/` (Folk side) and
`tools/mac-desktop-server/` (Mac side).

## Setting up

### On the Mac

You need macOS 14 or newer and Xcode or the Command Line Tools
(`xcode-select --install`).

    cd tools/mac-desktop-server
    ./run.sh

The first time, macOS asks for **Screen Recording** permission for
your terminal app. Grant it in System Settings → Privacy & Security →
Screen Recording, then run `./run.sh` again. (Optional: also grant
**Accessibility** to let Folk resize the real windows; see below.)

It prints the line to tell Folk where it is, like:

    Claim the mac desktop server is "http://my-mac.local:4274"

### On the Folk table

Go to `http://<your-folk>.local:4273/mac-desktop`, paste the Mac's
address into **Mac desktop server**, and click **Use** (this is saved
across restarts). Or put the `Claim the mac desktop server is ...`
line in any program.

If Folk is running on the Mac itself, you don't need to do anything:
the default is `http://localhost:4274`. (Folk's own window is left out
of the stream so you don't get an infinite mirror.)

### Printing the pieces

On the same `/mac-desktop` page:

- **Mac desktop page** prints a page with `Claim $this is a mac desktop`.
  To get the "flip this over" behavior, tape or glue it to the back of
  another page (or print it on the back): flip the page over and the
  desktop appears.
- **Window picker** prints `Claim $this is a window picker`. The
  whisker comes out of the top edge of the page.
- **Cuttable window sheet (2 handles)** prints one page with two tags:
  one in the top-left corner and one in the bottom-right, with a
  dashed "cut here" line across the middle. Each tag is its own
  program (`... is the top-left handle of window sheet N` and
  `... is the bottom-right handle of window sheet N`).
- **Plain window sheet** prints `Claim $this is a window sheet`: a
  single page that can hold a window (no cutting).

## Using it

- **Highlight**: point the picker's whisker at a window in the desktop
  stream. It gets an orange outline and its title on the table, and an
  orange outline on the Mac.
- **Shlorp**: keep pointing at it. A ring fills around the whisker tip
  (1.2 s); then the window is shlorped into the nearest empty window
  sheet.
- **Carry**: if there's no empty sheet on the table, the window rides
  on the end of the whisker instead. Point the picker at any sheet to
  drop it in (replacing whatever was there).
- **Move**: hold the picker still on a sheet that has a window to pick
  that window back up; then point at another sheet to drop it.
- **Resize**: cut the cuttable sheet along the dashed line. Now the
  sheet is the rectangle from the top-left half's top-left corner to
  the bottom-right half's bottom-right corner, so pull the halves
  apart, push them together, or slide them to change its shape. The
  window is fit inside (keeping its aspect ratio).
- **Resize the real window too (optional)**: add a program with

      Claim window sheet N resizes its mac window

  and the Mac window is resized to match the paper's shape as you move
  the halves (at 4000 points per meter of paper; change with
  `Claim the mac desktop points per meter is 3000`). Needs
  Accessibility permission for the Mac server.

Which window is in which sheet is saved, so it survives restarts.

## Trying it without printing anything

The `/mac-desktop` web page can put **virtual** pieces on the table:
**+ desktop page**, **+ picker**, **+ cut sheet (2 halves)**, **+ plain
sheet**. Drag them around in the browser (scroll over a piece to
rotate it); they're projected like real pages. This works:

- on the table, before you print anything, and
- on a Mac running Folk with no camera or projector at all (`make &&
  ./folk`, then open `http://localhost:4273/mac-desktop`; the Folk
  window is the "table").

### No Mac handy?

`tools/mac-desktop-server/mock_server.py` speaks the same protocol with a
fake desktop and a few drifting windows:

    pip install pillow
    python3 tools/mac-desktop-server/mock_server.py

## Statements

Things you can say:

| Statement | |
|---|---|
| `Claim $this is a mac desktop` | page shows the Mac desktop |
| `Claim $this is a window picker` | page is a window picker |
| `Claim $this is a window sheet` | page can hold a window |
| `Claim $this is the top-left handle of window sheet S` | half of a cut sheet |
| `Claim $this is the bottom-right handle of window sheet S` | other half |
| `Claim window sheet S resizes its mac window` | resize the real window with the paper |
| `Claim the mac desktop server is "http://..."` | where the Mac is |
| `Claim the mac desktop points per meter is N` | paper → window size scale |

Things you can listen for (`When ...`):

| Statement | |
|---|---|
| `the mac desktop has frame /im/` | latest desktop image |
| `the mac desktop has screen /screen/ windows /windows/` | window list, front to back (`id app title x y w h layer`) |
| `mac window /id/ has frame /im/` | latest image of one window (`Wish mac window $id is streamed`) |
| `window picker /p/ points at mac window /win/ at /quad/ on display /disp/` | what the picker is pointing at |
| `window sheet /s/ contains mac window /win/` | what's in a sheet |
| `window sheet /s/ has quad /quad/ on display /disp/ with size /size/` | where a sheet is (pixels) and how big (meters) |

## The Mac server's HTTP API

    GET /windows                 Tcl dict: screen {width W height H} windows {{id .. app .. title .. x .. y .. w .. h .. layer ..} ...}
    GET /desktop.jpg?w=1280      JPEG of the main display
    GET /window/<id>.jpg?w=1024  JPEG of one window (even if covered)
    GET /highlight?id=<id|none>  outline a window on the Mac
    GET /shlorp?id=<id>          play the sucked-into-the-table animation on the Mac
    GET /raise?id=<id>           bring a window to the front (Accessibility)
    GET /resize?id=<id>&w=&h=    resize a window, in points (Accessibility)

## Tests

    python3 tools/mac-desktop-server/mock_server.py &
    make test/mac-desktop-geom   # geometry
    make test/mac-desktop        # streaming, picking, shlorping, carrying, cut sheets (no GPU needed)
