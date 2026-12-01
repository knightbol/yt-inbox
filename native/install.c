/* User-local installation. No root, package changes or shell wrappers. */
#include "inbox.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void unit_character(Buffer *out, unsigned char c, bool command)
{
    const char *escaped = c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : NULL;
    if (escaped) {
        buffer_add(out, escaped, 2);
        return;
    }
    if (c == '\\' || c == '"')
        buffer_add(out, "\\", 1);
    buffer_add(out, &c, 1);
    if (c == '%' || (command && c == '$'))
        buffer_add(out, &c, 1);
}
static char *unit_quote(const char *value)
{
    Buffer b = {0};
    buffer_add(&b, "\"", 1);
    for (; *value; value++)
        unit_character(&b, (unsigned char)*value, true);
    buffer_add(&b, "\"", 1);
    return b.data;
}
static char *desktop_quote(const char *value)
{
    /* Desktop Entry strings are decoded before Exec arguments are parsed. */
    Buffer b = {0};
    buffer_add(&b, "\"", 1);
    for (; *value; value++) {
        const char *s = *value == '\\'   ? "\\\\\\\\"
                        : *value == '"'  ? "\\\\\""
                        : *value == '`'  ? "\\\\`"
                        : *value == '$'  ? "\\\\$"
                        : *value == '%'  ? "%%"
                        : *value == '\n' ? "\\n"
                        : *value == '\r' ? "\\r"
                        : *value == '\t' ? "\\t"
                                         : NULL;
        buffer_add(&b, s ? s : value, s ? strlen(s) : 1);
    }
    buffer_add(&b, "\"", 1);
    return b.data;
}
static void environment_line(Buffer *out, const char *key, const char *value)
{
    char *prefix = strf("Environment=\"%s=", key);
    buffer_add(out, prefix, strlen(prefix));
    free(prefix);
    for (; *value; value++)
        unit_character(out, (unsigned char)*value, false);
    buffer_add(out, "\"\n", 2);
}
static void desktop_environment(Buffer *out, const char *key, const char *value)
{
    char *assignment = strf("%s=%s", key, value), *quoted = desktop_quote(assignment);
    buffer_add(out, quoted, strlen(quoted));
    buffer_add(out, " ", 1);
    free(assignment);
    free(quoted);
}
static int write_named(App *a, const char *directory, const char *name, const char *text, int mode)
{
    char *path = strf("%s/%s", directory, name);
    int rc = atomic_write(a, path, text, strlen(text), mode);
    free(path);
    return rc;
}
static int remove_named(App *a, const char *directory, const char *name)
{
    char *path = strf("%s/%s", directory, name);
    int rc = unlink(path);
    if (rc && errno != ENOENT)
        rc = fail(a, "Cannot remove %s: %s", path, strerror(errno));
    else
        rc = 0;
    free(path);
    return rc;
}
static int remove_managed_link(App *a, const char *directory, const char *name, const char *target)
{
    char *path = strf("%s/%s", directory, name);
    struct stat st;
    int rc = 0;
    if (lstat(path, &st)) {
        if (errno != ENOENT)
            rc = fail(a, "Cannot inspect %s: %s", path, strerror(errno));
    } else if (S_ISLNK(st.st_mode)) {
        char link[PATH_MAX];
        ssize_t n = readlink(path, link, sizeof link - 1);
        if (n < 0)
            rc = fail(a, "Cannot inspect launcher %s: %s", path, strerror(errno));
        else {
            link[n] = 0;
            if (!strcmp(link, target) && unlink(path))
                rc = fail(a, "Cannot remove launcher %s: %s", path, strerror(errno));
        }
    }
    free(path);
    return rc;
}
static int read_binary(App *a, const char *source, Buffer *bytes)
{
    int fd = open(source, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return fail(a, "Cannot read %s: %s", source, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 100000000) {
        close(fd);
        return fail(a, "Invalid executable or asset: %s", source);
    }
    char block[32768];
    ssize_t n;
    int rc = 0;
    while ((n = read(fd, block, sizeof block)) != 0) {
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || bytes->len + (size_t)n > 100000000) {
            rc = fail(a, "Cannot read executable or asset: %s", source);
            break;
        }
        buffer_add(bytes, block, (size_t)n);
    }
    close(fd);
    return rc;
}
static int install_link(App *a, const char *directory, const char *name, const char *source)
{
    char *path = strf("%s/%s", directory, name), *temp = strf("%s.tmp-XXXXXX", path);
    int fd = mkostemp(temp, O_CLOEXEC), rc = -1;
    if (fd < 0) {
        fail(a, "Cannot prepare launcher %s: %s", path, strerror(errno));
        goto done;
    }
    close(fd);
    if (unlink(temp) || symlink(source, temp) || rename(temp, path)) {
        fail(a, "Cannot install launcher %s: %s", path, strerror(errno));
        goto done;
    }
    fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        fail(a, "Cannot open launcher directory: %s", strerror(errno));
        goto done;
    }
    rc = fsync(fd);
    close(fd);
    if (rc)
        fail(a, "Cannot persist launcher: %s", strerror(errno));
done:
    unlink(temp);
    free(path);
    free(temp);
    return rc;
}
static int systemctl(App *a, char *const arguments[])
{
    char *argv[24] = {"systemctl", "--user"};
    size_t i = 0;
    for (; arguments[i] && i < 20; i++)
        argv[i + 2] = arguments[i];
    argv[i + 2] = NULL;
    Buffer output = {0};
    int rc = process(a, argv, 10, &output, false);
    buffer_free(&output);
    return rc;
}
static int import_desktop_environment(App *a)
{
    const char *names[] = {"DISPLAY",
                           "WAYLAND_DISPLAY",
                           "XAUTHORITY",
                           "XDG_CURRENT_DESKTOP",
                           "DBUS_SESSION_BUS_ADDRESS",
                           "XDG_CONFIG_HOME",
                           "XDG_DATA_HOME",
                           "XDG_STATE_HOME",
                           NULL};
    char *args[12] = {"import-environment"};
    size_t n = 1;
    for (size_t i = 0; names[i]; i++)
        if (getenv(names[i]))
            args[n++] = (char *)names[i];
    args[n] = NULL;
    return n > 1 ? systemctl(a, args) : 0;
}
static char *check_timer(App *a)
{
    return strf("[Unit]\nDescription=Daily YouTube inbox\n\n[Timer]\nOnCalendar=*-*-* "
                "%s:00\nOnStartupSec=90s\nPersistent=true\nAccuracySec=1min\nUnit=yt-inbox-"
                "check.service\n\n[Install]\nWantedBy=timers.target\n",
                jstr(a->settings, "daily_time"));
}

int update_schedule(App *a)
{
    char *parent = strdup(a->config);
    *strrchr(parent, '/') = 0;
    char *units = strf("%s/systemd/user", parent),
         *service = strf("%s/yt-inbox-check.service", units);
    free(parent);
    int rc = -1;
    struct stat st;
    if (stat(service, &st)) {
        if (errno == ENOENT) {
            puts("Schedule saved. Install the app to activate daily checks.");
            rc = 0;
        } else
            fail(a, "Cannot inspect installed check service: %s", strerror(errno));
        goto done;
    }
    if (!S_ISREG(st.st_mode)) {
        fail(a, "The installed check service is not a regular file");
        goto done;
    }
    char *timer = check_timer(a);
    rc = write_named(a, units, "yt-inbox-check.timer", timer, 0600);
    free(timer);
    const char *isolated = getenv("YT_INBOX_HOME");
    if (!rc && isolated && *isolated) {
        puts("Schedule staged in the isolated profile; user services were not changed.");
        goto done;
    }
    if (!rc) {
        char *reload[] = {"daemon-reload", NULL};
        rc = systemctl(a, reload);
    }
    if (!rc) {
        /* try-restart preserves an inactive timer and its enablement state. */
        char *restart[] = {"try-restart", "yt-inbox-check.timer", NULL};
        rc = systemctl(a, restart);
    }
done:
    free(units);
    free(service);
    return rc;
}

int install_native(App *a, bool enable, bool primary, const char *profile)
{
    if (profile && strcmp(profile, "terminal") && strcmp(profile, "desktop"))
        return fail(a, "Use --terminal or --desktop for the installation profile");
    bool explicit_terminal = profile && !strcmp(profile, "terminal");
    bool explicit_desktop = profile && !strcmp(profile, "desktop");
    bool terminal =
        profile ? explicit_terminal : json_object_get_boolean(jget(a->settings, "terminal_only"));
    const char *isolated = getenv("YT_INBOX_HOME");
    bool isolated_home = isolated && *isolated;
    bool manage_services = enable && !isolated_home;
    if (geteuid() == 0 && !isolated_home)
        return fail(a, "Install as your normal user, without sudo");
    char *directory = strf("%s/native", a->data), *binary = strf("%s/yt-inbox-c", directory),
         *plugin = strf("%s/playback.so", directory),
         *plugin_source = strf("%s/playback.so", a->assets),
         *gui = strf("%s/yt-inbox-gui", directory),
         *gui_source = strf("%s/yt-inbox-gui", a->assets);
    char *root = NULL, *bin = NULL, *units = NULL, *desktops = NULL, *exec = NULL;
    Buffer executable_bytes = {0}, plugin_bytes = {0}, gui_bytes = {0}, environment = {0},
           desktop_env = {0};
    bool have_gui = false, success = false;
    int rc = -1;
    struct stat st;
    if (!explicit_terminal) {
        if (!stat(gui_source, &st)) {
            if (!S_ISREG(st.st_mode) || access(gui_source, R_OK | X_OK)) {
                fail(a, "The optional GUI is not an executable file: %s", gui_source);
                goto done;
            }
            have_gui = true;
        } else if (errno != ENOENT) {
            fail(a, "Cannot inspect optional GUI: %s", strerror(errno));
            goto done;
        }
    }
    if (explicit_desktop && !have_gui) {
        fail(a, "The desktop profile requires yt-inbox-gui beside the native executable");
        goto done;
    }
    /* Read the complete bundle first, including when reinstalling itself. */
    if (read_binary(a, a->executable, &executable_bytes) ||
        read_binary(a, plugin_source, &plugin_bytes) ||
        (have_gui && read_binary(a, gui_source, &gui_bytes)))
        goto done;
    if (isolated_home) {
        root = strdup(a->config);
        *strrchr(root, '/') = 0;
        bin = strf("%s/bin", root);
        units = strf("%s/systemd/user", root);
        desktops = strf("%s/applications", root);
        environment_line(&environment, "YT_INBOX_HOME", root);
        desktop_environment(&desktop_env, "YT_INBOX_HOME", root);
    } else {
        bin = strf("%s/.local/bin", getenv("HOME"));
        root = strdup(a->config);
        *strrchr(root, '/') = 0;
        units = strf("%s/systemd/user", root);
        char *data_parent = strdup(a->data);
        *strrchr(data_parent, '/') = 0;
        desktops = strf("%s/applications", data_parent);
        free(data_parent);
        const char *names[] = {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"};
        const char *paths[] = {a->config, a->data, a->state};
        for (int i = 0; i < 3; i++) {
            char *parent = strdup(paths[i]);
            *strrchr(parent, '/') = 0;
            environment_line(&environment, names[i], parent);
            desktop_environment(&desktop_env, names[i], parent);
            free(parent);
        }
    }
    if (mkdirs(a, directory) || mkdirs(a, bin) ||
        atomic_write(a, plugin, plugin_bytes.data, plugin_bytes.len, 0600) ||
        (have_gui && atomic_write(a, gui, gui_bytes.data, gui_bytes.len, 0755)) ||
        atomic_write(a, binary, executable_bytes.data, executable_bytes.len, 0755) ||
        install_link(a, bin, "yt-inbox-c", binary) ||
        (have_gui && install_link(a, bin, "yt-inbox-gui", gui)) ||
        (!have_gui && (remove_managed_link(a, bin, "yt-inbox-gui", gui) ||
                       remove_named(a, directory, "yt-inbox-gui"))) ||
        remove_named(a, directory, "playback.lua"))
        goto done;
    if (profile) {
        json_object_object_add(a->settings, "terminal_only", json_object_new_boolean(terminal));
        if (settings_save(a))
            goto done;
    }
    if (!primary) {
        printf("Installed %s/yt-inbox-c%s. Existing primary launcher and timers retained.\n", bin,
               have_gui ? " and yt-inbox-gui" : "");
        success = true;
        goto done;
    }
    if (install_link(a, bin, "yt-inbox", binary) || mkdirs(a, units) || mkdirs(a, desktops))
        goto done;
    bool desktop = !terminal && have_gui;
    exec = unit_quote(binary);
    char *desktop_exec = desktop_quote(binary);
    char *entry = strf("[Desktop Entry]\nType=Application\nName=YouTube Inbox\n"
                       "Comment=Daily uploads from your chosen channels\n"
                       "Exec=/usr/bin/env %s%s %s\nIcon=video-x-generic\nTerminal=%s\n"
                       "Categories=AudioVideo;Network;\nStartupNotify=%s\n"
                       "X-GNOME-UsesNotifications=true\n",
                       desktop_env.data, desktop_exec, desktop ? "gui" : "tui",
                       desktop ? "false" : "true", desktop ? "true" : "false");
    free(desktop_exec);
    rc = write_named(a, desktops, "yt-inbox.desktop", entry, 0600);
    free(entry);
    if (rc)
        goto done;
    bool notifications = desktop && available("notify-send");
    char *service = strf(
        "[Unit]\nDescription=Fetch YouTube uploads "
        "(C)\nStartLimitIntervalSec=0\n\n[Service]\nType=oneshot\n%sExecStart=%s check "
        "--scheduled%s\nRestart=on-failure\nRestartSec=15min\nTimeoutStartSec=30min\nUMask=0077\n",
        environment.data, exec, notifications ? "" : " --no-notify");
    rc = write_named(a, units, "yt-inbox-check.service", service, 0600);
    free(service);
    if (rc)
        goto done;
    char *timer = check_timer(a);
    rc = write_named(a, units, "yt-inbox-check.timer", timer, 0600);
    free(timer);
    if (rc)
        goto done;
    service = strf("[Unit]\nDescription=Synchronize YouTube Inbox "
                   "(C)\n\n[Service]\nType=oneshot\n%sExecStart=%s sync "
                   "--quiet\nTimeoutStartSec=4min\nUMask=0077\n",
                   environment.data, exec);
    rc = write_named(a, units, "yt-inbox-sync.service", service, 0600);
    free(service);
    if (rc)
        goto done;
    timer = "[Unit]\nDescription=Synchronize YouTube Inbox every five "
            "minutes\n\n[Timer]\nOnStartupSec=45s\nOnUnitInactiveSec=5min\nAccuracySec=15s\nUnit="
            "yt-inbox-sync.service\n\n[Install]\nWantedBy=timers.target\n";
    if (write_named(a, units, "yt-inbox-sync.timer", timer, 0600))
        goto done;
    service = strf("[Unit]\nDescription=YouTube Inbox notification "
                   "(C)\nAfter=graphical-session.target\nPartOf=graphical-session.target\n"
                   "StartLimitIntervalSec=0\n\n[Service]\nType=simple\n%sExecStart=%s notify\n"
                   "Restart=on-failure\nRestartSec=15min\nRuntimeMaxSec=24h\n"
                   "TimeoutStopSec=5s\nKillMode=control-group\nUMask=0077\n",
                   environment.data, exec);
    rc = write_named(a, units, "yt-inbox-notify.service", service, 0600);
    free(service);
    if (rc)
        goto done;
    if (desktop) {
        service = strf("[Unit]\nDescription=YouTube Inbox window (C)\n"
                       "After=graphical-session.target\nPartOf=graphical-session.target\n\n"
                       "[Service]\nType=simple\n%sExecStart=%s gui\nUMask=0077\n",
                       environment.data, exec);
        rc = write_named(a, units, "yt-inbox-gui.service", service, 0600);
        free(service);
    } else {
        char *old_gui_service = strf("%s/yt-inbox-gui.service", units);
        bool old_gui = !access(old_gui_service, F_OK);
        free(old_gui_service);
        if (manage_services && old_gui) {
            char *stop[] = {"stop", "yt-inbox-gui.service", NULL};
            if (systemctl(a, stop))
                goto done;
        }
        rc = remove_named(a, units, "yt-inbox-gui.service");
    }
    if (rc)
        goto done;
    if (manage_services) {
        if (import_desktop_environment(a))
            goto done;
        char *reload[] = {"daemon-reload", NULL};
        if (systemctl(a, reload))
            goto done;
        if (terminal) {
            char *stop[] = {"stop", "yt-inbox-notify.service", NULL};
            if (systemctl(a, stop))
                goto done;
        }
        char *start[] = {"enable", "--now", "yt-inbox-check.timer", NULL};
        if (systemctl(a, start))
            goto done;
        if (sync_configured(a)) {
            char *sync[] = {"enable", "--now", "yt-inbox-sync.timer", NULL};
            if (systemctl(a, sync))
                goto done;
        }
    }
    printf("Installed %s/yt-inbox (C, %s). Daily checks use %s local time.\n", bin,
           desktop ? "desktop" : "terminal", jstr(a->settings, "daily_time"));
    if (enable && isolated_home)
        puts("Units staged in the isolated profile; user services were not changed.");
    success = true;
done:
    free(directory);
    free(binary);
    free(plugin);
    free(plugin_source);
    free(gui);
    free(gui_source);
    free(root);
    free(bin);
    free(units);
    free(desktops);
    free(exec);
    buffer_free(&executable_bytes);
    buffer_free(&plugin_bytes);
    buffer_free(&gui_bytes);
    buffer_free(&environment);
    buffer_free(&desktop_env);
    return success ? 0 : -1;
}
