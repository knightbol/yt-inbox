/* GTK desktop interface. SQLite supplies the lists; child processes own slow
 * work. The UI never marks a video watched as a side effect of playback. */
#include "inbox.h"
#include "gui_jobs.h"
#include <curl/curl.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { VIEW_INBOX, VIEW_WATCHED, VIEW_SKIPPED, VIEW_DOWNLOADS, VIEW_CHANNELS, VIEW_ARCHIVE };
enum { COL_DATE, COL_CHANNEL, COL_TITLE, COL_STATUS, COL_DOWNLOAD, COL_ID, N_COLUMNS };
typedef enum { JOB_NETWORK, JOB_MUTATION, JOB_TRANSFER, JOB_PLAYER, JOB_OTHER } JobKind;
typedef struct Gui Gui;
typedef struct {
    Gui *gui;
    GuiJob *job;
    JobKind kind;
    char *label;
    char *id;
    gboolean automatic;
} JobContext;

struct Gui {
    App app;
    int interface_fd;
    GtkApplication *application;
    GuiJobs *jobs;
    GtkWidget *window, *view_selector, *channel_selector, *search, *tree;
    GtkWidget *summary, *warning, *sync_notice, *type_notice, *status, *empty;
    GtkWidget *archive_box, *archive_note, *page_label, *previous, *next;
    GtkWidget *play, *browser, *watched, *skipped, *restore, *undo;
    GtkWidget *download, *cancel_download, *remove_download, *selected_link, *copy_link;
    GtkWidget *check, *sync, *classify, *older, *refresh_archive, *hide_shorts;
    GtkWidget *activity, *activity_box;
    GtkListStore *model;
    Json *rows;
    char *channel_id;
    int view, page, data_version, exit_status;
    guint poll_source, search_source;
    gint64 next_type_check;
    unsigned player_count;
    gboolean updating, closing, check_after_types, network_is_types;
    GuiJob *network_job, *mutation_job, *transfer_job;
    char *transfer_id;
    GQueue download_queue;
    GQueue completed_panels;
    GStatBuf settings_stat;
};

static const char *view_names[] = {"pending",   "watched",  "skipped",
                                   "downloads", "channels", "browse"};
static const char *view_labels[] = {"Inbox",     "Watched",  "Skipped",
                                    "Downloads", "Channels", "Channel archive"};
static void reload_rows(Gui *g);
static void update_actions(Gui *g);
static void start_next_download(Gui *g);
static void start_check(Gui *g);
static void start_types(Gui *g, gboolean automatic);

static GtkWidget *text_label(const char *text)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    return label;
}

static void set_status_text(Gui *g, const char *text)
{
    gtk_label_set_text(GTK_LABEL(g->status), text ? text : "");
}

static void message(Gui *g, GtkMessageType type, const char *title, const char *text)
{
    GtkWidget *dialog = gtk_message_dialog_new(g->window ? GTK_WINDOW(g->window) : NULL,
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               type, GTK_BUTTONS_CLOSE, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", text ? text : "");
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

static gboolean confirm(Gui *g, const char *title, const char *text, const char *action)
{
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(g->window),
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", text);
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL, action,
                           GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
    gboolean accepted = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(dialog);
    return accepted;
}

/* IDs, rather than row positions, survive a background update or a new sort. */
static GPtrArray *selected_ids(Gui *g)
{
    GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree));
    GList *paths = gtk_tree_selection_get_selected_rows(selection, NULL);
    for (GList *item = paths; item; item = item->next) {
        GtkTreeIter iter;
        if (gtk_tree_model_get_iter(GTK_TREE_MODEL(g->model), &iter, item->data)) {
            char *id = NULL;
            gtk_tree_model_get(GTK_TREE_MODEL(g->model), &iter, COL_ID, &id, -1);
            if (id)
                g_ptr_array_add(ids, id);
        }
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return ids;
}

static gboolean array_has(GPtrArray *items, const char *id)
{
    for (guint i = 0; i < items->len; i++)
        if (!strcmp(g_ptr_array_index(items, i), id))
            return TRUE;
    return FALSE;
}

static char *date_text(double timestamp, gboolean with_time)
{
    if (!isfinite(timestamp) || timestamp <= 0 || timestamp > 253402300799.0)
        return g_strdup("—");
    GDateTime *date = g_date_time_new_from_unix_local((gint64)timestamp);
    if (!date)
        return g_strdup("—");
    char *text = g_date_time_format(date, with_time ? "%Y-%m-%d %H:%M" : "%Y-%m-%d");
    g_date_time_unref(date);
    return text;
}

static const char *state_label(const char *state)
{
    if (!strcmp(state, "pending"))
        return "In inbox";
    if (!strcmp(state, "watched"))
        return "Watched";
    if (!strcmp(state, "skipped"))
        return "Skipped";
    if (!strcmp(state, "baseline"))
        return "Not in inbox";
    if (!strcmp(state, "complete"))
        return "Available offline";
    if (!strcmp(state, "downloading"))
        return "Downloading";
    if (!strcmp(state, "queued"))
        return "Queued";
    if (!strcmp(state, "failed"))
        return "Failed — retry available";
    if (!strcmp(state, "cancelled"))
        return "Cancelled — retry available";
    return state;
}

static gboolean queued_download(Gui *g, const char *id)
{
    if (g->transfer_id && !strcmp(g->transfer_id, id))
        return TRUE;
    for (GList *item = g->download_queue.head; item; item = item->next)
        if (!strcmp(item->data, id))
            return TRUE;
    return FALSE;
}

static int pending_types(Gui *g, gboolean ready_only)
{
    Json *rows =
        db_rows(&g->app,
                "SELECT count(DISTINCT s.id) count FROM (SELECT id,channel_id FROM videos UNION "
                "SELECT id,channel_id FROM catalogue) s JOIN channels c ON c.id=s.channel_id "
                "LEFT JOIN video_types t ON t.id=s.id WHERE (c.active=1 OR s.id IN(SELECT id FROM "
                "downloads)) "
                "AND t.is_short IS NULL AND (%d=0 OR COALESCE(t.retry_after,0)<=%lld)",
                ready_only, (long long)time(NULL));
    int count = rows ? json_object_get_int(jget(jfirst(rows), "count")) : 0;
    json_object_put(rows);
    return count;
}

static void refresh_summary(Gui *g)
{
    Json *counts = db_rows(&g->app, "SELECT count(*) count FROM channels WHERE active=1");
    int channels = json_object_get_int(jget(jfirst(counts), "count"));
    json_object_put(counts);
    char *last = meta_get(&g->app, "last_success");
    char *date = date_text(last ? g_ascii_strtod(last, NULL) : 0, TRUE);
    char *summary =
        g_strdup_printf("%d followed %s · Last complete check: %s", channels,
                        channels == 1 ? "channel" : "channels", last && *last ? date : "never");
    gtk_label_set_text(GTK_LABEL(g->summary), summary);
    g_free(summary);
    g_free(date);
    free(last);
    char *errors = meta_get(&g->app, "last_errors");
    gtk_label_set_text(GTK_LABEL(g->warning), errors ? errors : "");
    gtk_widget_set_visible(g->warning, errors && *errors);
    free(errors);
    char *sync_error = meta_get(&g->app, "sync_error");
    char *sync_stamp = meta_get(&g->app, "sync_last_success");
    if (sync_configured(&g->app)) {
        date = date_text(sync_stamp ? g_ascii_strtod(sync_stamp, NULL) : 0, TRUE);
        char *notice =
            g_strdup_printf("Sync: %s%s%s", sync_stamp && *sync_stamp ? date : "not yet completed",
                            sync_error && *sync_error ? " · " : "", sync_error ? sync_error : "");
        gtk_label_set_text(GTK_LABEL(g->sync_notice), notice);
        g_free(notice);
        g_free(date);
        gtk_widget_show(g->sync_notice);
    } else
        gtk_widget_hide(g->sync_notice);
    free(sync_error);
    free(sync_stamp);
    int unknown = hide_shorts(&g->app) ? pending_types(g, FALSE) : 0;
    char *note =
        unknown ? g_strdup_printf(
                      "%d videos await a type check and stay hidden while Hide Shorts is enabled.",
                      unknown)
                : g_strdup(hide_shorts(&g->app)
                               ? "Shorts are hidden. Watched status is always manual."
                               : "Showing all video types. Watched status is always manual.");
    gtk_label_set_text(GTK_LABEL(g->type_notice), note);
    g_free(note);
    g->updating = TRUE;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->hide_shorts), hide_shorts(&g->app));
    g->updating = FALSE;
}

static void refresh_channels(Gui *g)
{
    Json *channels = list_rows(&g->app, "channels", NULL);
    if (!channels)
        return;
    g->updating = TRUE;
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(g->channel_selector));
    gboolean found = FALSE;
    for (size_t i = 0; i < json_object_array_length(channels); i++) {
        Json *channel = json_object_array_get_idx(channels, i);
        const char *id = jstr(channel, "id");
        char *name = clean_text(jstr(channel, "name"));
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g->channel_selector), id, name);
        free(name);
        if (g->channel_id && !strcmp(g->channel_id, id))
            found = TRUE;
    }
    if (!found) {
        g_free(g->channel_id);
        g->channel_id =
            json_object_array_length(channels) ? g_strdup(jstr(jfirst(channels), "id")) : NULL;
    }
    if (g->channel_id)
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(g->channel_selector), g->channel_id);
    g->updating = FALSE;
    json_object_put(channels);
}

static void refresh_archive_note(Gui *g)
{
    if (g->view != VIEW_ARCHIVE || !g->channel_id)
        return;
    Json *rows =
        db_rows(&g->app, "SELECT * FROM catalogue_state WHERE channel_id=%Q", g->channel_id);
    Json *state = jfirst(rows);
    const char *note =
        !state ? "Only recently checked uploads are loaded. Load older videos to start the archive."
        : json_object_get_boolean(jget(state, "exhausted"))
            ? "All available archive pages are loaded. Search covers loaded videos."
            : "Search covers loaded videos. Load older videos to fetch the next 100 slots.";
    gtk_label_set_text(GTK_LABEL(g->archive_note), note);
    gtk_widget_set_sensitive(g->older,
                             !g->network_job &&
                                 (!state || !json_object_get_boolean(jget(state, "exhausted"))));
    json_object_put(rows);
}

static void render_page(Gui *g, GPtrArray *selection)
{
    size_t total = json_object_array_length(g->rows);
    int pages = total ? (int)((total + 49) / 50) : 1;
    g->page = CLAMP(g->page, 0, pages - 1);
    g->updating = TRUE;
    gtk_list_store_clear(g->model);
    GtkTreeSelection *selected = gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree));
    for (size_t i = (size_t)g->page * 50; i < total && i < (size_t)(g->page + 1) * 50; i++) {
        Json *r = json_object_array_get_idx(g->rows, i);
        gboolean channel = g->view == VIEW_CHANNELS;
        char *date =
            date_text(json_object_get_double(jget(r, channel ? "last_check" : "published")), FALSE);
        char *name = clean_text(jstr(r, channel ? "name" : "channel"));
        char *title = clean_text(jstr(r, channel ? "error" : "title"));
        const char *id = jstr(r, "id");
        const char *download =
            queued_download(g, id)
                ? (g->transfer_id && !strcmp(g->transfer_id, id) ? "Downloading" : "Queued")
                : state_label(jstr(r, "download_state"));
        GtkTreeIter iter;
        gtk_list_store_append(g->model, &iter);
        gtk_list_store_set(g->model, &iter, COL_DATE, date, COL_CHANNEL, name, COL_TITLE, title,
                           COL_STATUS, channel ? "" : state_label(jstr(r, "status")), COL_DOWNLOAD,
                           channel ? "" : download, COL_ID, id, -1);
        if (selection && array_has(selection, id))
            gtk_tree_selection_select_iter(selected, &iter);
        g_free(date);
        free(name);
        free(title);
    }
    g->updating = FALSE;
    GtkTreeViewColumn *title = gtk_tree_view_get_column(GTK_TREE_VIEW(g->tree), COL_TITLE);
    gtk_tree_view_column_set_title(title, g->view == VIEW_CHANNELS ? "Last check error" : "Title");
    gtk_tree_view_column_set_title(gtk_tree_view_get_column(GTK_TREE_VIEW(g->tree), COL_DATE),
                                   g->view == VIEW_CHANNELS ? "Last check" : "Published");
    gtk_tree_view_column_set_visible(gtk_tree_view_get_column(GTK_TREE_VIEW(g->tree), COL_STATUS),
                                     g->view != VIEW_CHANNELS);
    gtk_tree_view_column_set_visible(gtk_tree_view_get_column(GTK_TREE_VIEW(g->tree), COL_DOWNLOAD),
                                     g->view != VIEW_CHANNELS);
    char *label = g_strdup_printf("Page %d of %d · %zu %s", g->page + 1, pages, total,
                                  total == 1 ? "entry" : "entries");
    gtk_label_set_text(GTK_LABEL(g->page_label), label);
    g_free(label);
    gtk_widget_set_sensitive(g->previous, g->page > 0);
    gtk_widget_set_sensitive(g->next, g->page + 1 < pages);
    const char *empty =
        *gtk_entry_get_text(GTK_ENTRY(g->search)) ? "No loaded videos match this search."
        : g->view == VIEW_CHANNELS ? "No followed channels. Open Edit channels, then Check now."
        : g->view == VIEW_INBOX
            ? "Your inbox is empty. Check for uploads or review the Shorts filter."
        : g->view == VIEW_ARCHIVE
            ? "No visible uploads loaded. Load older videos or check video types."
        : g->view == VIEW_DOWNLOADS ? "No offline downloads. Select a video and choose Download."
                                    : "No videos in this list.";
    gtk_label_set_text(GTK_LABEL(g->empty), empty);
    gtk_widget_set_visible(g->empty, total == 0);
    gtk_widget_set_visible(g->archive_box, g->view == VIEW_ARCHIVE);
    update_actions(g);
    refresh_archive_note(g);
}

static void reload_rows(Gui *g)
{
    if (g->closing || !g->tree)
        return;
    GPtrArray *selection = selected_ids(g);
    if (settings_load(&g->app)) {
        set_status_text(g, g->app.error);
        g_ptr_array_unref(selection);
        return;
    }
    refresh_channels(g);
    Json *all = g->view == VIEW_ARCHIVE && !g->channel_id
                    ? json_object_new_array()
                    : list_rows(&g->app, view_names[g->view],
                                g->view == VIEW_ARCHIVE ? g->channel_id : NULL);
    if (!all) {
        set_status_text(g, g->app.error);
        g_ptr_array_unref(selection);
        return;
    }
    Json *matches = json_object_new_array();
    char *query = g_utf8_casefold(gtk_entry_get_text(GTK_ENTRY(g->search)), -1);
    g_strstrip(query);
    for (size_t i = 0; i < json_object_array_length(all); i++) {
        Json *r = json_object_array_get_idx(all, i);
        char *text =
            g_strdup_printf("%s %s %s", jstr(r, "title"), jstr(r, "channel"), jstr(r, "name"));
        char *folded = g_utf8_casefold(text, -1);
        if (!*query || strstr(folded, query))
            json_object_array_add(matches, json_object_get(r));
        g_free(text);
        g_free(folded);
    }
    g_free(query);
    json_object_put(all);
    json_object_put(g->rows);
    g->rows = matches;
    render_page(g, selection);
    refresh_summary(g);
    g_ptr_array_unref(selection);
}

static void update_actions(Gui *g)
{
    if (g->updating || !g->tree)
        return;
    GPtrArray *ids = selected_ids(g);
    gboolean videos = ids->len && g->view != VIEW_CHANNELS;
    gboolean channels = ids->len == 1 && g->view == VIEW_CHANNELS;
    gboolean mutable = !g->mutation_job && !g->closing;
    char *url =
        ids->len == 1
            ? g_strdup_printf("https://www.youtube.com/%s%s",
                              channels ? "channel/" : "watch?v=", (char *)g_ptr_array_index(ids, 0))
            : g_strdup("");
    gtk_entry_set_text(GTK_ENTRY(g->selected_link), url);
    gtk_widget_set_sensitive(g->copy_link, ids->len == 1);
    g_free(url);
    gtk_button_set_label(GTK_BUTTON(g->play), channels ? "Browse channel" : "Play");
    gtk_widget_set_sensitive(g->play, (channels || ids->len == 1) && !g->closing);
    gtk_widget_set_sensitive(g->browser, ids->len == 1 && !g->closing);
    gtk_widget_set_sensitive(g->watched, videos && mutable);
    gtk_widget_set_sensitive(g->skipped, videos && mutable);
    gtk_widget_set_sensitive(g->restore, videos && mutable);
    gtk_widget_set_sensitive(g->undo, mutable);
    gtk_widget_set_sensitive(g->download, videos && !g->closing);
    gtk_widget_set_sensitive(g->cancel_download,
                             g->transfer_job || !g_queue_is_empty(&g->download_queue));
    gboolean removable = FALSE;
    for (guint i = 0; videos && i < ids->len; i++) {
        const char *id = g_ptr_array_index(ids, i);
        if (queued_download(g, id))
            continue;
        Json *rows = db_rows(&g->app, "SELECT 1 FROM downloads WHERE id=%Q", id);
        removable |= rows && json_object_array_length(rows);
        json_object_put(rows);
    }
    gtk_widget_set_sensitive(g->remove_download, removable && mutable && !g->transfer_job);
    gtk_widget_set_sensitive(g->check, (!g->network_job || g->network_is_types) && !g->closing);
    gtk_widget_set_sensitive(g->sync, !g->network_job && !g->closing);
    gtk_widget_set_sensitive(g->classify, !g->network_job && hide_shorts(&g->app) && !g->closing);
    gtk_widget_set_sensitive(g->older, !g->network_job && g->channel_id && !g->closing);
    gtk_widget_set_sensitive(g->refresh_archive, !g->network_job && g->channel_id && !g->closing);
    g_ptr_array_unref(ids);
}

static void finished_job(GuiJob *job, int exit_status, gboolean cancelled, const char *diagnostic,
                         gpointer data)
{
    JobContext *context = data;
    Gui *g = context->gui;
    GtkWidget *panel = gui_job_widget(job);
    if (context->kind == JOB_NETWORK) {
        g->network_job = NULL;
        g->network_is_types = FALSE;
        g->next_type_check = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    } else if (context->kind == JOB_MUTATION)
        g->mutation_job = NULL;
    else if (context->kind == JOB_TRANSFER) {
        g->transfer_job = NULL;
        g_clear_pointer(&g->transfer_id, g_free);
    } else if (context->kind == JOB_PLAYER && g->player_count)
        g->player_count--;
    if (!g->closing) {
        char *text =
            cancelled ? g_strdup_printf("%s cancelled. Completed work is retained.", context->label)
            : exit_status
                ? g_strdup_printf("%s failed. %s", context->label,
                                  diagnostic && *diagnostic ? diagnostic
                                                            : "Open Activity for details.")
            : context->kind == JOB_PLAYER
                ? g_strdup("Playback closed. Watched status is unchanged.")
                : g_strdup_printf("%s completed.", context->label);
        if (!context->automatic || exit_status == 0)
            set_status_text(g, text);
        g_free(text);
        if (exit_status && !cancelled && !context->automatic)
            gtk_expander_set_expanded(GTK_EXPANDER(g->activity), TRUE);
        reload_rows(g);
    }
    /* Keep a short, inspectable history without retaining unbounded GTK logs. */
    if (panel) {
        g_queue_push_tail(&g->completed_panels, panel);
        while (g_queue_get_length(&g->completed_panels) > 5)
            gtk_widget_destroy(g_queue_pop_head(&g->completed_panels));
    }
    gui_job_unref(job);
    g_free(context->label);
    g_free(context->id);
    g_free(context);
    if (!g->closing) {
        if (g->check_after_types && !g->network_job) {
            g->check_after_types = FALSE;
            start_check(g);
        }
        start_next_download(g);
        update_actions(g);
    }
}

static GuiJob *start_job(Gui *g, JobKind kind, const char *const argv[], const char *label,
                         gboolean automatic)
{
    if (g->closing || (kind == JOB_NETWORK && g->network_job) ||
        (kind == JOB_MUTATION && g->mutation_job))
        return NULL;
    JobContext *context = g_new0(JobContext, 1);
    context->gui = g;
    context->kind = kind;
    context->label = g_strdup(label);
    context->automatic = automatic;
    GError *error = NULL;
    GuiJob *job =
        gui_jobs_start(g->jobs, GTK_WINDOW(g->window), argv, label, finished_job, context, &error);
    if (!job) {
        set_status_text(g, error ? error->message : "Could not start operation.");
        g_clear_error(&error);
        g_free(context->label);
        g_free(context);
        return NULL;
    }
    context->job = job;
    gtk_box_pack_start(GTK_BOX(g->activity_box), gui_job_widget(job), FALSE, FALSE, 0);
    gtk_widget_show_all(gui_job_widget(job));
    if (!automatic)
        gtk_expander_set_expanded(GTK_EXPANDER(g->activity), TRUE);
    if (kind == JOB_NETWORK) {
        g->network_job = job;
        g->network_is_types = !strcmp(argv[0], "types");
    } else if (kind == JOB_MUTATION)
        g->mutation_job = job;
    else if (kind == JOB_TRANSFER)
        g->transfer_job = job;
    else if (kind == JOB_PLAYER)
        g->player_count++;
    if (!automatic) {
        char *text = g_strdup_printf("%s…", label);
        set_status_text(g, text);
        g_free(text);
    }
    update_actions(g);
    return job;
}

static void start_check(Gui *g)
{
    if (g->network_job) {
        if (g->network_is_types) {
            g->check_after_types = TRUE;
            gui_job_cancel(g->network_job);
            set_status_text(g, "Stopping video-type checks, then checking uploads…");
        }
        return;
    }
    const char *argv[] = {"check", "--no-notify", NULL};
    start_job(g, JOB_NETWORK, argv, "Checking uploads", FALSE);
}

static void start_types(Gui *g, gboolean automatic)
{
    if (g->network_job || !hide_shorts(&g->app))
        return;
    const char *argv[] = {"types", NULL};
    start_job(g, JOB_NETWORK, argv, "Checking video types", automatic);
}

static void open_channel(Gui *g, const char *id)
{
    g_free(g->channel_id);
    g->channel_id = g_strdup(id);
    g->page = 0;
    g->updating = TRUE;
    gtk_entry_set_text(GTK_ENTRY(g->search), "");
    gtk_combo_box_set_active(GTK_COMBO_BOX(g->view_selector), VIEW_ARCHIVE);
    g->updating = FALSE;
    g->view = VIEW_ARCHIVE;
    gtk_entry_set_placeholder_text(GTK_ENTRY(g->search), "Search loaded archive titles");
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree)),
                                GTK_SELECTION_MULTIPLE);
    reload_rows(g);
}

static void play_selected(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    GPtrArray *ids = selected_ids(g);
    if (ids->len == 1) {
        const char *id = g_ptr_array_index(ids, 0);
        if (g->view == VIEW_CHANNELS)
            open_channel(g, id);
        else {
            int height = 1080, refresh = 0;
            GdkWindow *window = gtk_widget_get_window(g->window);
            GdkMonitor *monitor =
                window ? gdk_display_get_monitor_at_window(gdk_window_get_display(window), window)
                       : NULL;
            if (monitor) {
                GdkRectangle geometry;
                gdk_monitor_get_geometry(monitor, &geometry);
                int scale = gdk_monitor_get_scale_factor(monitor);
                if (geometry.height > 0 && scale > 0 && geometry.height <= 16384 / scale)
                    height = geometry.height * scale;
                refresh = gdk_monitor_get_refresh_rate(monitor);
            }
            char height_text[16], refresh_text[16];
            snprintf(height_text, sizeof height_text, "%d", height);
            snprintf(refresh_text, sizeof refresh_text, "%d", refresh > 0 ? refresh : 0);
            const char *argv[] = {"_play-window", id, height_text, refresh_text, NULL};
            start_job(g, JOB_PLAYER, argv, "Playing video (offline first)", FALSE);
        }
    }
    g_ptr_array_unref(ids);
}

static void browser_selected(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    GPtrArray *ids = selected_ids(g);
    if (ids->len == 1) {
        char *url = g_strdup_printf(
            "https://www.youtube.com/%s%s",
            g->view == VIEW_CHANNELS ? "channel/" : "watch?v=", (char *)g_ptr_array_index(ids, 0));
        const char *argv[] = {"_open-url", url, NULL};
        start_job(g, JOB_OTHER, argv, "Opening browser", FALSE);
        g_free(url);
    }
    g_ptr_array_unref(ids);
}

static void copy_selected_link(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    const char *url = gtk_entry_get_text(GTK_ENTRY(g->selected_link));
    if (!*url)
        return;
    GtkClipboard *clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(clipboard, url, -1);
    gtk_clipboard_set_can_store(clipboard, NULL, 0);
    set_status_text(g, "Link copied.");
}

static void change_status(GtkWidget *button, gpointer data)
{
    Gui *g = data;
    if (g->view == VIEW_CHANNELS || g->mutation_job)
        return;
    GPtrArray *ids = selected_ids(g);
    if (ids->len) {
        const char *command = button == g->watched   ? "watched"
                              : button == g->skipped ? "skip"
                                                     : "restore";
        const char **argv = g_new0(const char *, ids->len + 2);
        argv[0] = command;
        for (guint i = 0; i < ids->len; i++)
            argv[i + 1] = g_ptr_array_index(ids, i);
        start_job(g, JOB_MUTATION, argv, "Updating selected videos", FALSE);
        g_free(argv);
    }
    g_ptr_array_unref(ids);
}

static void undo_clicked(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    const char *argv[] = {"undo", NULL};
    start_job(g, JOB_MUTATION, argv, "Undoing last status change", FALSE);
}

static void start_next_download(Gui *g)
{
    if (g->closing || g->transfer_job || g_queue_is_empty(&g->download_queue))
        return;
    g->transfer_id = g_queue_pop_head(&g->download_queue);
    const char *argv[] = {"download", g->transfer_id, NULL};
    if (!start_job(g, JOB_TRANSFER, argv, "Downloading video", FALSE)) {
        g_clear_pointer(&g->transfer_id, g_free);
        g_queue_clear_full(&g->download_queue, g_free);
    }
    reload_rows(g);
}

static void download_selected(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    if (g->view == VIEW_CHANNELS)
        return;
    GPtrArray *ids = selected_ids(g);
    for (guint i = 0; i < ids->len; i++) {
        const char *id = g_ptr_array_index(ids, i);
        if (!queued_download(g, id))
            g_queue_push_tail(&g->download_queue, g_strdup(id));
    }
    g_ptr_array_unref(ids);
    start_next_download(g);
    reload_rows(g);
}

static void cancel_downloads(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    g_queue_clear_full(&g->download_queue, g_free);
    if (g->transfer_job)
        gui_job_cancel(g->transfer_job);
    set_status_text(g, "Cancelling downloads. Partial files are retained for retry.");
    update_actions(g);
}

static void remove_selected(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    if (g->view == VIEW_CHANNELS || g->mutation_job || g->transfer_job)
        return;
    GPtrArray *ids = selected_ids(g);
    if (ids->len) {
        char *prompt = g_strdup_printf(
            "Remove offline files for %u selected %s? Watch history stays unchanged.", ids->len,
            ids->len == 1 ? "video" : "videos");
        if (confirm(g, "Remove downloaded files?", prompt, "Remove files")) {
            const char **argv = g_new0(const char *, ids->len + 2);
            argv[0] = "remove-download";
            for (guint i = 0; i < ids->len; i++)
                argv[i + 1] = g_ptr_array_index(ids, i);
            start_job(g, JOB_MUTATION, argv, "Removing downloaded files", FALSE);
            g_free(argv);
        }
        g_free(prompt);
    }
    g_ptr_array_unref(ids);
}

static void open_download_folder(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    const char *argv[] = {"_open-folder", NULL};
    start_job(g, JOB_OTHER, argv, "Opening downloads folder", FALSE);
}

static void check_clicked(GtkWidget *button, gpointer data)
{
    (void)button;
    start_check(data);
}
static void types_clicked(GtkWidget *button, gpointer data)
{
    (void)button;
    start_types(data, FALSE);
}

static void sync_clicked(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    if (!sync_configured(&g->app)) {
        message(
            g, GTK_MESSAGE_INFO, "Set up private GitHub sync",
            "Create a separate private GitHub repository, then run in a terminal:\n\n"
            "yt-inbox-c sync setup OWNER/REPO\n\n"
            "The token is entered at a hidden prompt. Return here and choose Sync after setup.");
        return;
    }
    const char *argv[] = {"sync", NULL};
    start_job(g, JOB_NETWORK, argv, "Syncing", FALSE);
}

static void load_archive(GtkWidget *button, gpointer data)
{
    Gui *g = data;
    if (!g->channel_id || g->network_job)
        return;
    const char *argv[] = {"browse", g->channel_id,
                          button == g->refresh_archive ? "--refresh" : "--older", NULL};
    start_job(g, JOB_NETWORK, argv,
              button == g->refresh_archive ? "Refreshing channel archive" : "Loading older uploads",
              FALSE);
}

/* Optimistic comparison prevents an open editor from overwriting a sync that
 * changed subscriptions while the user was typing. */
static void edit_channels_dialog(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    char *path = g_build_filename(g->app.config, "channels.txt", NULL);
    char *original = read_file(&g->app, path, MAX_DATA);
    if (!original) {
        message(g, GTK_MESSAGE_ERROR, "Could not read channels", g->app.error);
        g_free(path);
        return;
    }
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Edit channels", GTK_WINDOW(g->window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 650, 460);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 10);
    gtk_box_pack_start(
        GTK_BOX(box),
        text_label(
            "One YouTube channel URL or @handle per line. Lines starting with # are comments."),
        FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL), *editor = gtk_text_view_new();
    gtk_widget_set_name(editor, "channels-editor");
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(editor), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(editor), GTK_WRAP_WORD_CHAR);
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(editor));
    gtk_text_buffer_set_text(buffer, original, -1);
    gtk_container_add(GTK_CONTAINER(scroll), editor);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box),
                       text_label("The first complete check adds each channel's latest video. New "
                                  "uploads are tracked after that."),
                       FALSE, FALSE, 0);
    GtkWidget *error = text_label("");
    gtk_box_pack_start(GTK_BOX(box), error, FALSE, FALSE, 0);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GtkTextIter begin, end;
        gtk_text_buffer_get_bounds(buffer, &begin, &end);
        char *text = gtk_text_buffer_get_text(buffer, &begin, &end, FALSE);
        Json *urls = parse_channels(&g->app, text);
        if (!urls) {
            gtk_label_set_text(GTK_LABEL(error), g->app.error);
            g_free(text);
            continue;
        }
        json_object_put(urls);
        int lock = lock_file(&g->app, "channels.lock");
        if (lock < 0) {
            gtk_label_set_text(GTK_LABEL(error), g->app.error);
            g_free(text);
            continue;
        }
        char *current = read_file(&g->app, path, MAX_DATA);
        int rc = -1;
        if (current && !strcmp(current, original))
            rc = atomic_write(&g->app, path, text, strlen(text), 0600);
        else if (current)
            fail(&g->app, "Channels changed while this editor was open. Cancel and reopen to "
                          "include those changes.");
        free(current);
        close(lock);
        g_free(text);
        if (rc) {
            gtk_label_set_text(GTK_LABEL(error), g->app.error);
            continue;
        }
        set_status_text(g,
                        "Channels saved. Check now resolves new channels and updates the inbox.");
        sync_kick(&g->app);
        break;
    }
    gtk_widget_destroy(dialog);
    free(original);
    g_free(path);
    reload_rows(g);
}

static GtkWidget *combo(const char *const ids[], const char *const labels[], const char *active)
{
    GtkWidget *widget = gtk_combo_box_text_new();
    for (int i = 0; ids[i]; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(widget), ids[i], labels[i]);
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(widget), active))
        gtk_combo_box_set_active(GTK_COMBO_BOX(widget), 0);
    return widget;
}

static void grid_row(GtkWidget *grid, int row, const char *label, GtkWidget *control)
{
    GtkWidget *caption = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(caption), 0);
    gtk_grid_attach(GTK_GRID(grid), caption, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), control, 1, row, 1, 1);
    gtk_widget_set_hexpand(control, TRUE);
}

static void edit_settings(GtkWidget *button, gpointer data)
{
    (void)button;
    Gui *g = data;
    if (settings_load(&g->app)) {
        message(g, GTK_MESSAGE_ERROR, "Invalid settings", g->app.error);
        return;
    }
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Settings", GTK_WINDOW(g->window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog)), *grid = gtk_grid_new();
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 20);
    gtk_box_pack_start(GTK_BOX(box), grid, TRUE, TRUE, 0);
    GtkWidget *daily = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *hour = gtk_spin_button_new_with_range(0, 23, 1),
              *minute = gtk_spin_button_new_with_range(0, 59, 1);
    int h = 19, m = 0;
    sscanf(jstr(g->app.settings, "daily_time"), "%d:%d", &h, &m);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(hour), h);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(minute), m);
    gtk_box_pack_start(GTK_BOX(daily), hour, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(daily), gtk_label_new(":"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(daily), minute, FALSE, FALSE, 0);
    grid_row(grid, 0, "Daily check (local time)", daily);
    const char *players[] = {"mpv", "browser", NULL},
               *player_labels[] = {"mpv — this video only", "Default web browser", NULL};
    GtkWidget *player = combo(players, player_labels, jstr(g->app.settings, "player"));
    gtk_widget_set_name(player, "settings-player");
    grid_row(grid, 1, "Default player", player);
    const char *modes[] = {"auto", "low", "balanced", "high", "custom", NULL};
    const char *mode_labels[] = {"Auto — adapt to this computer",
                                 "Low — lighter playback",
                                 "Balanced",
                                 "High quality",
                                 "Use my mpv configuration",
                                 NULL};
    GtkWidget *mode = combo(modes, mode_labels, playback_mode(&g->app));
    gtk_widget_set_name(mode, "settings-playback-mode");
    grid_row(grid, 2, "mpv playback", mode);
    const char *heights[] = {"480", "720", "1080", NULL},
               *height_labels[] = {"Up to 480p", "Up to 720p", "Up to 1080p", NULL};
    char height[16];
    snprintf(height, sizeof height, "%d",
             jget(g->app.settings, "download_height")
                 ? json_object_get_int(jget(g->app.settings, "download_height"))
                 : 720);
    GtkWidget *quality = combo(heights, height_labels, height);
    gtk_widget_set_name(quality, "settings-download-quality");
    grid_row(grid, 3, "Offline download quality", quality);
    GtkWidget *shorts = gtk_check_button_new_with_label("Hide Shorts and unclassified videos");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(shorts), hide_shorts(&g->app));
    grid_row(grid, 4, "Video filtering", shorts);
    GtkWidget *note =
        text_label("Your mpv window settings, key bindings and scripts still load.\n"
                   "Watching, downloading or closing a video never changes its watched status.");
    gtk_grid_attach(GTK_GRID(grid), note, 0, 5, 2, 1);
    GtkWidget *error = text_label("");
    gtk_grid_attach(GTK_GRID(grid), error, 0, 6, 2, 1);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        /* Re-read before merging so unrelated settings are never discarded. */
        if (settings_load(&g->app)) {
            gtk_label_set_text(GTK_LABEL(error), g->app.error);
            continue;
        }
        char clock[8];
        snprintf(clock, sizeof clock, "%02d:%02d",
                 gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(hour)),
                 gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(minute)));
        gboolean schedule_changed = strcmp(clock, jstr(g->app.settings, "daily_time")) != 0;
        Json *old = g->app.settings;
        g->app.settings = jclone(old);
        jsetstr(g->app.settings, "daily_time", clock);
        jsetstr(g->app.settings, "player", gtk_combo_box_get_active_id(GTK_COMBO_BOX(player)));
        jsetstr(g->app.settings, "playback_mode", gtk_combo_box_get_active_id(GTK_COMBO_BOX(mode)));
        json_object_object_add(
            g->app.settings, "download_height",
            json_object_new_int(atoi(gtk_combo_box_get_active_id(GTK_COMBO_BOX(quality)))));
        json_object_object_add(
            g->app.settings, "hide_shorts",
            json_object_new_boolean(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(shorts))));
        if (settings_save(&g->app)) {
            json_object_put(g->app.settings);
            g->app.settings = old;
            gtk_label_set_text(GTK_LABEL(error), g->app.error);
            continue;
        }
        json_object_put(old);
        if (schedule_changed) {
            const char *argv[] = {"_schedule", clock, NULL};
            start_job(g, JOB_OTHER, argv, "Applying daily check schedule", FALSE);
        } else
            set_status_text(g, "Settings saved.");
        if (!hide_shorts(&g->app) && g->network_is_types && g->network_job)
            gui_job_cancel(g->network_job);
        break;
    }
    gtk_widget_destroy(dialog);
    reload_rows(g);
}

static void toggle_shorts(GtkToggleButton *button, gpointer data)
{
    Gui *g = data;
    if (g->updating)
        return;
    gboolean enabled = gtk_toggle_button_get_active(button);
    if (settings_load(&g->app)) {
        set_status_text(g, g->app.error);
        reload_rows(g);
        return;
    }
    json_object_object_add(g->app.settings, "hide_shorts", json_object_new_boolean(enabled));
    if (settings_save(&g->app))
        set_status_text(g, g->app.error);
    else
        set_status_text(g, enabled ? "Shorts and unclassified videos are hidden."
                                   : "Showing all video types.");
    if (!enabled && g->network_is_types && g->network_job)
        gui_job_cancel(g->network_job);
    g->page = 0;
    reload_rows(g);
}

static void view_changed(GtkComboBox *box, gpointer data)
{
    Gui *g = data;
    if (g->updating)
        return;
    int view = gtk_combo_box_get_active(box);
    if (view < 0 || view > VIEW_ARCHIVE)
        return;
    g->view = view;
    g->page = 0;
    g->updating = TRUE;
    gtk_entry_set_text(GTK_ENTRY(g->search), "");
    g->updating = FALSE;
    gtk_entry_set_placeholder_text(GTK_ENTRY(g->search), view == VIEW_CHANNELS ? "Filter channels"
                                                         : view == VIEW_ARCHIVE
                                                             ? "Search loaded archive titles"
                                                             : "Filter by title or channel");
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree)),
                                view == VIEW_CHANNELS ? GTK_SELECTION_SINGLE
                                                      : GTK_SELECTION_MULTIPLE);
    reload_rows(g);
}

static void channel_changed(GtkComboBox *box, gpointer data)
{
    Gui *g = data;
    if (g->updating)
        return;
    g_free(g->channel_id);
    g->channel_id = g_strdup(gtk_combo_box_get_active_id(box));
    g->page = 0;
    reload_rows(g);
}

static gboolean search_debounced(gpointer data)
{
    Gui *g = data;
    g->search_source = 0;
    g->page = 0;
    reload_rows(g);
    return G_SOURCE_REMOVE;
}

static void search_changed(GtkEditable *entry, gpointer data)
{
    (void)entry;
    Gui *g = data;
    if (g->updating)
        return;
    if (g->search_source)
        g_source_remove(g->search_source);
    g->search_source = g_timeout_add(180, search_debounced, g);
}

static void turn_page(GtkWidget *button, gpointer data)
{
    Gui *g = data;
    g->page += button == g->previous ? -1 : 1;
    render_page(g, NULL);
}

static void selection_changed(GtkTreeSelection *selection, gpointer data)
{
    (void)selection;
    update_actions(data);
}

static void row_activated(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column,
                          gpointer data)
{
    (void)column;
    Gui *g = data;
    GtkTreeSelection *selection = gtk_tree_view_get_selection(tree);
    gtk_tree_selection_unselect_all(selection);
    gtk_tree_selection_select_path(selection, path);
    play_selected(NULL, g);
}

static gboolean key_pressed(GtkWidget *window, GdkEventKey *event, gpointer data)
{
    (void)window;
    Gui *g = data;
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(g->window));
    if (GTK_IS_ENTRY(focus) || GTK_IS_TEXT_VIEW(focus))
        return FALSE;
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_r) {
        start_check(g);
        return TRUE;
    }
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_z) {
        undo_clicked(NULL, g);
        return TRUE;
    }
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_w) {
        change_status(g->watched, g);
        return TRUE;
    }
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_k) {
        change_status(g->skipped, g);
        return TRUE;
    }
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_f) {
        gtk_widget_grab_focus(g->search);
        return TRUE;
    }
    return FALSE;
}

static gboolean poll_changes(gpointer data)
{
    Gui *g = data;
    if (g->closing)
        return G_SOURCE_CONTINUE;
    Json *rows = db_rows(&g->app, "PRAGMA data_version");
    int version = rows ? json_object_get_int(jget(jfirst(rows), "data_version")) : g->data_version;
    json_object_put(rows);
    char *path = g_build_filename(g->app.config, "settings.json", NULL);
    GStatBuf file_stat = {0};
    gboolean changed =
        g_stat(path, &file_stat) == 0 && (file_stat.st_mtime != g->settings_stat.st_mtime ||
                                          file_stat.st_ino != g->settings_stat.st_ino ||
                                          file_stat.st_size != g->settings_stat.st_size);
    g_free(path);
    if (version != g->data_version || changed) {
        g->data_version = version;
        g->settings_stat = file_stat;
        reload_rows(g);
    }
    if (!g->network_job && !g->transfer_job && !g->player_count && hide_shorts(&g->app) &&
        g_get_monotonic_time() >= g->next_type_check && pending_types(g, TRUE)) {
        g->next_type_check = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
        start_types(g, TRUE);
    }
    return G_SOURCE_CONTINUE;
}

static void stopped_jobs(gpointer data)
{
    Gui *g = data;
    if (g->window)
        gtk_widget_destroy(g->window);
    if (g->application)
        g_application_quit(G_APPLICATION(g->application));
    else if (gtk_main_level())
        gtk_main_quit();
}

static void close_window(Gui *g)
{
    if (g->closing)
        return;
    g->closing = TRUE;
    g_queue_clear_full(&g->download_queue, g_free);
    if (g->window) {
        set_status_text(g, "Stopping active tasks before closing…");
        gtk_widget_set_sensitive(g->window, FALSE);
    }
    gui_jobs_shutdown(g->jobs, stopped_jobs, g);
}

static gboolean delete_window(GtkWidget *window, GdkEvent *event, gpointer data)
{
    (void)window;
    (void)event;
    Gui *g = data;
    if (g->closing)
        return TRUE;
    if (gui_jobs_running(g->jobs) &&
        !confirm(g, "Stop active tasks and close?",
                 "Playing videos will close. Completed changes and partial downloads are retained.",
                 "Stop and close"))
        return TRUE;
    close_window(g);
    return TRUE;
}

static void window_destroyed(GtkWidget *window, gpointer data)
{
    (void)window;
    Gui *g = data;
    g->window = NULL;
}

static GtkWidget *button_new(const char *label, const char *name, GCallback callback, Gui *g)
{
    GtkWidget *button = gtk_button_new_with_label(label);
    gtk_widget_set_name(button, name);
    g_signal_connect(button, "clicked", callback, g);
    return button;
}

static void flow_add(GtkWidget *flow, GtkWidget *child)
{
    gtk_widget_set_halign(child, GTK_ALIGN_FILL);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), child, -1);
}

static void build_window(Gui *g)
{
    g->window = g->application ? gtk_application_window_new(g->application)
                               : gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(g->window), "YouTube Inbox");
    gtk_window_set_default_size(GTK_WINDOW(g->window), 1100, 660);
    gtk_widget_set_size_request(g->window, 760, 540);
    gtk_window_set_icon_name(GTK_WINDOW(g->window), "video-x-generic");
    g_signal_connect(g->window, "delete-event", G_CALLBACK(delete_window), g);
    g_signal_connect(g->window, "destroy", G_CALLBACK(window_destroyed), g);
    g_signal_connect(g->window, "key-press-event", G_CALLBACK(key_pressed), g);
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "YouTube Inbox");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(g->window), header);
    g->check = button_new("Check now", "check-button", G_CALLBACK(check_clicked), g);
    g->sync = button_new("Sync", "sync-button", G_CALLBACK(sync_clicked), g);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), g->check);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), g->sync);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), button_new("Settings", "settings-button",
                                                               G_CALLBACK(edit_settings), g));
    gtk_header_bar_pack_end(
        GTK_HEADER_BAR(header),
        button_new("Edit channels", "edit-channels-button", G_CALLBACK(edit_channels_dialog), g));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_container_add(GTK_CONTAINER(g->window), box);
    g->summary = text_label("");
    gtk_box_pack_start(GTK_BOX(box), g->summary, FALSE, FALSE, 0);
    g->warning = text_label("");
    gtk_label_set_lines(GTK_LABEL(g->warning), 3);
    gtk_label_set_ellipsize(GTK_LABEL(g->warning), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(g->warning), "error");
    gtk_box_pack_start(GTK_BOX(box), g->warning, FALSE, FALSE, 0);
    g->sync_notice = text_label("");
    gtk_box_pack_start(GTK_BOX(box), g->sync_notice, FALSE, FALSE, 0);
    GtkWidget *filters = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    g->view_selector = gtk_combo_box_text_new();
    gtk_widget_set_name(g->view_selector, "view-selector");
    for (int i = 0; i <= VIEW_ARCHIVE; i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(g->view_selector), view_labels[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(g->view_selector), VIEW_INBOX);
    g_signal_connect(g->view_selector, "changed", G_CALLBACK(view_changed), g);
    gtk_box_pack_start(GTK_BOX(filters), g->view_selector, FALSE, FALSE, 0);
    g->search = gtk_search_entry_new();
    gtk_widget_set_name(g->search, "search-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(g->search), "Filter by title or channel");
    g_signal_connect(g->search, "changed", G_CALLBACK(search_changed), g);
    gtk_box_pack_start(GTK_BOX(filters), g->search, TRUE, TRUE, 0);
    g->hide_shorts = gtk_check_button_new_with_label("Hide Shorts");
    gtk_widget_set_name(g->hide_shorts, "hide-shorts-toggle");
    g_signal_connect(g->hide_shorts, "toggled", G_CALLBACK(toggle_shorts), g);
    gtk_box_pack_start(GTK_BOX(filters), g->hide_shorts, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), filters, FALSE, FALSE, 0);
    g->archive_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *archive_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    g->channel_selector = gtk_combo_box_text_new();
    gtk_widget_set_name(g->channel_selector, "channel-selector");
    g_signal_connect(g->channel_selector, "changed", G_CALLBACK(channel_changed), g);
    gtk_box_pack_start(GTK_BOX(archive_bar), g->channel_selector, TRUE, TRUE, 0);
    g->older = button_new("Load older videos", "older-button", G_CALLBACK(load_archive), g);
    g->refresh_archive =
        button_new("Refresh archive", "refresh-archive-button", G_CALLBACK(load_archive), g);
    gtk_box_pack_start(GTK_BOX(archive_bar), g->older, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(archive_bar), g->refresh_archive, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(g->archive_box), archive_bar, FALSE, FALSE, 0);
    g->archive_note = text_label("");
    gtk_box_pack_start(GTK_BOX(g->archive_box), g->archive_note, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), g->archive_box, FALSE, FALSE, 0);
    g->model = gtk_list_store_new(N_COLUMNS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    g->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g->model));
    gtk_widget_set_name(g->tree, "video-list");
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(g->tree), TRUE);
    gtk_tree_view_set_enable_search(GTK_TREE_VIEW(g->tree), FALSE);
    gtk_tree_view_set_tooltip_column(GTK_TREE_VIEW(g->tree), COL_TITLE);
    const char *titles[] = {"Published", "Channel", "Title", "Status", "Offline"};
    const int widths[] = {102, 150, 330, 105, 145};
    for (int i = 0; i < COL_ID; i++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_END, "ypad", 7, NULL);
        GtkTreeViewColumn *column =
            gtk_tree_view_column_new_with_attributes(titles[i], renderer, "text", i, NULL);
        gtk_tree_view_column_set_resizable(column, TRUE);
        gtk_tree_view_column_set_sizing(column, GTK_TREE_VIEW_COLUMN_FIXED);
        gtk_tree_view_column_set_fixed_width(column, widths[i]);
        gtk_tree_view_column_set_expand(column, i == COL_TITLE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g->tree), column);
    }
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(g->tree));
    gtk_tree_selection_set_mode(selection, GTK_SELECTION_MULTIPLE);
    g_signal_connect(selection, "changed", G_CALLBACK(selection_changed), g);
    g_signal_connect(g->tree, "row-activated", G_CALLBACK(row_activated), g);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(scroll), g->tree);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    g->empty = text_label("");
    gtk_box_pack_start(GTK_BOX(box), g->empty, FALSE, FALSE, 0);
    GtkWidget *pages = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    g->previous = button_new("Previous", "previous-page-button", G_CALLBACK(turn_page), g);
    g->next = button_new("Next", "next-page-button", G_CALLBACK(turn_page), g);
    g->page_label = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(pages), g->previous, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pages), g->page_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pages), g->next, FALSE, FALSE, 0);
    g->classify = button_new("Check video types", "classify-button", G_CALLBACK(types_clicked), g);
    gtk_box_pack_end(GTK_BOX(pages), g->classify, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), pages, FALSE, FALSE, 0);
    g->type_notice = text_label("");
    gtk_box_pack_start(GTK_BOX(box), g->type_notice, FALSE, FALSE, 0);
    GtkWidget *link_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    g->selected_link = gtk_entry_new();
    gtk_widget_set_name(g->selected_link, "selected-link");
    gtk_editable_set_editable(GTK_EDITABLE(g->selected_link), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(g->selected_link),
                                   "Select a video or channel to view its link");
    gtk_box_pack_start(GTK_BOX(link_row), g->selected_link, TRUE, TRUE, 0);
    g->copy_link = button_new("Copy link", "copy-link-button", G_CALLBACK(copy_selected_link), g);
    gtk_box_pack_start(GTK_BOX(link_row), g->copy_link, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), link_row, FALSE, FALSE, 0);
    GtkWidget *actions = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(actions), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(actions), 3);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(actions), 8);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(actions), 4);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(actions), 4);
    g->play = button_new("Play", "play-button", G_CALLBACK(play_selected), g);
    g->browser = button_new("Open in browser", "browser-button", G_CALLBACK(browser_selected), g);
    g->watched = button_new("Mark watched", "watched-button", G_CALLBACK(change_status), g);
    g->skipped = button_new("Skip", "skipped-button", G_CALLBACK(change_status), g);
    g->restore = button_new("Restore to inbox", "restore-button", G_CALLBACK(change_status), g);
    g->undo = button_new("Undo", "undo-button", G_CALLBACK(undo_clicked), g);
    gtk_widget_set_tooltip_text(g->watched, "Mark selected videos watched (Ctrl+W)");
    gtk_widget_set_tooltip_text(g->undo, "Undo the last status change (Ctrl+Z)");
    g->download = button_new("Download", "download-button", G_CALLBACK(download_selected), g);
    g->cancel_download =
        button_new("Cancel downloads", "cancel-download-button", G_CALLBACK(cancel_downloads), g);
    g->remove_download =
        button_new("Remove files", "remove-download-button", G_CALLBACK(remove_selected), g);
    GtkWidget *buttons[] = {g->play,
                            g->browser,
                            g->watched,
                            g->skipped,
                            g->restore,
                            g->undo,
                            g->download,
                            g->cancel_download,
                            g->remove_download,
                            button_new("Downloads folder", "downloads-folder-button",
                                       G_CALLBACK(open_download_folder), g)};
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++)
        flow_add(actions, buttons[i]);
    gtk_box_pack_start(GTK_BOX(box), actions, FALSE, FALSE, 0);
    g->activity = gtk_expander_new("Activity");
    GtkWidget *activity_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_size_request(activity_scroll, -1, 150);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(activity_scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    g->activity_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_add(GTK_CONTAINER(activity_scroll), g->activity_box);
    gtk_container_add(GTK_CONTAINER(g->activity), activity_scroll);
    gtk_box_pack_start(GTK_BOX(box), g->activity, FALSE, FALSE, 0);
    g->status = text_label("Select a video to play or change its status. Ctrl+F searches; Ctrl+R "
                           "checks uploads; Ctrl+Z undoes.");
    gtk_label_set_lines(GTK_LABEL(g->status), 2);
    gtk_label_set_ellipsize(GTK_LABEL(g->status), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), g->status, FALSE, FALSE, 0);
    gtk_widget_show_all(g->window);
    reload_rows(g);
    gtk_widget_grab_focus(g->tree);
}

#ifndef YTI_GUI_NO_MAIN
static void activated(GtkApplication *application, gpointer data)
{
    Gui *g = data;
    if (g->window) {
        gtk_window_present(GTK_WINDOW(g->window));
        return;
    }
    g->application = application;
    g->interface_fd = lock_file(&g->app, "interface.lock");
    if (g->interface_fd < 0) {
        g->exit_status = 1;
        message(g, GTK_MESSAGE_ERROR, "YouTube Inbox is already open", g->app.error);
        g_application_quit(G_APPLICATION(application));
        return;
    }
    g->jobs = gui_jobs_new(&g->app, g->interface_fd);
    if (!g->jobs) {
        g->exit_status = 1;
        message(g, GTK_MESSAGE_ERROR, "Could not start desktop interface",
                "The worker manager could not be initialised.");
        g_application_quit(G_APPLICATION(application));
        return;
    }
    build_window(g);
    g->poll_source = g_timeout_add_seconds(2, poll_changes, g);
    sync_kick(&g->app);
}

static gboolean terminate_gui(gpointer data)
{
    Gui *g = data;
    if (g->jobs)
        close_window(g);
    else if (g->application)
        g_application_quit(G_APPLICATION(g->application));
    return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv)
{
    int worker_status = 0;
    if (gui_jobs_dispatch_worker(argc, argv, &worker_status))
        return worker_status;
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("YouTube Inbox GTK " VERSION);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("YouTube Inbox GTK desktop interface\nRun yt-inbox-gui in a graphical desktop. It "
             "shares data and settings with yt-inbox-c.");
        return 0;
    }
    if (!gtk_init_check(&argc, &argv)) {
        fputs("The desktop interface needs an X11 or Wayland display. Use yt-inbox-c tui in a "
              "terminal.\n",
              stderr);
        return 1;
    }
    if (argc != 1) {
        fputs("Unknown GUI argument. Use --help.\n", stderr);
        return 1;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fputs("Cannot initialise HTTPS\n", stderr);
        return 1;
    }
    Gui g = {.interface_fd = -1};
    if (app_open(&g.app)) {
        message(&g, GTK_MESSAGE_ERROR, "Could not open YouTube Inbox", g.app.error);
        app_close(&g.app);
        curl_global_cleanup();
        return 1;
    }
    /* Background sync must invoke the CLI sibling, not open another window. */
    char *cli = g_build_filename(g.app.assets, "yt-inbox-c", NULL);
    if (g_access(cli, X_OK)) {
        message(&g, GTK_MESSAGE_ERROR, "Missing native core",
                "yt-inbox-c must be installed alongside yt-inbox-gui.");
        g_free(cli);
        app_close(&g.app);
        curl_global_cleanup();
        return 1;
    }
    g_strlcpy(g.app.executable, cli, sizeof g.app.executable);
    g_free(cli);
    sqlite3_busy_timeout(g.app.db, 100); /* UI reads must not wait behind network workers. */
    char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, g.app.config, -1);
    char *application_id = g_strdup_printf("org.ytinbox.desktop.p%.32s", hash);
    GtkApplication *application = gtk_application_new(application_id, G_APPLICATION_DEFAULT_FLAGS);
    g_free(hash);
    g_free(application_id);
    g_signal_connect(application, "activate", G_CALLBACK(activated), &g);
    guint sigint = g_unix_signal_add(SIGINT, terminate_gui, &g);
    guint sigterm = g_unix_signal_add(SIGTERM, terminate_gui, &g);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_source_remove(sigint);
    g_source_remove(sigterm);
    if (g.poll_source)
        g_source_remove(g.poll_source);
    if (g.search_source)
        g_source_remove(g.search_source);
    if (g.jobs)
        gui_jobs_free(g.jobs);
    g_queue_clear_full(&g.download_queue, g_free);
    g_queue_clear(&g.completed_panels);
    json_object_put(g.rows);
    g_clear_pointer(&g.channel_id, g_free);
    g_clear_pointer(&g.transfer_id, g_free);
    if (g.model)
        g_object_unref(g.model);
    if (g.interface_fd >= 0)
        close(g.interface_fd);
    g_object_unref(application);
    app_close(&g.app);
    curl_global_cleanup();
    return g.exit_status ? g.exit_status : status;
}
#endif
