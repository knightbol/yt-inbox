CC ?= cc
PKG_CONFIG ?= pkg-config
PKGS = libcurl sqlite3 ncursesw expat json-c
CPPFLAGS += -D_GNU_SOURCE -D_XOPEN_SOURCE_EXTENDED=1 $(shell $(PKG_CONFIG) --cflags $(PKGS))
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm
GTK = gtk+-3.0
GTK_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(GTK))
GTK_LIBS = $(shell $(PKG_CONFIG) --libs $(GTK))
# mpv exports the client API to its plugin. Only the header is needed, not libmpv.
MPV_CFLAGS ?=
CORE = build/util.o build/store.o build/feeds.o build/sync.o build/player.o build/adaptive.o build/tmux.o \
       build/tui.o build/install.o build/uninstall.o build/notifications.o
GUI = build/gui.o build/gui_jobs.o

.PHONY: all terminal desktop check-gtk clean test test-gui test-mpv sanitize
all: terminal $(if $(shell $(PKG_CONFIG) --exists $(GTK) && echo yes),desktop)
terminal: build/yt-inbox-c build/playback.so
desktop: terminal build/yt-inbox-gui
check-gtk:
	@$(PKG_CONFIG) --exists $(GTK) || { echo 'Desktop build needs GTK 3 development files (Arch: gtk3). Use make terminal for the TUI.' >&2; exit 1; }
build:
	mkdir -p $@
build/embed: embed.c | build
	$(CC) -std=c11 -Wall -Wextra -O2 $< -o $@
build/schema.h: schema.sql build/embed
	build/embed schema_sql < $< > $@.tmp
	mv $@.tmp $@
build/%.o: %.c inbox.h build/schema.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@
$(GUI): CPPFLAGS += $(GTK_CFLAGS)
$(GUI): | check-gtk
build/yt-inbox-c: build/main.o $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
build/yt-inbox-gui: $(GUI) build/dispatch.o $(CORE)
	$(CC) $(LDFLAGS) $^ $(GTK_LIBS) $(LDLIBS) -o $@
build/playback.so: adaptive_mpv.c adaptive.c adaptive.h | build
	$(CC) $(CPPFLAGS) $(MPV_CFLAGS) $(CFLAGS) -fPIC -shared $(LDFLAGS) adaptive_mpv.c adaptive.c -lm -o $@
build/dispatch.o: main.c inbox.h build/schema.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -DYTI_NO_MAIN -MMD -MP -c $< -o $@
build/test-driver: tests/driver.c build/dispatch.o $(CORE)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I. $^ -Wl,--wrap=http $(LDLIBS) -o $@
build/test-c: tests/test_c.c build/dispatch.o $(CORE)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I. $^ -Wl,--wrap=http $(LDLIBS) -lutil -o $@
build/test-gui: tests/test_gui.c gui.c gui_jobs.h build/gui_jobs.o build/dispatch.o $(CORE) | check-gtk
	$(CC) $(CPPFLAGS) $(GTK_CFLAGS) $(CFLAGS) $(LDFLAGS) -I. $< $(filter %.o,$^) -Wl,--wrap=http $(GTK_LIBS) $(LDLIBS) -o $@
test-gui: desktop build/test-gui
	./build/test-gui
build/test-adaptive: tests/test_adaptive.c adaptive.c adaptive.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I. tests/test_adaptive.c adaptive.c -lm -o $@
build/test-adaptive-mpv: tests/test_adaptive_mpv.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(shell $(PKG_CONFIG) --libs json-c) -lm -o $@
test-mpv: build/playback.so build/test-adaptive-mpv
	./build/test-adaptive-mpv ./build/playback.so
test: all build/test-driver build/test-c build/test-adaptive
	./build/test-c
	./build/test-adaptive
sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS='-O1 -g -std=c11 -Wall -Wextra -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer' LDFLAGS='-fsanitize=address,undefined' test
clean:
	$(RM) -r build
-include $(wildcard build/*.d)
