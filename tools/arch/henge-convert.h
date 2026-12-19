/* The helper only starts FFmpeg in response to an explicit menu action. */
#include <signal.h>

static GtkWidget *convert_item;
static gboolean converting;

typedef struct {
    GtkWidget *dialog;
    char *name;
    GSubprocess *process;
    gboolean cancelled;
} Conversion;

static void cancel_conversion(GtkDialog *dialog, gint response, gpointer data) {
    (void)response;
    Conversion *job = data;
    if (job->cancelled) return;
    job->cancelled = TRUE;
    gtk_dialog_set_response_sensitive(dialog, GTK_RESPONSE_CANCEL, FALSE);
    g_subprocess_send_signal(job->process, SIGTERM);
}

static void converted(GObject *process, GAsyncResult *result, gpointer data) {
    Conversion *job = data;
    char *details = NULL;
    GError *error = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(process), result, NULL, &details, &error) &&
                  g_subprocess_get_successful(job->process);
    gtk_widget_destroy(job->dialog);
    converting = FALSE;
    if (ok) {
        GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                                                   GTK_BUTTONS_NONE, "Video saved to Shared");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", job->name);
        gtk_dialog_add_buttons(GTK_DIALOG(dialog), "Done", GTK_RESPONSE_CLOSE, "Show in Shared", GTK_RESPONSE_ACCEPT, NULL);
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
            launch(NULL, "/usr/bin/thunar /home/arch/Shared");
        gtk_widget_destroy(dialog);
    } else if (!job->cancelled) {
        char *brief = details && *details ? g_utf8_substring(details, 0, MIN(320, g_utf8_strlen(details, -1))) : NULL;
        error_message(brief ? brief : error ? error->message : "Henge couldn’t convert this video.");
        g_free(brief);
    }
    g_clear_error(&error);
    g_free(details);
    g_free(job->name);
    g_object_unref(job->process);
    g_free(job);
}

static void options(GtkWidget *row, const char *const *labels, GtkWidget **choices) {
    GtkWidget *group = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(group), GTK_STYLE_CLASS_LINKED);
    for (size_t i = 0; labels[i]; ++i) {
        GtkRadioButton *peer = i ? GTK_RADIO_BUTTON(choices[0]) : NULL;
        choices[i] = gtk_radio_button_new_with_label_from_widget(peer, labels[i]);
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(choices[i]), FALSE);
        gtk_box_pack_start(GTK_BOX(group), choices[i], FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(row), group, FALSE, FALSE, 0);
}

static void convert_video(GtkWidget *widget, gpointer unused) {
    (void)widget;
    (void)unused;
    if (converting || !share_mounted()) return;
    converting = TRUE;
    GtkWidget *picker = gtk_file_chooser_dialog_new("Convert Video to Shared", NULL,
        GTK_FILE_CHOOSER_ACTION_OPEN, "Cancel", GTK_RESPONSE_CANCEL, "Convert", GTK_RESPONSE_ACCEPT, NULL);
    GtkFileChooser *chooser = GTK_FILE_CHOOSER(picker);
    gtk_file_chooser_set_current_folder(chooser, "/home/arch/Shared");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Videos");
    gtk_file_filter_add_mime_type(filter, "video/*");
    gtk_file_chooser_add_filter(chooser, filter);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *codec[2], *size[3];
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("Save a new MP4 in Shared"), FALSE, FALSE, 0);
    options(row, (const char *[]){"H.264", "HEVC", NULL}, codec);
    options(row, (const char *[]){"Original size", "720p", "360p", NULL}, size);
    gtk_widget_show_all(row);
    gtk_file_chooser_set_extra_widget(chooser, row);
    int response = gtk_dialog_run(GTK_DIALOG(picker));
    char *input = response == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_filename(chooser) : NULL;
    gboolean hevc = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(codec[1]));
    int resolution = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(size[1])) ? 1 :
                     gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(size[2])) ? 2 : 0;
    gtk_widget_destroy(picker);
    if (!input || !share_mounted()) {
        g_free(input);
        converting = FALSE;
        return;
    }

    GDateTime *now = g_date_time_new_now_local();
    char *when = g_date_time_format(now, "%Y-%m-%d-%H%M%S-%f");
    g_date_time_unref(now);
    char *name = g_strdup_printf("Henge-%s-%s.mp4", hevc ? "HEVC" : "H264", when);
    g_free(when);
    char *out = g_build_filename("/home/arch/Shared", name, NULL);
    const char *args[9] = {"/usr/local/bin/henge-video"};
    size_t i = 1;
    if (hevc) args[i++] = "--hevc";
    if (resolution) {
        args[i++] = "--height";
        args[i++] = resolution == 1 ? "720" : "360";
    }
    args[i++] = "--";
    args[i++] = input;
    args[i++] = out;
    GError *error = NULL;
    GSubprocess *child = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    g_free(out);
    g_free(input);
    if (!child) {
        converting = FALSE;
        error_message(error->message);
        g_error_free(error);
        g_free(name);
        return;
    }
    Conversion *job = g_new0(Conversion, 1);
    job->process = child;
    job->name = name;
    job->dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_CANCEL,
                                         "Converting to %s…", hevc ? "HEVC" : "H.264");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(job->dialog), "Keep Henge open until the video is saved to Shared.");
    g_signal_connect(job->dialog, "response", G_CALLBACK(cancel_conversion), job);
    g_signal_connect(job->dialog, "delete-event", G_CALLBACK(gtk_true), NULL);
    gtk_widget_show(job->dialog);
    g_subprocess_communicate_utf8_async(child, NULL, NULL, converted, job);
}
