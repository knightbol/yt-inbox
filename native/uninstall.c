/* Remove our installed entry points, never the user's profile or offline media. */
#include "inbox.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool link_points_to(const char *path, const char *target)
{
    char value[PATH_MAX];
    ssize_t n = readlink(path, value, sizeof value - 1);
    if (n < 0 || n >= (ssize_t)sizeof value - 1)
        return false;
    value[n] = 0;
    if (!strcmp(value, target))
        return true;
    struct stat a, b;
    return !stat(path, &a) && !stat(target, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
static int unlink_file(App *a, const char *dir, const char *name)
{
    char *path = strf("%s/%s", dir, name);
    int rc = 0;
    if (unlink(path) && errno != ENOENT)
        rc = fail(a, "Cannot remove %s: %s", path, strerror(errno));
    free(path);
    return rc;
}
static int unlink_launcher(App *a, const char *dir, const char *name, const char *target)
{
    char *path = strf("%s/%s", dir, name);
    bool ours = link_points_to(path, target);
    free(path);
    return ours ? unlink_file(a, dir, name) : 0;
}
static char *parent_dir(const char *path)
{
    char *dir = strdup(path);
    *strrchr(dir, '/') = 0;
    return dir;
}
static int manage_unit(App *a, const char *action, const char *unit)
{
    char *argv[] = {"systemctl",
                    "--user",
                    (char *)action,
                    unit && !strcmp(action, "disable") ? "--now" : (char *)unit,
                    unit && !strcmp(action, "disable") ? (char *)unit : NULL,
                    NULL};
    Buffer ignored = {0};
    int rc = process(a, argv, 12, &ignored, false);
    buffer_free(&ignored);
    return rc;
}
int uninstall_native(App *a, bool use_systemd)
{
    bool isolated = getenv("YT_INBOX_HOME") && *getenv("YT_INBOX_HOME");
    if (geteuid() == 0 && !isolated)
        return fail(a, "Uninstall as your normal user, without sudo");
    int lock = lock_file(a, "interface.lock");
    if (lock < 0)
        return -1;
    char *config_base = parent_dir(a->config), *data_base = parent_dir(a->data);
    char *dir = strf("%s/native", a->data),
         *bin = isolated ? strf("%s/bin", config_base) : strf("%s/.local/bin", getenv("HOME"));
    char *binary = strf("%s/yt-inbox-c", dir), *gui = strf("%s/yt-inbox-gui", dir);
    char *primary_path = strf("%s/yt-inbox", bin), *native_path = strf("%s/yt-inbox-c", bin);
    char *units = strf("%s/systemd/user", config_base), *apps = strf("%s/applications", data_base);
    const char *unit_names[] = {"yt-inbox-check.timer",   "yt-inbox-sync.timer",
                                "yt-inbox-check.service", "yt-inbox-sync.service",
                                "yt-inbox-gui.service",   "yt-inbox-notify.service"};
    bool primary = link_points_to(primary_path, binary);
    int rc = 0;
    if (!primary && !link_points_to(native_path, binary)) {
        puts("No managed native launcher in this profile.");
        goto done;
    }
    struct stat st;
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode)) {
        rc = fail(a, "Expected an installed directory: %s", dir);
        goto done;
    }
    bool with_manager = primary && use_systemd && !isolated && available("systemctl");
    if (primary) {
        if (with_manager) {
            for (size_t i = 0; i < sizeof unit_names / sizeof *unit_names; i++) {
                char *unit = strf("%s/%s", units, unit_names[i]);
                bool installed = !access(unit, F_OK);
                free(unit);
                if (installed && manage_unit(a, i < 2 ? "disable" : "stop", unit_names[i])) {
                    rc = fail(a,
                              "Could not stop %s. If there is no user systemd session, use "
                              "uninstall --no-systemd.",
                              unit_names[i]);
                    goto done;
                }
            }
        }
        for (size_t i = 0; i < sizeof unit_names / sizeof *unit_names && !rc; i++) {
            if (i < 2) {
                char *target = strf("%s/%s", units, unit_names[i]);
                char *wants = strf("%s/timers.target.wants", units);
                rc = unlink_launcher(a, wants, unit_names[i], target);
                free(target);
                free(wants);
            }
            if (!rc)
                rc = unlink_file(a, units, unit_names[i]);
        }
        if (!rc)
            rc = unlink_file(a, apps, "yt-inbox.desktop");
        if (!rc && with_manager)
            rc = manage_unit(a, "daemon-reload", NULL);
        if (rc)
            goto done;
    }
    if (unlink_launcher(a, bin, "yt-inbox", binary) ||
        unlink_launcher(a, bin, "yt-inbox-c", binary) ||
        unlink_launcher(a, bin, "yt-inbox-gui", gui) || unlink_file(a, dir, "yt-inbox-gui") ||
        unlink_file(a, dir, "playback.so") || unlink_file(a, dir, "yt-inbox-c")) {
        rc = -1;
        goto done;
    }
    if (rmdir(dir) && errno != ENOENT && errno != ENOTEMPTY)
        rc = fail(a, "Cannot remove %s: %s", dir, strerror(errno));
    if (!rc)
        puts("Native app removed. Channels, history, settings, sync and downloads were kept.");
done:
    free(config_base);
    free(data_base);
    free(dir);
    free(bin);
    free(binary);
    free(gui);
    free(primary_path);
    free(native_path);
    free(units);
    free(apps);
    close(lock);
    return rc;
}
