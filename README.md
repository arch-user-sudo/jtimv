# jtimv

A small Wayland image viewer in the JT Files style (same palette, accent
derivation, rainbow mode and classic right-click menu). No GTK/Qt/X11:
Wayland + xdg-shell + Cairo/Pango. PNGs are decoded directly into Cairo so
their stored colours are shown untouched; other formats use ffmpeg.

## Build / install

```sh
make
sudo make install
```

Installs `/usr/local/bin/jtimv`, the `jtimv.desktop` entry and hicolor icons
(scalable SVG + 256x256 PNG). Set it as your default viewer with, e.g.:

```sh
xdg-mime default jtimv.desktop image/png
xdg-mime default jtimv.desktop image/jpeg
```

## Usage

```sh
jtimv                       # all images in the current directory
jtimv image.png             # that image; album = its directory
jtimv ~/Pictures             # all images in that directory
jtimv --accent '#378484' image.png
jtimv rainbow image.png
```

- Left/Right or Up/Down: previous/next image; Home/End: first/last.
- The bottom-right panel has **previous**, **next** and **fullscreen** buttons.
- Mouse wheel (or `+`/`-`): Viewnior-style zoom around the pointer in 1.1x
  steps (`0.02`–`20.0`); `0` fits the whole image (with upscaling, like
  Viewnior's full-fit mode).
- Left-drag pans while zoomed; middle-drag always pans; `F` toggles fullscreen.
- Images can be dragged into the viewer from other apps.
- Right click: classic jtfiles-style menu — **Set as wallpaper**, **Close**.
- Drop image files from another app (or a folder) to load a new album.
- Esc or Q: close.

The window opens at 30% of the output's logical size (output scale is taken
into account). Loading an image uses Viewnior's full-fit mode: every image is
scaled to fit the window, including small images, which are upscaled instead of
being left at 100%. The aspect ratio is always preserved, and re-fitting is
re-run when the window is resized or you step to another image, until you zoom
manually. Stepping keeps the current window size; only the first image sizes
the window. `0` re-applies full fit after a manual zoom.

Large non-PNG wallpapers are decoded by ffmpeg straight to ARGB pixels at only
the size the current view can show, then a capped full-resolution decode runs
in a worker thread. No intermediate PNG is encoded, so 4:4:4 JPEGs open in a
fraction of the time an ffmpeg-to-PNG pipe took. The full decode stays parked
until you actually zoom in, so the image does not visibly sharpen on open.
View-sized surfaces are kept in a small LRU cache, so stepping back through an
album is immediate, and navigating cancels the previous decode instead of
letting stale ffmpeg children finish. PNGs keep the direct Cairo decode.

Image loading and album building mirror Viewnior: a file opens with the other
images in its directory, a directory argument opens that directory's images,
and dropped directories expand into their images. Names are sorted with
filename-style collation (`img2.png` before `img10.png`). Outgoing drag-copy is
not supported; images can still be dropped into the viewer.

It requests server-side decorations and remains freely resizable; its last
windowed size is remembered in `$XDG_STATE_HOME/jt/jtimv.conf`. The bottom-right
panel is drawn flat, without a drop shadow.

## Configuration read at startup

- `/etc/jt/accent.conf` — system accent (also polled live).
- `/etc/jt/rainbow.conf` — `rainbow=on` enables the 8-second hue cycle.
- `/etc/jt/fonts.conf` — shared interface font (`font=Family`), also reloaded
  live through the control socket when jtsettings changes it.
- `~/.config/jt/appearance.conf` — `accent_border_animation` controls the
  accent lap animation on the popup, exactly as in jtfiles/jtlabwc.

`--accent`/`--rainbow` on the command line override the config files.

## Wallpaper note

JTLab paints the desktop itself. "Set as wallpaper" keeps a private copy under
`~/.cache/Wallpapers/jtimv`, writes JTLab's
`~/.cache/wallpaper-browser/current.txt` state file, then sends JTLab a live
`wallpaper <path>` control command so the new image is painted immediately and
the wallpaper accent is re-derived. Keeping the copy in the cache means an
image on another drive still works after that drive is unplugged; keeping it
out of `~/Wallpapers` means it is not added to the picker grid. If JTLab is not
running, the state file is picked up on its next start.
