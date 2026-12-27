# Loop

![Loop, with a playlist ready and a Samsung TV found](docs/screenshot.png)

**Digital signage for the TVs you already have.**

Loop turns a playlist of photos, videos, and text slides into one looping
video and plays it, on loop, on the DLNA TVs on your network — from this
machine, with no server to run and nothing installed on the TVs. It is the
signage sibling of [Beam](https://github.com/alesima/beam): Beam casts a
stream; Loop renders a playlist into a stream worth leaving on all day.

## How it works

1. **Playlist.** Add images and videos (multi-select file picker), text
   slides (title, message, seconds per slide), and clock slides (Qt time and
   date formats, seconds per slide). Reorder with Up/Down, remove with the
   button or `Delete`. The playlist is saved as you edit it. Text slides may
   also use the `{time}`, `{date}`, and `{weekday}` placeholders.
2. **Render.** Press **Render loop** and ffmpeg turns every item into a
   segment at one resolution (720p or 1080p), one frame rate, one codec —
   H.264 Main profile with a silent AAC track where an item has no sound —
   then concatenates them with faststart into a single `loop.mp4`. Text
   slides are drawn with the system's first Sans font; clock slides and
   placeholders are formatted from the moment the render starts, in the
   Omarchy language.
3. **Serve + cast.** A small HTTP server in Loop serves that file with byte
   ranges on port 18080; Loop finds TVs on the network (SSDP, then a direct
   subnet probe for routers that block multicast), and plays the loop URL
   on every checked TV via DLNA. A watchdog polls each TV and replays the
   loop whenever it ends, for as long as Loop stays running. While playing,
   Loop also saves the playback position; if the host dies or the TV drops
   and you start again, playback resumes from that position — Samsung's
   player refuses `Seek`, so Loop re-renders the loop rotated to start
   there and plays that. A deliberate **Stop signage** forgets the position
   and the next start begins at the top. While signage plays, Loop also
   watches the clock slides: when the time or date they would show changes
   (respecting each slide's refresh interval — 0 means whenever the text
   changes), it re-renders just those slides into a staged file beside the
   playing loop and serves that file at the next natural replay, so the
   clock catches up without interrupting playback mid-loop.

The machine running Loop is the signage host: keep it awake and Loop open
(or `loop play` running) while the signs are up.

Developed and tested against a Samsung UN43NU7100 (2018, Tizen). Any DLNA
MediaRenderer should work; containers and codecs the TV cannot decode are
the TV's call — the render normalizes everything it can (see below).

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

1. **Add media** and/or **Add text slide** and/or **Add clock slide**
   (`Ctrl+O` / `Ctrl+T` / `Ctrl+Shift+T`).
2. Optionally pick 720p or 1080p, then **Render loop**.
3. Check the TVs to show on, press **Start signage** (or `Space`).
   **Stop signage** ends playback everywhere.

### Command line

For scripts and agents; every command takes `--json` and exits 0 or 1.

| Command | What it does |
| --- | --- |
| `loop check` | Scan for DLNA TVs; exit 1 when none answers |
| `loop render` | Render the saved playlist to the looping MP4 |
| `loop play` | Start signage and stay running (Ctrl+C stops) |
| `loop stop` | Stop signage on one TV (`--tv`) or every found TV |
| `loop status` | Report playback state per TV |

`--tv <description-url>` targets one TV without scanning, e.g.
`loop status --tv http://192.168.1.11:9197/dmr`.

## Shortcuts

| Keys | Action |
| --- | --- |
| `Space` | Start or stop signage |
| `Ctrl+O` | Add media |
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
- **"A playlist file is missing: …"** A file in the playlist was moved or
  deleted. Remove it from the list (it is marked *Missing*) or put it back.
- **"No font was found to draw text slides."** Install a Sans font with a
  Bold face (e.g. `noto-fonts` or `ttf-dejavu`).
- **A clock slide shows an old time.** A clock updates when the loop next
  restarts on the TV: Loop stages the refreshed loop in the background and
  serves it at the replay, so a very long loop keeps showing the time it was
  rendered at until its next turn, and a per-slide refresh interval delays
  the update by design.
- **The TV stops when the loop ends.** The watchdog lives in Loop: if Loop
  (or `loop play`) is not running, nothing replays the loop. Keep the host
  awake for the whole showing.

## Development

On Arch/Omarchy everything needed is already present (`cmake`, a C++
compiler, Qt 6 base/declarative/svg/wayland modules, `ffmpeg`):

```bash
./bin/build                             # cmake into build/
./bin/test                              # build + run the test suite offscreen
cmake --install build --prefix ~/.local # install for this user (launcher)
```

The logic lives in `src/backend.{h,cpp}` (playlist, ffmpeg render pipeline,
TV discovery, DLNA playback, and the replay watchdog), `src/loopserver.*`
(the range-serving HTTP server), and `src/portalfilepicker.*` (the portal
file chooser, adapted from Omacut); `src/Main.qml` is layout and keys only.
Tests drive the real window and the DLNA flow against a fake TV, serve real
byte ranges from the loop server, render a real clock slide and promote its
staged refresh at the replay, and check the i18n catalogs (`en.json` is
the source list; `da` and `pt` ship complete).

## License

MIT — see [LICENSE](LICENSE).
