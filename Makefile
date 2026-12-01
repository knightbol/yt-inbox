# Convenience targets for a freshly extracted source ZIP.
.PHONY: all desktop terminal test test-gui test-mpv clean sanitize install-desktop install-terminal
all desktop terminal test test-gui test-mpv clean sanitize:
	$(MAKE) -C native $@
install-desktop: desktop
	./native/build/yt-inbox-c install --primary --desktop
install-terminal: terminal
	./native/build/yt-inbox-c install --primary --terminal
