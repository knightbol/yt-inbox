# YouTube Inbox

A finite watch list for Linux. Put one YouTube channel per line in `channels.txt`.
The first complete check adds its latest eligible upload; subsequent checks add
new videos. Only **Mark watched** or **Skip** removes a video from the inbox.
Playing a video, closing mpv and downloading it never mark it watched.

**1.7.0-c.2:** the GTK desktop app, ncurses terminal UI, command line, feed and
sync logic, installer, mpv extension and tests are written in C. The source ZIP
contains no project Python or Lua scripts. yt-dlp, mpv and ffmpeg remain external
programs; the distribution's yt-dlp still uses Python. This project was written
with AI (OpenAI ChatGPT/Codex) at the owner's request.

[Download the source ZIP](https://github.com/knightbol/yt-inbox/archive/refs/heads/main.zip) ·
[Study the C code (Português)](native/ESTUDAR.md) · [Build and test details](native/README.md)

## Install or update on Arch from a ZIP

Extract the ZIP **into a fresh folder**; open a terminal in the folder containing
this README and the top-level `Makefile`. Close the inbox and its player before
updating. No Git checkout is required.

```sh
sudo pacman -S --needed base-devel curl sqlite ncurses expat json-c gtk3 mpv yt-dlp ffmpeg deno libnotify
make install-desktop && yt-inbox gui
```

Only the package installation uses sudo. `make install-desktop` builds the C app,
installs it for your user, adds **YouTube Inbox** to the application menu, and
enables the daily user timer. The graphical launcher does not need a terminal
emulator. `yt-inbox tui` also works with this installation. Both interfaces use
the same profile; close one before opening the other.

For a TTY-only machine, leave out `gtk3` and `libnotify`, then run
`make install-terminal`. The command-line executable has no GTK dependency.
A plain `yt-inbox` opens the GUI when installed in desktop mode with a display,
and the TUI otherwise. Use `yt-inbox gui` or `yt-inbox tui` for an explicit choice.

To try the GUI before installing anything into your profile:

```sh
make desktop && YT_INBOX_HOME="$PWD/native-demo" ./native/build/yt-inbox-c gui
```

Upgrading from the earlier Python or C releases reuses `channels.txt`, settings,
the database, downloaded media and your existing sync setup. It does not require
a migration or deletion of local data. Old files left by a previous Python
installation are not loaded. Once installed, the extracted folder is no longer
needed to run the app. The [previous source tree](https://github.com/knightbol/yt-inbox/tree/f76700c192a9b17aa026d3e4bc5aa4f006d28ec5)
remains available for comparison or rollback.

## Daily use

1. Open **Edit channels**, paste a channel URL or `@handle` per line, save, then
   **Check now**. In the TUI, `e` edits the same file and `r` checks it.
2. Play the selected video or download it for later. Offline copies take
   priority. In the GUI, the **Offline** column shows the percentage; **Cancel downloads**
   stops the queue. When finished, mark the video watched or skip it. Use **Undo** to reverse
   the last change; **Restore to inbox** makes an old video pending again.
3. For older videos, open the channel archive in the GUI and select **Load older
   videos**. In the TUI press `5`, choose a channel, press Enter, then `n` for
   the next batch. A fetch reads up to 100 upload slots; display pages are 50
   videos. Search filters the channels or titles already loaded.

The daily feed has a short recent window (usually 15 uploads). The archive can
fetch older public uploads in repeated batches; there is no fixed overall limit.
YouTube can remove or restrict a video. A long gap between checks can leave
holes in the inbox; the archive remains available. **Hide Shorts** is on by
default. Videos whose type is not known yet stay hidden until classified; turn
the filter off to show all types. Downloaded files and history are retained
when you change the filter.

The default daily check time is 19:00 local time. Change it in **Settings** or
with `yt-inbox config daily_time 21:30`. Automatic checks use user systemd; the
desktop profile can show a daily notification. List the timer or read the check log:

```sh
systemctl --user list-timers yt-inbox-check.timer
journalctl --user -u yt-inbox-check.service -n 40 --no-pager
```

## Playback and terminal controls

mpv reads your normal `mpv.conf`, input bindings and scripts. **Auto** adjusts
streaming quality using the actual decoder and sustained frame drops. Local
files are played as saved, without transcoding. **Custom** leaves the format and
decoder up to mpv. `save-position-on-quit=yes` in `mpv.conf` enables mpv's own
resume behaviour. No application preference changes the monitor's brightness.

| TUI key | Action |
| --- | --- |
| `1`–`5` | Inbox, watched, skipped, downloads, channels |
| Enter, `w`, `x`, `a`, `u` | Play/open channel, mark watched, skip, restore, undo |
| `/`, `[`, `]` | Filter cached results, previous/next display page |
| `n`, `N` in a channel | Load older uploads, refresh the archive |
| `d`, `D` | Download; remove local files after confirmation |
| `s`, `t` | Toggle Hide Shorts; check another batch of unknown types |
| `m`, `v`, `S` | Playback mode, download quality, synchronise |
| `?`, `q` | Help, quit |

A local Linux virtual terminal can play video through mpv's DRM output if the
GPU, driver and login permissions support it. With one writable tmux client
attached to that VT, playback uses the whole screen, then returns to the same
session. A desktop terminal opens an mpv window. From SSH you can browse and
download without a local video output. Use `yt-inbox tui --video-output auto`
(default), `window` or `drm`.

## Sync two PCs

Local state uses `~/.config/yt-inbox/` (channels, settings, optional sync token),
`~/.local/share/yt-inbox/` (SQLite database, downloaded videos, installed native
programs) and `~/.local/state/yt-inbox/` (locks). XDG overrides are supported.
Only subscriptions and explicit watched/skipped/pending history are synchronised.
Offline files, credentials, settings and video positions stay on their own PC.

An existing sync configuration continues to work. For a new setup:

1. Create a separate **private** GitHub repository, initialized with a README.
   Use a repository-scoped fine-grained token with **Contents: Read and write**.
2. On each PC run `yt-inbox sync setup YOUR_USER/YOUR_PRIVATE_REPO`. Enter the
   token at the hidden local prompt. Do not use the public app repository.
3. Use `yt-inbox sync` to sync now and `yt-inbox sync status` to check the result.
   The user timer normally syncs every five minutes after setup. Changes made
   offline merge on the next successful sync.

The initial pairing makes backups and combines existing history. Later explicit
changes use per-item revisions; a removal cannot be reversed by a stale offline
copy. Do not synchronise a live SQLite database or its WAL files between PCs.
GitHub can read a private repository: this is not end-to-end encryption.
`yt-inbox sync disable` removes the local token and leaves local and remote history in place.

## Useful commands

```sh
yt-inbox --version
yt-inbox --help
yt-inbox check --no-notify
yt-inbox list --json
yt-inbox channels
yt-inbox watched VIDEO_ID
yt-inbox skip VIDEO_ID
yt-inbox restore VIDEO_ID
yt-inbox undo
yt-inbox uninstall
```

Uninstall removes the native program and launchers it manages. Channels, history,
settings, credentials and offline files are retained. No YouTube API key or
YouTube account is required.
