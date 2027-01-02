# Loop

[![Test](https://github.com/alesima/loop/actions/workflows/test.yml/badge.svg?branch=master)](https://github.com/alesima/loop/actions/workflows/test.yml)

![Loop, with a playlist ready and a Samsung TV found](docs/screenshot.png)

**Digital signage for the TVs you already have.**

Loop turns a playlist of photos, videos, and text slides into one looping
video and plays it, on loop, on the DLNA TVs on your network — from this
machine, with no server to run and nothing installed on the TVs. It is the
signage sibling of [Beam](https://github.com/alesima/beam): Beam casts a
stream; Loop renders a playlist into a stream worth leaving on all day.

## How it works

1. **Playlist profiles.** The playlist is one of possibly several named
   profiles (**Playlist profile** dropdown; create, rename, or delete them
   with the buttons beside it). Each profile has its own items, transition,
   photo-motion, and watch-folder settings, and each TV is assigned to a
   profile from the dropdown in its row — the assignment is remembered by
   the TV's address, so it survives rescans and restarts. A playlist saved
   before profiles existed becomes the **Default** profile unchanged, loop
   file and all. Add images and videos (multi-select file picker), text
   slides (title, message, seconds per slide), and clock slides (Qt time and
   date formats, seconds per slide) to the profile in view. Text slides may
   also use the `{time}`, `{date}`, and `{weekday}` placeholders. Each text
   and clock slide carries its own look — background color, text color,
   relative text size, and layout (centered, or a lower-third band) —
   picked in its dialog and edited in place with **Edit**; the defaults
   are the dark ground, white words, usual size, and centered layout every
   slide had, and a new slide starts from the last style used in its
   profile. Reorder
   with Up/Down, remove with the button or `Delete`. The playlist is saved
   as you edit it. A photo or video may also come from an http(s) URL
   (**Add URL**): it is downloaded into a cache when the loop renders
   (revalidated by ETag and size on later renders, with a timeout and a size
   limit) and from then on renders as that cached file.
2. **Render.** Press **Render loop** and ffmpeg turns every item of the
   profile in view into a segment at one resolution (720p or 1080p), one
   frame rate, one codec —
   H.264 Main profile with a silent AAC track where an item has no sound —
   then joins them with faststart into a single `loop.mp4`. Text slides are
   drawn with the system's first Sans font; clock slides and placeholders
   are formatted from the moment the render starts, in the Omarchy
   language. Between items, the playlist's
   **Transition** setting (off, 0.5s, 1s, or 2s; 1s by default) fades video
   and audio together, so the loop runs one fade shorter per boundary than
   the sum of its items — with the transition off, the old hard-cut
   concatenation is copied through unchanged. Photos can drift instead of
   sitting still: the master **Ken Burns** switch and each photo's own
   checkbox turn a slow zoom in, zoom out, or pan on or off per photo.
   A profile's **Layout** can be **Split** instead of the default **Full**:
    the items then play in a main zone on the left two thirds of the frame,
    and text or clock slides marked **Side** in the list fill a strip on
    the right with their own dark background. Side slides pair with the
    main items in order (the last one stays when they run out) and each
    lasts exactly as long as the main item beside it, so a side clock rides
    the whole loop; with no side slide the strip stays blank. **Full**
    renders exactly as before. Fades and photo motion re-encode, so that render takes longer; the
   progress bar covers the join as well as the segments. Each profile
   renders to its own file (`loop.mp4` for Default, `loop-profile-<n>.mp4`
   for the rest); **Start signage** renders any assigned profile whose
   loop is stale before casting. A profile may also carry a **Background
   track** (an audio file, chosen per profile): it is looped to cover the
   whole loop, faded in and out at the edges so the wrap never clicks or
   blasts, limited so the mix never clips, and mixed over the items' own
   sound in the render. With no track chosen, the videos' audio is kept
   exactly as it was.
3. **Serve + cast.** A small HTTP server in Loop serves each rendered file
   with byte ranges on port 18080, at its own URL (`/loop.mp4`,
   `/loop-profile-<n>.mp4`, …); Loop finds TVs on the network (SSDP, then a
   direct subnet probe for routers that block multicast), and plays each
   checked TV the URL of the profile assigned to it via DLNA — different
   TVs can show different loops at the same time. A watchdog polls each TV
   and replays its loop whenever it ends, for as long as Loop stays
   running. While playing, Loop also saves the playback position per
   profile; if the host dies or a TV drops and you start again, each
   profile resumes from its own position — Samsung's player refuses
   `Seek`, so Loop re-renders each loop rotated to start there and plays
   that. A deliberate **Stop signage** forgets the showing profiles'
   positions and the next start begins at their tops. While signage plays,
   Loop also watches each showing profile's clock slides: when the time or
   date they would show changes (respecting each slide's refresh interval
   — 0 means whenever the text changes), it re-renders just those slides
   into a staged file beside the playing loop and serves that file at the
   next natural replay of that profile, so the clock catches up without
   interrupting playback mid-loop. Each TV's row also carries its own
   **Volume** slider and **Mute** switch (DLNA RenderingControl): the
   level is remembered by the TV's address, heard at once when moved,
   and restored on that TV every time Loop connects to it — a TV whose
   volume was never touched here keeps whatever it had.
4. **Watch folder (optional).** Pick a folder with **Choose folder** and
   Loop watches it for the profile in view: a photo or video dropped in
   joins the end of that profile's playlist, one deleted from the folder
   leaves it, and a file replaced in
   place re-renders. Files still being copied are waited out, and manual
   items (picker files, text slides) are never touched by the folder.
   While signage is playing, any such change re-renders that profile's
   loop and replays the new version on its TVs by itself; while it is not,
   the change just lands in the playlist for the next render. Switching
   profiles switches which folder is watched. The checkbox
   turns watching off for that folder (its items stay, as manual ones),
   and an empty or unreadable folder is reported on its own line without
   disturbing what is on the TVs. To take a watched file off the screens,
   delete it from the folder.
5. **Schedule (optional).** Turn **Schedule** on, pick the days and the
   **From**/**to** window, and the signs only show inside it: outside,
   the TVs stay stopped and the status reads "Waiting for the scheduled
   time."; when the window opens, playback starts by itself. A window
   that ends after midnight (From later than to, e.g. 22:00 to 02:00)
   runs overnight into the next day, and equal From/to means the whole
   of each picked day. **Start signage** records the intent to show in
   `settings.json` beside the playlist, and that intent survives the
   host rebooting; only a deliberate **Stop signage** (the window, Space,
   `loop stop`, or Ctrl+C in `loop play`) withdraws it, until the next
   Start — and, as before, a deliberate stop also forgets the position.

To leave the host unattended entirely, install it as a user service:

```bash
loop service install   # ~/.config/systemd/user/loop.service, enabled at login
loop service status    # installed / enabled / active
loop service uninstall
```

The service runs this `loop play` at login with `Restart=on-failure`:
after a crash (a `kill -9` included) systemd brings it back and
playback resumes from the saved position. The same unit ships in
`share/loop.service` for packaged installs.

The machine running Loop is the signage host: keep it awake and Loop open
(or `loop play`, or the installed service, running) while the signs are up.

Developed and tested against a Samsung UN43NU7100 (2018, Tizen). Any DLNA
MediaRenderer should work; containers and codecs the TV cannot decode are
the TV's call — the render normalizes everything it can (see below).

## Install

On Arch Linux or Omarchy, install the `loop` package when it lands: an
Omarchy package is in review in
[omacom/omarchy-pkgs#6873](https://github.com/omacom/omarchy-pkgs/pull/6873),
so build from source for now:

```bash
sudo pacman -S base-devel cmake dbus ffmpeg hicolor-icon-theme qt6-base qt6-declarative qt6-multimedia qt6-svg qt6-wayland xdg-desktop-portal noto-fonts
git clone https://github.com/alesima/loop.git
cd loop
./bin/build
./bin/test
cmake --install build --prefix ~/.local   # per-user install (launcher icon included)
```

Runtime deps are `ffmpeg` and `ffprobe` (rendering), the Qt 6 modules
above (including `qt6-multimedia` for the in-window preview), and
`xdg-desktop-portal` for the file picker. Loop targets Linux desktop
sessions; the optional user systemd service (`loop service install`)
needs a systemd user session.

## Requirements

- `ffmpeg` and `ffprobe` on PATH (rendering).
- A font for text slides (DejaVu, Noto Sans, or Liberation Sans are found
  automatically).
- A firewall rule letting each TV reach this machine on the signage port,
  restricted to the TV's address:

  ```bash
  sudo ufw allow from <tv-ip> to any port 18080 proto tcp
  ```

## Usage

1. Pick a profile under **Playlist profile** (or create one with
   **New profile**), then **Add media** and/or **Add text slide** and/or
   **Add clock slide** (`Ctrl+O` / `Ctrl+T` / `Ctrl+Shift+T`).
2. Optionally pick 720p or 1080p, a fade under **Transition**, whether
   photos drift (**Ken Burns**, per photo in the list too), and a
   **Background track** to play under the whole loop, then
   **Render loop**. The rendered loop plays as a preview in the window
   (play/pause and scrub, muted) so text, color, and order can be checked
   before anything reaches a TV; the preview follows the profile in view,
   so editing after a render clears it until the next render.
3. Check the TVs to show on and assign each one its profile (dropdown in
   the TV's row), press **Start signage** (or `Space`). **Stop signage**
   ends playback everywhere. Repeat steps 1–2 for each group of TVs.

### Command line

For scripts and agents; every command takes `--json` and exits 0 or 1.

| Command | What it does |
| --- | --- |
| `loop check` | Scan for DLNA TVs (with each TV's assigned profile); exit 1 when none answers |
| `loop render` | Render every saved profile to its own looping MP4 |
| `loop play [--profile <name-or-id>] [--watch-folder <path>]` | Start signage and stay running (Ctrl+C stops and withdraws that intent); each TV shows its assigned profile, or only the `--profile` TVs with that flag; with a watch folder, dropped files re-render and replay by themselves. Outside the scheduled window it waits and starts by itself when the window opens |
| `loop stop` | Stop signage on one TV (`--tv`) or every found TV, and withdraw the intent, so a running service stays stopped too |
| `loop status` | Report playback state per TV, with its assigned profile |
| `loop export <package.zip> [--profile <name-or-id>]` | Write the current profile as a shareable package (zip: `playlist.json` with relative paths + the media files; text/clock slides travel in the JSON) |
| `loop import <package.zip> --into <folder> [--replace]` | Unpack a package into the folder and add it to the current profile; `--replace` replaces the current playlist (that flag is the confirmation). Media named in the package but not carried in it are listed as missing, on stderr and in `--json` |
| `loop service install\|uninstall\|status` | Install, remove, or report the user systemd service running `loop play` at login |

`--tv <description-url>` targets one TV without scanning, e.g.
`loop status --tv http://192.168.1.11:9197/dmr`. With `play`, `--profile`
assigns that one TV to the named profile.

## Shortcuts

| Keys | Action |
| --- | --- |
| `Space` | Start or stop signage |
| `Ctrl+O` | Add media |
| `Ctrl+U` | Add media by URL |
| `Ctrl+T` | Add a text slide |
| `Ctrl+Shift+T` | Add a clock slide |
| `Delete` | Remove the selected item |
| `Ctrl+R` | Scan for TVs |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

## Troubleshooting

- **"No TV found on this network."** The TV must be on and on the same
  network; Samsung TVs in deep standby drop Wi-Fi. Client isolation on the
  router blocks TVs from this machine entirely — disable it if scans never
  find anything.
- **Signage never starts / the TV says the resource is not found.** The TV
  downloads the loop from this machine's port 18080. Check the firewall rule
  above (TV's IP → 18080) and that Loop is still running.
- **"Add at least one item first."** A checked TV is assigned to a profile
  with no items yet. Switch to that profile, add media, and start again —
  or assign the TV to a profile that has a playlist.
- **"A playlist file is missing: …"** A file in the playlist was moved or
  deleted. Remove it from the list (it is marked *Missing*) or put it back.
  The same message names a background track that was moved or deleted:
  choose it again, or remove it with **Background track → Remove**.
- **"Could not download a playlist item: …"** The URL behind a remote item
  could not be fetched (or timed out, or was over the size limit). The loop
  already on the TVs keeps playing; fix the link or the server and render again.
- **The Volume slider stays grey.** That TV does not offer DLNA
  RenderingControl volume, so Loop cannot read or set it; the TV's own
  remote still can, and signage plays either way.
- **"No font was found to draw text slides."** Install a Sans font with a
  Bold face (e.g. `noto-fonts` or `ttf-dejavu`).
- **A clock slide shows an old time.** A clock updates when the loop next
  restarts on the TV: Loop stages the refreshed loop in the background and
  serves it at the replay, so a very long loop keeps showing the time it was
  rendered at until its next turn, and a per-slide refresh interval delays
  the update by design.
- **"Watch folder is empty/unavailable: …"** The folder chosen under
  **Watch folder** holds no supported photo or video, or cannot be read.
  The current loop keeps playing; drop a file in, or fix the folder's
  permissions, and watching resumes on its own.
- **The TV stops when the loop ends.** The watchdog lives in Loop: if Loop
  (or `loop play`) is not running, nothing replays the loop. Keep the host
  awake for the whole showing.
- **Nothing shows, and the status says "Waiting for the scheduled time."**
  That is outside the Schedule window (or no day is picked). Outside the
  window the TVs deliberately stay stopped until it opens.
- **The service does not start at login.** `loop service status` says
  whether it is installed, enabled, and active; `journalctl --user -u loop`
  shows what `loop play` said. A deliberate stop (window, `loop stop`,
  Ctrl+C) does not disable the service, but withdraws the intent — the
  next login's `loop play` is a new Start.

## Development

On Arch/Omarchy everything needed is already present (`cmake`, a C++
compiler, Qt 6 base/declarative/svg/wayland/multimedia modules, `ffmpeg`):

```bash
./bin/build                             # cmake into build/
./bin/test                              # build + run the test suite offscreen
cmake --install build --prefix ~/.local # install for this user (launcher)
```

The logic lives in `src/backend.{h,cpp}` (playlist profiles, ffmpeg render
pipeline, TV discovery, DLNA playback, the replay watchdog, the weekly
schedule and its persisted intent, and the systemd service unit),
`src/loopserver.*` (the range-serving HTTP server, one route per profile),
and `src/portalfilepicker.*` (the portal file chooser, adapted from
Omacut); `src/Main.qml` and `src/Preview.qml`
(the in-window loop player, mounted by a Loader only while a rendered loop
is current) are layout and keys only.
Tests drive the real window and the DLNA flow against a fake TV, serve real
byte ranges from the loop server, render a real clock slide and promote its
staged refresh at the replay, and check the i18n catalogs (`en.json` is
the source list; `da` and `pt` ship complete).

## Contributing

Issues and pull requests are welcome. Build and run the tests before
sending a pull request:

```bash
./bin/build
./bin/test
```

## License

MIT: see [LICENSE](LICENSE).
