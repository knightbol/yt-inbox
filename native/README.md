# Native build

The public [README](../README.md) covers ZIP installation on Arch, upgrading,
channel archives, private sync and daily use. [ESTUDAR.md](ESTUDAR.md) explains
the implementation in European Portuguese.

The C11/POSIX application targets Linux. It uses SQLite for durable state,
libcurl for HTTPS, Expat for XML, json-c for JSON and ncursesw for the TUI.
GTK 3 is optional: only `yt-inbox-gui` uses it. The C mpv plugin uses the
public `mpv/client.h` API; the running mpv supplies those symbols. Arch's `mpv`
package contains that header. The application never invokes an old Python GUI
or installs a Lua script. yt-dlp, mpv, ffmpeg and yt-dlp's JavaScript components
are still distribution packages, not bundled or rewritten by this project.

From the **repository root**:

```sh
make desktop                   # CLI, TUI, GTK window and playback.so
make terminal                  # CLI, TUI and playback.so; no GTK required
./native/build/yt-inbox-c gui  # run directly without installing
make test                      # C tests using temporary profiles and fixtures
make test-gui                  # interact with GTK widgets on a real or virtual display
make test-mpv                  # real mpv and ffmpeg, local generated media
make sanitize                  # rebuild with AddressSanitizer and UBSan; run C tests
```

`make` builds the GUI when GTK 3 development files are present. `make desktop`
requires them and gives a clear error if missing. `make -C native` works as in
earlier source ZIPs. A C compiler, `make` and `pkg-config`/`pkgconf` are build-time
requirements. No Python interpreter is required by the build, installer or test
runner. On Debian, typical development packages are `build-essential pkg-config
libcurl4-openssl-dev libsqlite3-dev libncurses-dev libexpat1-dev libjson-c-dev
libmpv-dev` plus `libgtk-3-dev` for a desktop build.

`make install-desktop` and `make install-terminal` build and install the matching
primary profile. For an installation without starting systemd, run the desired
build followed by `./native/build/yt-inbox-c install --primary --desktop --no-enable`
(or `--terminal`). Plain `./native/build/yt-inbox-c install` installs the native
command `yt-inbox-c` alongside an existing primary launcher. Install for your own
user. Testing or studying with `YT_INBOX_HOME="$PWD/native-demo"` isolates your data.

`yt-inbox-c` and `yt-inbox-gui` share the same database and use an exclusive
interface lock. Slow desktop jobs run outside the GTK main loop; each worker
opens its own database connection. The mpv plugin is a separate shared object
loaded by mpv. It does not link against the GTK app or store watch history.

The tests never need a real subscription, GitHub token, YouTube login or public
network. HTTP fixtures are linked only into test executables. The standard
GitHub sync and normal playback keep their own real transport and user config.
