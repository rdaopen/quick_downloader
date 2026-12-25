#include "sg_dashboard.h"
#include "sg_row.h"
#include "sg_notification.h"
#include "swiftget/sg_history.h"
#include "swiftget/sg_platform_file.h"
#include <gio/gio.h>
#include <string.h>

#define PAGE_SIZE 500U
#define REFRESH_MS 100U

typedef enum {
    FILTER_ALL, FILTER_ACTIVE, FILTER_QUEUED, FILTER_PAUSED,
    FILTER_COMPLETED, FILTER_FAILED, FILTER_CANCELLED, FILTER_COUNT
} Filter;

static const gchar *filter_names[FILTER_COUNT] = {
    "All downloads", "Downloading", "Queued", "Paused", "Completed", "Failed", "Cancelled"
};

typedef enum { ACTION_ADD, ACTION_PAUSE, ACTION_RESUME, ACTION_CANCEL,
               ACTION_RETRY, ACTION_REMOVE, ACTION_COUNT } Action;

struct SgDashboard {
    SgDatabase *database;
    SgManager *manager;
    gchar *database_path;
    GtkWindow *window;
    GListStore *store;
    GtkCustomFilter *filter;
    GtkFilterListModel *filtered;
    GtkSingleSelection *selection;
    GHashTable *by_id;    /* owned keys and row references */
    GHashTable *pending;  /* latest copied manager event per ID */
    GtkWidget *buttons[ACTION_COUNT];
    GtkWidget *filter_labels[FILTER_COUNT];
    GtkWidget *notice;
    GtkWidget *summary;
    GtkWidget *older;
    GtkWidget *empty;
    GtkStack *content;
    Filter current_filter;
    guint timer;
    gint64 before_id;
    gboolean closed;
    gboolean history_loaded;
    gboolean history_more;
    gboolean fault_shown;
};

typedef struct {
    GtkWidget *name, *detail, *progress, *status, *speed;
    SgRow *row;
    gulong handler;
} RowWidgets;

static void refresh(SgDashboard *d);
static void load_more(SgDashboard *d);
static void open_add(SgDashboard *d, SgRow *prefill);
static void request_remove(SgDashboard *d, gint64 id);

static void
margin(GtkWidget *w, gint value)
{
    gtk_widget_set_margin_start(w, value);
    gtk_widget_set_margin_end(w, value);
    gtk_widget_set_margin_top(w, value);
    gtk_widget_set_margin_bottom(w, value);
}

static GtkWidget *
label(const gchar *text, gboolean expand, gint width)
{
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(w, expand);
    if (width > 0) gtk_widget_set_size_request(w, width, -1);
    return w;
}

static void
notice(SgDashboard *d, const gchar *message)
{
    gchar *valid = g_utf8_make_valid(message != NULL ? message : "", -1);
    gtk_label_set_text(GTK_LABEL(d->notice), valid);
    gtk_widget_set_visible(d->notice, *valid != '\0');
    g_free(valid);
}

static void
show_error(SgDashboard *d, GError *error)
{
    notice(d, error != NULL ? error->message : "The operation could not be completed.");
    g_clear_error(&error);
}

static gint64 *
id_key(gint64 id)
{
    gint64 *key = g_new(gint64, 1);
    *key = id;
    return key;
}

static Filter
category(SgRow *row)
{
    const SgManagerItem *i = sg_row_item(row);
    if (!sg_row_managed(row) && !sg_manager_is_terminal(i->status))
        return FILTER_FAILED; /* interrupted legacy history */
    switch (i->status) {
    case SG_DOWNLOAD_PREPARING:
    case SG_DOWNLOAD_DOWNLOADING:
    case SG_DOWNLOAD_PAUSING: return FILTER_ACTIVE;
    case SG_DOWNLOAD_QUEUED: return FILTER_QUEUED;
    case SG_DOWNLOAD_PAUSED: return FILTER_PAUSED;
    case SG_DOWNLOAD_COMPLETED: return FILTER_COMPLETED;
    case SG_DOWNLOAD_CANCELLED: return FILTER_CANCELLED;
    default: return FILTER_FAILED;
    }
}

static gboolean
filter_match(gpointer item, gpointer user_data)
{
    SgDashboard *d = user_data;
    return d->current_filter == FILTER_ALL || d->current_filter == category(SG_ROW(item));
}

static void
insert_row(SgDashboard *d, SgRow *r, gboolean at_start)
{
    gint64 id = sg_row_item(r)->id;
    if (g_hash_table_contains(d->by_id, &id)) return;
    g_hash_table_insert(d->by_id, id_key(id), g_object_ref(r));
    if (at_start) g_list_store_insert(d->store, 0, r);
    else g_list_store_append(d->store, r);
}

static void
delete_row(SgDashboard *d, gint64 id)
{
    SgRow *r = g_hash_table_lookup(d->by_id, &id);
    guint position;
    if (r != NULL && g_list_store_find(d->store, r, &position))
        g_list_store_remove(d->store, position);
    g_hash_table_remove(d->pending, &id);
    g_hash_table_remove(d->by_id, &id);
    refresh(d);
}

static void
render_row(SgRow *r, gpointer user_data)
{
    RowWidgets *w = user_data;
    const SgManagerItem *i = sg_row_item(r);
    gtk_label_set_text(GTK_LABEL(w->name), sg_row_filename(r));
    gchar *done = g_format_size(i->downloaded_bytes);
    gchar *total = i->total_bytes >= 0 ? g_format_size((guint64) i->total_bytes) : g_strdup("Unknown size");
    gchar *detail = i->segments_total > 0 ?
        g_strdup_printf("%s / %s  ·  %u/%u segments", done, total,
                        i->segments_completed, i->segments_total) :
        g_strdup_printf("%s / %s", done, total);
    gtk_label_set_text(GTK_LABEL(w->detail), detail);
    g_free(detail);
    g_free(done);
    g_free(total);

    gdouble fraction = sg_row_fraction(r);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w->progress), fraction);
    if (i->total_bytes < 0 && i->status != SG_DOWNLOAD_COMPLETED) {
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(w->progress), "Unknown size");
        if (i->status == SG_DOWNLOAD_DOWNLOADING && sg_row_managed(r))
            gtk_progress_bar_pulse(GTK_PROGRESS_BAR(w->progress));
    } else {
        gchar *percent = g_strdup_printf("%.0f%%", fraction * 100.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(w->progress), percent);
        g_free(percent);
    }

    gtk_label_set_text(GTK_LABEL(w->status), sg_row_status_text(r));
    gtk_widget_remove_css_class(w->status, "error");
    gtk_widget_remove_css_class(w->status, "success");
    if (category(r) == FILTER_FAILED) gtk_widget_add_css_class(w->status, "error");
    if (category(r) == FILTER_COMPLETED) gtk_widget_add_css_class(w->status, "success");
    gchar *speed = i->speed_bytes_sec != 0 ? g_format_size(i->speed_bytes_sec) : NULL;
    gchar *speed_label = speed != NULL ? g_strdup_printf("%s/s", speed) : g_strdup("—");
    gtk_label_set_text(GTK_LABEL(w->speed), speed_label);
    g_free(speed_label);
    g_free(speed);

    gchar *path = i->destination != NULL ? g_filename_display_name(i->destination) : g_strdup("");
    gchar *message = g_utf8_make_valid(i->message != NULL ? i->message : "", -1);
    gchar *tooltip = g_strdup_printf("%s\n%s", path, message);
    gtk_widget_set_tooltip_text(w->name, tooltip);
    gtk_widget_set_tooltip_text(w->status, message);
    g_free(path);
    g_free(message);
    g_free(tooltip);
}

static void
unbind_row(RowWidgets *w)
{
    if (w->row != NULL) {
        if (w->handler != 0) g_signal_handler_disconnect(w->row, w->handler);
        g_clear_object(&w->row);
    }
    w->handler = 0;
}

static void
row_widgets_free(gpointer data)
{
    RowWidgets *w = data;
    unbind_row(w);
    g_free(w);
}

static void
factory_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void) factory; (void) data;
    RowWidgets *w = g_new0(RowWidgets, 1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    margin(box, 8);
    GtkWidget *name_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_hexpand(name_box, TRUE);
    w->name = label("", TRUE, 120);
    gtk_widget_add_css_class(w->name, "heading");
    w->detail = label("", TRUE, 120);
    gtk_widget_add_css_class(w->detail, "dim-label");
    gtk_box_append(GTK_BOX(name_box), w->name);
    gtk_box_append(GTK_BOX(name_box), w->detail);
    gtk_box_append(GTK_BOX(box), name_box);
    w->progress = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(w->progress), TRUE);
    gtk_widget_set_size_request(w->progress, 160, -1);
    gtk_widget_set_valign(w->progress, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(box), w->progress);
    w->status = label("", FALSE, 112);
    w->speed = label("", FALSE, 90);
    gtk_box_append(GTK_BOX(box), w->status);
    gtk_box_append(GTK_BOX(box), w->speed);
    gtk_list_item_set_child(item, box);
    g_object_set_data_full(G_OBJECT(item), "row-widgets", w, row_widgets_free);
}

static void
factory_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void) factory; (void) data;
    RowWidgets *w = g_object_get_data(G_OBJECT(item), "row-widgets");
    unbind_row(w);
    w->row = g_object_ref(SG_ROW(gtk_list_item_get_item(item)));
    w->handler = g_signal_connect(w->row, "changed", G_CALLBACK(render_row), w);
    render_row(w->row, w);
}

static void
factory_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void) factory; (void) data;
    RowWidgets *w = g_object_get_data(G_OBJECT(item), "row-widgets");
    if (w != NULL) unbind_row(w);
}

/* The manager's callback supplies borrowed strings and forbids reentrant
 * mutation. Copy them now, update GTK later, coalesced by ID. */
static void
manager_event(const SgManagerItem *item, gpointer data)
{
    SgDashboard *d = data;
    if (d->closed) return;
    SgRow *copy = sg_row_new(item, TRUE, NULL);
    g_hash_table_replace(d->pending, id_key(item->id), copy);
}

static void
update_actions(SgDashboard *d)
{
    if (d->closed) return;
    SgRow *r = gtk_single_selection_get_selected_item(d->selection);
    gboolean healthy = sg_manager_fault(d->manager) == NULL;
    gboolean managed = r != NULL && sg_row_managed(r);
    gint s = r != NULL ? sg_row_item(r)->status : -1;
    gboolean cancelling = r != NULL && g_strcmp0(sg_row_status_text(r), "Cancelling") == 0;
    gtk_widget_set_sensitive(d->buttons[ACTION_ADD], healthy);
    gtk_widget_set_sensitive(d->buttons[ACTION_PAUSE], healthy && managed && !cancelling &&
        (s == SG_DOWNLOAD_QUEUED || s == SG_DOWNLOAD_DOWNLOADING));
    gtk_widget_set_sensitive(d->buttons[ACTION_RESUME], healthy && managed && s == SG_DOWNLOAD_PAUSED);
    gtk_widget_set_sensitive(d->buttons[ACTION_CANCEL], managed && !cancelling &&
        !sg_manager_is_terminal(s));
    gboolean retry_history = r != NULL && !managed && (s == SG_DOWNLOAD_FAILED ||
        !sg_manager_is_terminal(s)) && sg_row_item(r)->destination != NULL &&
        sg_row_item(r)->url != NULL;
    gtk_widget_set_sensitive(d->buttons[ACTION_RETRY], healthy &&
        ((managed && s == SG_DOWNLOAD_FAILED) || retry_history));
    gtk_widget_set_sensitive(d->buttons[ACTION_REMOVE], healthy && r != NULL &&
        sg_manager_is_terminal(s));
}

static void
refresh(SgDashboard *d)
{
    if (d->closed) return;
    guint counts[FILTER_COUNT] = {0};
    guint64 speed = 0;
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, d->by_id);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        SgRow *r = value;
        counts[FILTER_ALL]++;
        counts[category(r)]++;
        if (sg_row_managed(r) && category(r) == FILTER_ACTIVE) {
            guint64 n = sg_row_item(r)->speed_bytes_sec;
            speed = speed > G_MAXUINT64 - n ? G_MAXUINT64 : speed + n;
        }
    }
    for (guint i = 0; i < FILTER_COUNT; i++) {
        gchar *text = g_strdup_printf("%s  %u", filter_names[i], counts[i]);
        gtk_label_set_text(GTK_LABEL(d->filter_labels[i]), text);
        g_free(text);
    }
    gchar *rate = g_format_size(speed);
    gchar *summary = g_strdup_printf("%u active  ·  %u loaded  ·  %s/s",
                                    counts[FILTER_ACTIVE], counts[FILTER_ALL], rate);
    gtk_label_set_text(GTK_LABEL(d->summary), summary);
    g_free(rate);
    g_free(summary);

    guint visible = g_list_model_get_n_items(G_LIST_MODEL(d->filtered));
    gtk_stack_set_visible_child_name(d->content, visible > 0 ? "list" : "empty");
    if (visible == 0) {
        const gchar *text = d->current_filter == FILTER_ALL ?
            "No downloads yet. Add a URL to get started." : "No matching downloads in the loaded history.";
        if (!d->history_loaded) text = "History is not loaded. Try Load older.";
        gtk_label_set_text(GTK_LABEL(d->empty), text);
    }
    if (sg_manager_fault(d->manager) != NULL && !d->fault_shown) {
        notice(d, sg_manager_fault(d->manager));
        d->fault_shown = TRUE;
    }
    update_actions(d);
}

static gboolean
flush_events(gpointer data)
{
    SgDashboard *d = data;
    if (d->closed) return G_SOURCE_REMOVE;
    if (g_hash_table_size(d->pending) == 0) {
        if (sg_manager_fault(d->manager) != NULL && !d->fault_shown) refresh(d);
        return G_SOURCE_CONTINUE;
    }
    GHashTableIter it;
    gpointer key, value;
    gboolean refilter = FALSE;
    g_hash_table_iter_init(&it, d->pending);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        SgRow *copy = value;
        SgRow *existing = g_hash_table_lookup(d->by_id, key);
        gint old_status = existing != NULL ? sg_row_item(existing)->status : -1;
        if (existing != NULL) {
            Filter before = category(existing);
            sg_row_update(existing, sg_row_item(copy), TRUE);
            if (category(existing) != before) refilter = TRUE;
        } else {
            insert_row(d, copy, TRUE);
        }
        const SgManagerItem *updated = sg_row_item(copy);
        if (updated->status != old_status && sg_manager_is_terminal(updated->status))
            sg_notification_terminal(G_APPLICATION(gtk_window_get_application(d->window)), updated);
    }
    g_hash_table_remove_all(d->pending);
    if (refilter && d->current_filter != FILTER_ALL)
        gtk_filter_changed(GTK_FILTER(d->filter), GTK_FILTER_CHANGE_DIFFERENT);
    refresh(d);
    return G_SOURCE_CONTINUE;
}

static void
load_more(SgDashboard *d)
{
    GError *error = NULL;
    if (d->history_loaded && !d->history_more) return;
    GPtrArray *page = sg_history_page(d->database_path, d->before_id, PAGE_SIZE, &error);
    if (page == NULL) {
        show_error(d, error);
        return;
    }
    d->history_loaded = TRUE;
    d->history_more = page->len == PAGE_SIZE;
    for (guint n = 0; n < page->len; n++) {
        SgHistoryItem *h = g_ptr_array_index(page, n);
        d->before_id = h->id;
        if (g_hash_table_contains(d->by_id, &h->id)) continue;
        SgManagerItem item = { .id = h->id, .status = h->status, .url = h->url,
            .destination = h->destination, .total_bytes = h->total_bytes,
            .downloaded_bytes = h->downloaded_bytes, .message = "Saved download history" };
        SgRow *row = sg_row_new(&item, FALSE, h->filename);
        insert_row(d, row, FALSE);
        g_object_unref(row);
    }
    g_ptr_array_unref(page);
    gtk_widget_set_visible(d->older, d->history_more);
    notice(d, NULL);
    refresh(d);
}

static void
older_clicked(GtkButton *button, gpointer data)
{
    (void) button;
    load_more(data);
}

static void
selection_changed(GObject *object, GParamSpec *pspec, gpointer data)
{
    (void) object; (void) pspec;
    update_actions(data);
}

static void
sidebar_selected(GtkListBox *list, GtkListBoxRow *row, gpointer data)
{
    (void) list;
    SgDashboard *d = data;
    if (row == NULL) return;
    gint index = gtk_list_box_row_get_index(row);
    if (index < 0 || index >= (gint) FILTER_COUNT) return;
    d->current_filter = (Filter) index;
    gtk_filter_changed(GTK_FILTER(d->filter), GTK_FILTER_CHANGE_DIFFERENT);
    refresh(d);
}

static void
action_clicked(GtkButton *button, gpointer data)
{
    SgDashboard *d = data;
    Action action = (Action) GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "action"));
    if (action == ACTION_ADD) {
        open_add(d, NULL);
        return;
    }
    SgRow *r = gtk_single_selection_get_selected_item(d->selection);
    if (r == NULL) return;
    gint64 id = sg_row_item(r)->id;
    if (action == ACTION_REMOVE) { request_remove(d, id); return; }
    if (action == ACTION_RETRY && !sg_row_managed(r)) { open_add(d, r); return; }
    GError *error = NULL;
    gboolean ok = FALSE;
    switch (action) {
    case ACTION_PAUSE: ok = sg_manager_pause(d->manager, id, &error); break;
    case ACTION_RESUME: ok = sg_manager_resume(d->manager, id, &error); break;
    case ACTION_CANCEL: ok = sg_manager_cancel(d->manager, id, &error); break;
    case ACTION_RETRY: ok = sg_manager_retry(d->manager, id, &error); break;
    default: break;
    }
    if (!ok) show_error(d, error);
    else { notice(d, NULL); (void) flush_events(d); }
}

/* Dialogs are ordinary modal GTK4 windows with explicit buttons. No nested
 * gtk_main() or synchronous dialog run; transfers keep progressing. */
typedef struct {
    SgDashboard *dashboard;
    GtkWindow *window;
    GtkWidget *url, *directory, *filename, *error;
    gboolean filename_manual;
    gboolean setting_filename;
} AddDialog;

static void
close_dialog(GtkButton *button, gpointer data)
{
    (void) button;
    gtk_window_destroy(GTK_WINDOW(data));
}

static void
filename_changed(GtkEditable *editable, gpointer data)
{
    (void) editable;
    AddDialog *a = data;
    if (!a->setting_filename) a->filename_manual = TRUE;
}

static gboolean
valid_filename(const gchar *name)
{
    return sg_file_valid_filename(name) && *name != '\0' && !g_path_is_absolute(name) &&
        strchr(name, '/') == NULL && strchr(name, '\\') == NULL &&
        g_strcmp0(name, ".") != 0 && g_strcmp0(name, "..") != 0;
}

static void
url_changed(GtkEditable *editable, gpointer data)
{
    AddDialog *a = data;
    if (a->filename_manual) return;
    GUri *uri = g_uri_parse(gtk_editable_get_text(editable), G_URI_FLAGS_NONE, NULL);
    if (uri == NULL) return;
    const gchar *path = g_uri_get_path(uri);
    gchar *base = path != NULL && *path != '\0' ? g_path_get_basename(path) : NULL;
    a->setting_filename = TRUE;
    gtk_editable_set_text(GTK_EDITABLE(a->filename),
        valid_filename(base) && g_utf8_validate(base, -1, NULL) ? base : "download.bin");
    a->setting_filename = FALSE;
    g_free(base);
    g_uri_unref(uri);
}

static void
form_error(AddDialog *a, const gchar *message)
{
    gchar *valid = g_utf8_make_valid(message, -1);
    gtk_label_set_text(GTK_LABEL(a->error), valid);
    gtk_widget_set_visible(a->error, TRUE);
    g_free(valid);
}

static void
add_submit(GtkButton *button, gpointer data)
{
    (void) button;
    AddDialog *a = data;
    gchar *url = g_strdup(gtk_editable_get_text(GTK_EDITABLE(a->url)));
    g_strstrip(url);
    const gchar *dir_text = gtk_editable_get_text(GTK_EDITABLE(a->directory));
    const gchar *name_text = gtk_editable_get_text(GTK_EDITABLE(a->filename));
    /* GTK entries are UTF-8; use platform filename encoding for GLib I/O. */
    GError *error = NULL;
    gchar *dir = g_filename_from_utf8(dir_text, -1, NULL, NULL, &error);
    gchar *name = dir != NULL ? g_filename_from_utf8(name_text, -1, NULL, NULL, &error) : NULL;
    gchar *output = NULL;
    if (error != NULL) form_error(a, error->message);
    else if (!valid_filename(name)) form_error(a, "Enter a filename without directory separators.");
    else if (!g_path_is_absolute(dir) || !g_file_test(dir, G_FILE_TEST_IS_DIR))
        form_error(a, "Choose an existing absolute destination folder.");
    else {
        output = g_build_filename(dir, name, NULL);
        if (g_file_test(output, G_FILE_TEST_EXISTS) || g_file_test(output, G_FILE_TEST_IS_SYMLINK))
            form_error(a, "Destination already exists. Choose another filename.");
        else {
            gint64 id = sg_manager_enqueue(a->dashboard->manager, url, output, &error);
            if (id > 0) {
                SgDashboard *d = a->dashboard;
                notice(d, NULL);
                (void) flush_events(d);
                gtk_window_destroy(a->window);
            } else form_error(a, error != NULL ? error->message : "Could not queue download.");
        }
    }
    g_clear_error(&error);
    g_free(output); g_free(name); g_free(dir); g_free(url);
}

static void
set_folder(GtkEditable *entry, GFile *file)
{
    if (file == NULL) return;
    gchar *path = g_file_get_path(file);
    if (path != NULL) {
        gchar *display = g_filename_to_utf8(path, -1, NULL, NULL, NULL);
        if (display != NULL) gtk_editable_set_text(entry, display);
        g_free(display);
        g_free(path);
    }
}

#if GTK_CHECK_VERSION(4, 10, 0)
static void
folder_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    GtkEditable *entry = data; /* reference, not an AddDialog pointer */
    GError *error = NULL;
    GFile *file = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, &error);
    set_folder(entry, file);
    g_clear_object(&file);
    g_clear_error(&error);
    g_object_unref(entry);
}

static void
browse_folder(GtkButton *button, gpointer data)
{
    (void) button;
    AddDialog *a = data;
    GtkFileDialog *picker = gtk_file_dialog_new();
    gtk_file_dialog_set_title(picker, "Destination folder");
    gtk_file_dialog_select_folder(picker, a->window, NULL, folder_finished, g_object_ref(a->directory));
    g_object_unref(picker);
}
#else
static void
folder_response(GtkNativeDialog *native, gint response, gpointer data)
{
    if (response == GTK_RESPONSE_ACCEPT) {
        GFile *file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(native));
        set_folder(GTK_EDITABLE(data), file);
        g_clear_object(&file);
    }
    gtk_native_dialog_destroy(native);
    g_object_unref(native);
}

static void
entry_unref(gpointer data, GClosure *closure)
{
    (void) closure;
    g_object_unref(data);
}

static void
browse_folder(GtkButton *button, gpointer data)
{
    (void) button;
    AddDialog *a = data;
    GtkFileChooserNative *picker = gtk_file_chooser_native_new("Destination folder", a->window,
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "Select", "Cancel");
    gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(picker), TRUE);
    g_signal_connect_data(picker, "response", G_CALLBACK(folder_response),
                          g_object_ref(a->directory), entry_unref, 0);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(picker));
}
#endif

static GtkWidget *
form_entry(GtkWidget *box, const gchar *title, const gchar *placeholder)
{
    GtkWidget *caption = label(title, FALSE, 0);
    gtk_box_append(GTK_BOX(box), caption);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_widget_set_hexpand(entry, TRUE);
    gtk_box_append(GTK_BOX(box), entry);
    return entry;
}

static GtkWindow *
modal(SgDashboard *d, const gchar *title, GtkWidget **box)
{
    GtkWindow *w = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(w, title);
    gtk_window_set_transient_for(w, d->window);
    gtk_window_set_modal(w, TRUE);
    gtk_window_set_destroy_with_parent(w, TRUE);
    gtk_window_set_default_size(w, 520, -1);
    *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    margin(*box, 18);
    gtk_window_set_child(w, *box);
    return w;
}

static void
open_add(SgDashboard *d, SgRow *prefill)
{
    AddDialog *a = g_new0(AddDialog, 1);
    a->dashboard = d;
    GtkWidget *box;
    a->window = modal(d, prefill != NULL ? "Retry download" : "Add download", &box);
    g_object_set_data_full(G_OBJECT(a->window), "add-dialog", a, g_free);
    a->url = form_entry(box, "URL", "https://example.org/file.zip");
    GtkWidget *dir_label = label("Save folder", FALSE, 0);
    gtk_box_append(GTK_BOX(box), dir_label);
    GtkWidget *folder = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    a->directory = gtk_entry_new();
    gtk_widget_set_hexpand(a->directory, TRUE);
    GtkWidget *browse = gtk_button_new_with_label("Browse…");
    gtk_box_append(GTK_BOX(folder), a->directory);
    gtk_box_append(GTK_BOX(folder), browse);
    gtk_box_append(GTK_BOX(box), folder);
    a->filename = form_entry(box, "File name", "download.bin");
    a->error = gtk_label_new(NULL);
    gtk_label_set_wrap(GTK_LABEL(a->error), TRUE);
    gtk_label_set_xalign(GTK_LABEL(a->error), 0.0f);
    gtk_widget_add_css_class(a->error, "error");
    gtk_widget_set_visible(a->error, FALSE);
    gtk_box_append(GTK_BOX(box), a->error);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(actions, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    GtkWidget *submit = gtk_button_new_with_label("Download");
    gtk_widget_add_css_class(submit, "suggested-action");
    gtk_box_append(GTK_BOX(actions), cancel);
    gtk_box_append(GTK_BOX(actions), submit);
    gtk_box_append(GTK_BOX(box), actions);

    const gchar *default_dir = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    if (default_dir == NULL || !g_file_test(default_dir, G_FILE_TEST_IS_DIR)) default_dir = g_get_home_dir();
    gchar *dir = prefill != NULL && sg_row_item(prefill)->destination != NULL ?
        g_path_get_dirname(sg_row_item(prefill)->destination) : g_strdup(default_dir);
    gchar *display = g_filename_to_utf8(dir, -1, NULL, NULL, NULL);
    gtk_editable_set_text(GTK_EDITABLE(a->directory), display != NULL ? display : "");
    g_free(display); g_free(dir);
    g_signal_connect(a->url, "changed", G_CALLBACK(url_changed), a);
    g_signal_connect(a->filename, "changed", G_CALLBACK(filename_changed), a);
    if (prefill != NULL) {
        gchar *url = g_utf8_make_valid(sg_row_item(prefill)->url, -1);
        gtk_editable_set_text(GTK_EDITABLE(a->url), url);
        gtk_editable_set_text(GTK_EDITABLE(a->filename), sg_row_filename(prefill));
        g_free(url);
    }
    g_signal_connect(browse, "clicked", G_CALLBACK(browse_folder), a);
    g_signal_connect(cancel, "clicked", G_CALLBACK(close_dialog), a->window);
    g_signal_connect(submit, "clicked", G_CALLBACK(add_submit), a);
    gtk_window_set_default_widget(a->window, submit);
    gtk_window_present(a->window);
    gtk_widget_grab_focus(a->url);
}

typedef struct {
    SgDashboard *dashboard;
    GtkWindow *window;
    gint64 id;
} RemoveDialog;

static void
remove_confirm(GtkButton *button, gpointer data)
{
    (void) button;
    RemoveDialog *r = data;
    SgDashboard *d = r->dashboard;
    gint64 id = r->id;
    GError *error = NULL;
    SgManagerItem current;
    gboolean ok = FALSE;
    /* Re-check the authoritative manager (the view may lag by 100 ms). */
    if (sg_manager_get(d->manager, id, &current))
        ok = sg_manager_remove(d->manager, id, &error);
    else {
        SgRow *row = g_hash_table_lookup(d->by_id, &id);
        if (sg_manager_fault(d->manager) == NULL && row != NULL &&
            sg_manager_is_terminal(sg_row_item(row)->status))
            ok = sg_repository_delete(d->database, id, &error);
    }
    if (ok) { notice(d, NULL); delete_row(d, id); }
    else show_error(d, error);
    gtk_window_destroy(r->window);
}

static void
request_remove(SgDashboard *d, gint64 id)
{
    SgRow *row = g_hash_table_lookup(d->by_id, &id);
    if (row == NULL || !sg_manager_is_terminal(sg_row_item(row)->status)) return;
    RemoveDialog *r = g_new0(RemoveDialog, 1);
    r->dashboard = d;
    r->id = id;
    GtkWidget *box;
    r->window = modal(d, "Remove download record?", &box);
    g_object_set_data_full(G_OBJECT(r->window), "remove-dialog", r, g_free);
    gchar *message = g_strdup_printf("Remove %s from download history? The downloaded file will not be deleted.",
                                     sg_row_filename(row));
    GtkWidget *description = gtk_label_new(message);
    gtk_label_set_wrap(GTK_LABEL(description), TRUE);
    gtk_label_set_xalign(GTK_LABEL(description), 0.0f);
    gtk_box_append(GTK_BOX(box), description);
    g_free(message);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(actions, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("Keep record");
    GtkWidget *remove = gtk_button_new_with_label("Remove record");
    gtk_widget_add_css_class(remove, "destructive-action");
    gtk_box_append(GTK_BOX(actions), cancel);
    gtk_box_append(GTK_BOX(actions), remove);
    gtk_box_append(GTK_BOX(box), actions);
    g_signal_connect(cancel, "clicked", G_CALLBACK(close_dialog), r->window);
    g_signal_connect(remove, "clicked", G_CALLBACK(remove_confirm), r);
    gtk_window_present(r->window);
}

static void
stop_dashboard(SgDashboard *d)
{
    if (d->closed) return;
    d->closed = TRUE;
    sg_manager_set_event_callback(d->manager, NULL, NULL);
    if (d->timer != 0) {
        g_source_remove(d->timer);
        d->timer = 0;
    }
}

static gboolean
close_requested(GtkWindow *window, gpointer data)
{
    (void) window;
    stop_dashboard(data);
    return FALSE;
}

static void
build_controls(SgDashboard *d, GtkWidget *box)
{
    static const gchar *names[ACTION_COUNT] = {
        "Add download", "Pause", "Resume", "Cancel", "Retry", "Remove"
    };
    static const gchar *tips[ACTION_COUNT] = {
        "Add a new HTTP(S) download", "Pause selected download", "Resume selected download",
        "Cancel selected download", "Retry selected failed download", "Remove selected history record"
    };
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    for (guint i = 0; i < ACTION_COUNT; i++) {
        d->buttons[i] = gtk_button_new_with_label(names[i]);
        gtk_widget_set_tooltip_text(d->buttons[i], tips[i]);
        g_object_set_data(G_OBJECT(d->buttons[i]), "action", GINT_TO_POINTER((gint) i));
        g_signal_connect(d->buttons[i], "clicked", G_CALLBACK(action_clicked), d);
        gtk_box_append(GTK_BOX(bar), d->buttons[i]);
    }
    gtk_widget_add_css_class(d->buttons[ACTION_ADD], "suggested-action");
    gtk_box_append(GTK_BOX(box), bar);
}

SgDashboard *
sg_dashboard_new(GtkApplication *app, SgDatabase *database, SgManager *manager,
                 const gchar *database_path)
{
    SgDashboard *d = g_new0(SgDashboard, 1);
    d->database = database;
    d->manager = manager;
    d->database_path = g_strdup(database_path);
    d->history_more = TRUE;
    d->by_id = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
    d->pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
    d->store = g_list_store_new(SG_TYPE_ROW);
    d->filter = gtk_custom_filter_new(filter_match, d, NULL);
    d->filtered = gtk_filter_list_model_new(G_LIST_MODEL(g_object_ref(d->store)),
                                          GTK_FILTER(g_object_ref(d->filter)));
    d->selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(d->filtered)));
    gtk_single_selection_set_autoselect(d->selection, FALSE);
    gtk_single_selection_set_can_unselect(d->selection, TRUE);

    d->window = GTK_WINDOW(gtk_application_window_new(app));
    g_object_ref(d->window); /* retain through shutdown even after close-request */
    gtk_window_set_title(d->window, "SwiftGet");
    gtk_window_set_default_size(d->window, 1060, 650);
    GtkWidget *header = gtk_header_bar_new();
    GtkWidget *title = gtk_label_new("SwiftGet");
    gtk_widget_add_css_class(title, "title");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), title);
    gtk_window_set_titlebar(d->window, header);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(d->window, root);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_vexpand(body, TRUE);
    gtk_box_append(GTK_BOX(root), body);
    GtkWidget *sidebar = gtk_list_box_new();
    gtk_widget_add_css_class(sidebar, "navigation-sidebar");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(sidebar), GTK_SELECTION_SINGLE);
    gtk_widget_set_size_request(sidebar, 172, -1);
    for (guint i = 0; i < FILTER_COUNT; i++) {
        GtkWidget *item = gtk_list_box_row_new();
        d->filter_labels[i] = label(filter_names[i], TRUE, 0);
        margin(d->filter_labels[i], 10);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(item), d->filter_labels[i]);
        gtk_list_box_append(GTK_LIST_BOX(sidebar), item);
    }
    gtk_box_append(GTK_BOX(body), sidebar);
    gtk_box_append(GTK_BOX(body), gtk_separator_new(GTK_ORIENTATION_VERTICAL));

    GtkWidget *main = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    margin(main, 12);
    gtk_widget_set_hexpand(main, TRUE);
    gtk_widget_set_vexpand(main, TRUE);
    gtk_box_append(GTK_BOX(body), main);
    build_controls(d, main);
    d->notice = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(d->notice), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(d->notice), TRUE);
    gtk_widget_add_css_class(d->notice, "error");
    gtk_widget_set_visible(d->notice, FALSE);
    gtk_box_append(GTK_BOX(main), d->notice);

    GtkWidget *columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_start(columns, 8);
    gtk_widget_set_margin_end(columns, 8);
    const gchar *headings[] = {"File name", "Progress", "Status", "Speed"};
    const gint widths[] = {120,160,112,90};
    for (guint i = 0; i < G_N_ELEMENTS(headings); i++) {
        GtkWidget *col = label(headings[i], i == 0, widths[i]);
        gtk_widget_add_css_class(col, "heading");
        gtk_box_append(GTK_BOX(columns), col);
    }
    gtk_box_append(GTK_BOX(main), columns);
    gtk_box_append(GTK_BOX(main), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    d->content = GTK_STACK(gtk_stack_new());
    gtk_widget_set_vexpand(GTK_WIDGET(d->content), TRUE);
    gtk_box_append(GTK_BOX(main), GTK_WIDGET(d->content));
    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(factory_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(factory_bind), NULL);
    g_signal_connect(factory, "unbind", G_CALLBACK(factory_unbind), NULL);
    GtkWidget *list = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(d->selection)), factory);
    gtk_list_view_set_show_separators(GTK_LIST_VIEW(list), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), list);
    gtk_stack_add_named(d->content, scroller, "list");
    d->empty = gtk_label_new("Loading download history…");
    gtk_label_set_wrap(GTK_LABEL(d->empty), TRUE);
    gtk_widget_set_halign(d->empty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(d->empty, GTK_ALIGN_CENTER);
    gtk_stack_add_named(d->content, d->empty, "empty");
    gtk_stack_set_visible_child_name(d->content, "empty");

    d->older = gtk_button_new_with_label("Load older downloads");
    gtk_widget_set_halign(d->older, GTK_ALIGN_CENTER);
    g_signal_connect(d->older, "clicked", G_CALLBACK(older_clicked), d);
    gtk_box_append(GTK_BOX(main), d->older);
    gtk_box_append(GTK_BOX(root), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    d->summary = label("", TRUE, 0);
    margin(d->summary, 8);
    gtk_box_append(GTK_BOX(root), d->summary);

    /* All widgets exist now. Only then register selection and manager events. */
    g_signal_connect(d->selection, "notify::selected-item", G_CALLBACK(selection_changed), d);
    g_signal_connect(sidebar, "row-selected", G_CALLBACK(sidebar_selected), d);
    gtk_list_box_select_row(GTK_LIST_BOX(sidebar), gtk_list_box_get_row_at_index(GTK_LIST_BOX(sidebar), 0));
    g_signal_connect(d->window, "close-request", G_CALLBACK(close_requested), d);

    GArray *ids = sg_manager_list_ids(manager);
    for (guint n = 0; n < ids->len; n++) {
        gint64 id = g_array_index(ids, gint64, n);
        SgManagerItem item;
        if (sg_manager_get(manager, id, &item)) {
            SgRow *r = sg_row_new(&item, TRUE, NULL);
            insert_row(d, r, TRUE);
            g_object_unref(r);
        }
    }
    g_array_unref(ids);
    sg_manager_set_event_callback(manager, manager_event, d);
    load_more(d);
    d->timer = g_timeout_add(REFRESH_MS, flush_events, d);
    refresh(d);
    return d;
}

void sg_dashboard_present(SgDashboard *d) { if (!d->closed) gtk_window_present(d->window); }
gboolean sg_dashboard_is_closed(SgDashboard *d) { return d->closed; }

void
sg_dashboard_free(SgDashboard *d)
{
    if (d == NULL) return;
    gboolean closed = d->closed;
    stop_dashboard(d);
    g_signal_handlers_disconnect_by_data(d->selection, d);
    if (!closed) gtk_window_destroy(d->window);
    /* A filter model may still hold a reference while GTK disposes its view.
     * Clear its borrowed dashboard callback before releasing that dashboard. */
    gtk_custom_filter_set_filter_func(d->filter, NULL, NULL, NULL);
    /* Drop widgets before model and filter callback data. */
    g_object_unref(d->window);
    g_clear_object(&d->selection);
    g_clear_object(&d->filtered);
    g_clear_object(&d->filter);
    g_clear_object(&d->store);
    g_hash_table_unref(d->pending);
    g_hash_table_unref(d->by_id);
    g_free(d->database_path);
    g_free(d);
}
