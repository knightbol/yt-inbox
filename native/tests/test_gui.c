/* GTK behaviour test, including real worker subprocesses. No Python, HTTP or
 * media executable is used. Link gui_jobs.o, dispatch.o and the core objects
 * (not gui.o), GTK libraries and -Wl,--wrap=http. Run under an existing display
 * or `xvfb-run -a build/test-gui`. Missing displays return 77, never a false pass.
 */
#define YTI_GUI_NO_MAIN
#include "../gui.c"
#include <ftw.h>

#define TEST_CID "UCaaaaaaaaaaaaaaaaaaaaaa"
#define TEST_VID "v0000000001"

int __wrap_http(App *a, const char *url, const char *token, const char *body, size_t limit,
                Buffer *out, long *status)
{
    (void)url;
    (void)token;
    (void)body;
    (void)limit;
    (void)out;
    (void)status;
    return fail(a, "Live network is forbidden in the GTK test");
}

static int remove_fixture(const char *path, const struct stat *st, int type, struct FTW *walk)
{
    (void)st;
    (void)type;
    (void)walk;
    return remove(path);
}
static void pump(void)
{
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
}
static gboolean settle(Gui *g)
{
    gint64 deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
    do {
        pump();
        if (!gui_jobs_running(g->jobs) && !g->search_source)
            return TRUE;
        g_usleep(10000);
    } while (g_get_monotonic_time() < deadline);
    return FALSE;
}
static int visible_rows(Gui *g)
{
    return gtk_tree_model_iter_n_children(GTK_TREE_MODEL(g->model), NULL);
}
static gboolean saved_status(Gui *g, const char *wanted)
{
    Json *rows = db_rows(&g->app, "SELECT status FROM videos WHERE id=%Q", TEST_VID);
    gboolean matches = rows && !strcmp(jstr(jfirst(rows), "status"), wanted);
    json_object_put(rows);
    return matches;
}
static void select_first(Gui *g)
{
    GtkTreePath *path = gtk_tree_path_new_from_indices(0, -1);
    gtk_tree_selection_select_path(gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree)), path);
    gtk_tree_path_free(path);
    pump();
}
/* Exercise the real yt-dlp -> worker -> GTK pipe, including cancellation,
 * without touching the network or depending on media tools. */
static gboolean install_fake_media(const char *root)
{
    g_autofree char *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree char *downloader = g_build_filename(root, "yt-dlp", NULL);
    g_autofree char *ffmpeg = g_build_filename(root, "ffmpeg", NULL);
    g_autofree char *path = g_strconcat(root, ":", g_getenv("PATH"), NULL);
    return self && symlink(self, downloader) == 0 && symlink(self, ffmpeg) == 0 &&
           setenv("PATH", path, 1) == 0;
}

static gboolean download_cell_reaches(Gui *g, const char *wanted)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    do {
        pump();
        GtkTreeIter iter;
        if (!gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g->model), &iter))
            return FALSE;
        g_autofree char *value = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(g->model), &iter, COL_DOWNLOAD, &value, -1);
        if (!g_strcmp0(value, wanted))
            return TRUE;
        g_usleep(10000);
    } while (g->transfer_job && g_get_monotonic_time() < deadline);
    return FALSE;
}

static int exercise(Gui *g)
{
#define EXPECT(condition)                                                                          \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "GTK FAIL line %d: %s\nApplication: %s\nStatus: %s\n", __LINE__,       \
                    #condition, g->app.error,                                                      \
                    g->status ? gtk_label_get_text(GTK_LABEL(g->status)) : "");                    \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
    EXPECT(
        db_exec(&g->app,
                "INSERT INTO channels(id,name,added_at) VALUES(%Q,'Canal',100);"
                "INSERT INTO videos VALUES(%Q,%Q,'Açores — História',200,200,'pending',0,200);"
                "INSERT INTO videos VALUES('v0000000002',%Q,'A short',100,100,'pending',0,100);"
                "INSERT INTO videos VALUES('v0000000003',%Q,'Unknown type',90,90,'pending',0,90);"
                "INSERT INTO catalogue_state VALUES(%Q,101,0,1,100)",
                TEST_CID, TEST_VID, TEST_CID, TEST_CID, TEST_CID, TEST_CID) == 0);
    EXPECT(record_type(&g->app, TEST_VID, 0) == 0);
    EXPECT(record_type(&g->app, "v0000000002", 1) == 0);
    for (int i = 0; i < 53; i++) {
        char id[12];
        snprintf(id, sizeof id, "a%010d", i);
        EXPECT(db_exec(&g->app, "INSERT INTO catalogue VALUES(%Q,%Q,%Q,%d,1)", id, TEST_CID,
                       i == 52 ? "Archive target 52" : "Archive entry", i + 1) == 0);
        EXPECT(record_type(&g->app, id, 0) == 0);
    }
    build_window(g);
    pump();
    EXPECT(g->window && visible_rows(g) == 1 && saved_status(g, "pending"));
    EXPECT(!strcmp(gtk_widget_get_name(g->tree), "video-list"));
    EXPECT(!gtk_widget_get_sensitive(g->watched));

    /* Unicode search, filtering and empty-state feedback use widget signals. */
    gtk_entry_set_text(GTK_ENTRY(g->search), "AÇORES");
    EXPECT(settle(g) && visible_rows(g) == 1);
    gtk_entry_set_text(GTK_ENTRY(g->search), "no matching video");
    EXPECT(settle(g) && visible_rows(g) == 0 && gtk_widget_get_visible(g->empty));
    gtk_entry_set_text(GTK_ENTRY(g->search), "");
    EXPECT(settle(g) && visible_rows(g) == 1);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->hide_shorts), FALSE);
    EXPECT(visible_rows(g) == 3 && !hide_shorts(&g->app));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->hide_shorts), TRUE);
    EXPECT(visible_rows(g) == 1 && hide_shorts(&g->app));

    /* These button clicks launch the same worker and callback path as the UI. */
    select_first(g);
    EXPECT(gtk_widget_get_sensitive(g->watched));
    gtk_button_clicked(GTK_BUTTON(g->watched));
    EXPECT(g->mutation_job != NULL);
    EXPECT(settle(g) && saved_status(g, "watched") && visible_rows(g) == 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(g->view_selector), VIEW_WATCHED);
    EXPECT(visible_rows(g) == 1);
    gtk_button_clicked(GTK_BUTTON(g->undo));
    EXPECT(g->mutation_job != NULL);
    EXPECT(settle(g) && saved_status(g, "pending") && visible_rows(g) == 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(g->view_selector), VIEW_INBOX);
    EXPECT(visible_rows(g) == 1);

    /* Progress belongs to the selected video even after a refresh. The same
     * Cancel downloads button must still stop the real worker and its child. */
    select_first(g);
    gtk_button_clicked(GTK_BUTTON(g->download));
    EXPECT(g->transfer_job && download_cell_reaches(g, "Downloading 42.5%"));
    reload_rows(g);
    EXPECT(download_cell_reaches(g, "Downloading 42.5%") &&
           gtk_widget_get_sensitive(g->cancel_download));
    gtk_button_clicked(GTK_BUTTON(g->cancel_download));
    EXPECT(settle(g) && download_cell_reaches(g, "Cancelled — retry available"));
    EXPECT(saved_status(g, "pending"));

    /* A failed worker explains the error without opening a second panel. */
    const char *invalid_link[] = {"_open-url", "invalid", NULL};
    EXPECT(start_job(g, JOB_OTHER, invalid_link, "Opening browser", FALSE));
    EXPECT(settle(g) &&
           strstr(gtk_label_get_text(GTK_LABEL(g->status)), "Only HTTPS YouTube links"));

    /* Browse a channel and page/search only the loaded archive; no fetch. */
    gtk_combo_box_set_active(GTK_COMBO_BOX(g->view_selector), VIEW_CHANNELS);
    EXPECT(visible_rows(g) == 1);
    select_first(g);
    gtk_button_clicked(GTK_BUTTON(g->play));
    EXPECT(g->view == VIEW_ARCHIVE && visible_rows(g) == 50);
    EXPECT(gtk_widget_get_sensitive(g->next));
    gtk_button_clicked(GTK_BUTTON(g->next));
    EXPECT(g->page == 1 && visible_rows(g) == 3);
    gtk_entry_set_text(GTK_ENTRY(g->search), "target 52");
    EXPECT(settle(g) && g->page == 0 && visible_rows(g) == 1);
    EXPECT(!gui_jobs_running(g->jobs) && saved_status(g, "pending"));

    /* A second interface cannot take ownership while the GUI is open. */
    int second = lock_file(&g->app, "interface.lock");
    EXPECT(second < 0);
    g->app.error[0] = 0;
    g->next_type_check = G_MAXINT64; /* This case never starts an automatic fetch. */
    poll_changes(g);
    pump();
    EXPECT(saved_status(g, "pending"));
    gtk_window_close(GTK_WINDOW(g->window));
    EXPECT(settle(g));
    pump();
    EXPECT(g->closing && !g->window && !gui_jobs_running(g->jobs));
    EXPECT(saved_status(g, "pending"));
    return 0;
#undef EXPECT
}

int main(int argc, char **argv)
{
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (!strcmp(name, "yt-dlp")) {
        puts("YT_INBOX_PROGRESS: 42.5%");
        fflush(stdout);
        alarm(10);
        for (;;)
            pause();
    }
    if (!strcmp(name, "ffmpeg"))
        return 2; /* a cancelled transfer must not start a merge */
    int worker_status = 0;
    if (gui_jobs_dispatch_worker(argc, argv, &worker_status))
        return worker_status;
    setlocale(LC_ALL, "C.UTF-8");
    setlocale(LC_NUMERIC, "C");
    if (!gtk_init_check(&argc, &argv)) {
        fputs("GTK test requires a display; run xvfb-run -a build/test-gui.\n", stderr);
        return 77;
    }
    alarm(35);
    char root[] = "/tmp/yt-inbox-gtk-test-XXXXXX";
    if (!mkdtemp(root) || setenv("YT_INBOX_HOME", root, 1) || !install_fake_media(root))
        return 2;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return 2;
    Gui g = {.interface_fd = -1};
    int rc = app_open(&g.app);
    if (!rc) {
        g.interface_fd = lock_file(&g.app, "interface.lock");
        if (g.interface_fd < 0)
            rc = 1;
        else {
            g.jobs = gui_jobs_new(&g.app, g.interface_fd);
            rc = g.jobs ? exercise(&g) : 1;
        }
    }
    if (g.jobs) {
        close_window(&g);
        if (!settle(&g))
            rc = 1;
        if (!gui_jobs_running(g.jobs))
            gui_jobs_free(g.jobs);
    }
    if (g.poll_source)
        g_source_remove(g.poll_source);
    if (g.search_source)
        g_source_remove(g.search_source);
    g_queue_clear_full(&g.download_queue, g_free);
    json_object_put(g.rows);
    g_free(g.channel_id);
    g_free(g.transfer_id);
    if (g.model)
        g_object_unref(g.model);
    if (g.interface_fd >= 0)
        close(g.interface_fd);
    app_close(&g.app);
    /* Reopen after closing the window: persistence must survive UI teardown. */
    App check;
    if (app_open(&check))
        rc = 1;
    else {
        Json *rows = db_rows(&check, "SELECT status FROM videos WHERE id=%Q", TEST_VID);
        if (!rows || strcmp(jstr(jfirst(rows), "status"), "pending"))
            rc = 1;
        json_object_put(rows);
    }
    app_close(&check);
    curl_global_cleanup();
    nftw(root, remove_fixture, 32, FTW_DEPTH | FTW_PHYS);
    puts(rc ? "GTK behaviour test FAILED."
            : "GTK behaviour test passed: filter, watched, undo, download progress, cancellation, "
              "errors, archive and persistence.");
    return rc ? 1 : 0;
}
