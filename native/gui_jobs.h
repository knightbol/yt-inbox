#ifndef YT_INBOX_GUI_JOBS_H
#define YT_INBOX_GUI_JOBS_H

#include "inbox.h"
#include <gtk/gtk.h>

typedef struct GuiJobs GuiJobs;
typedef struct GuiJob GuiJob;

/* Called on the GTK main context after the helper is reaped and its output is
 * drained. diagnostic is borrowed for the callback; exit_status follows shell
 * convention (128 + signal). The caller may unref job inside this callback. */
typedef void (*GuiJobDone)(GuiJob *job, int exit_status, gboolean cancelled, const char *diagnostic,
                           gpointer user_data);

/* app remains owned by the caller. The manager snapshots its paths and keeps a
 * duplicate of interface_fd; it does not share the parent's SQLite connection.
 * All functions except the worker dispatcher run on the GTK main thread. */
GuiJobs *gui_jobs_new(App *app, int interface_fd);
GuiJob *gui_jobs_start(GuiJobs *jobs, GtkWindow *parent, const char *const argv[],
                       const char *label, GuiJobDone callback, gpointer user_data, GError **error);

/* A successful start returns one caller-owned reference. The widget is a
 * borrowed, nonmodal progress/log panel. Once added to a container it survives
 * gui_job_unref(), including after failure, until that container destroys it. */
GtkWidget *gui_job_widget(GuiJob *job);
void gui_job_cancel(GuiJob *job);
void gui_job_unref(GuiJob *job);
gboolean gui_jobs_running(GuiJobs *jobs);

/* Shutdown cancels every live job and invokes stopped only after all helpers
 * have been reaped. Keep the GTK loop running until then. No new jobs may start
 * after shutdown. free requires no running jobs and can be called in stopped. */
void gui_jobs_shutdown(GuiJobs *jobs, void (*stopped)(gpointer), gpointer user_data);
void gui_jobs_free(GuiJobs *jobs);

/* Call before gtk_init/app_open in the GTK executable's main(). TRUE means an
 * internal helper invocation was handled; return *exit_status immediately.
 * Helpers require the inherited interface lock and a live parent control pipe.
 * Normal CLI commands are accepted only from an explicit allowlist. Additional
 * commands: _open-url URL, _open-folder [PATH], _schedule HH:MM, and
 * _play-window VIDEO_ID HEIGHT REFRESH_MHZ (zero refresh means unknown). */
gboolean gui_jobs_dispatch_worker(int argc, char **argv, int *exit_status);

#endif
