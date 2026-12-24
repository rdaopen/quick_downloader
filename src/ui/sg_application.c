
#define G_LOG_DOMAIN "SwiftGet-UI"

#include "sg_application.h"
#include "swiftget/sg_core.h"

static void
on_activate(GtkApplication *app, gpointer user_data)
{
    (void) user_data;

    GtkWindow *existing_window =
        gtk_application_get_active_window(app);

    if (existing_window != NULL) {
        gtk_window_present(existing_window);
        return;
    }

    GtkWidget *window =
        gtk_application_window_new(app);

    gtk_window_set_title(
        GTK_WINDOW(window),
        "SwiftGet"
    );

    gtk_window_set_default_size(
        GTK_WINDOW(window),
        1000,
        650
    );

    GtkWidget *header = gtk_header_bar_new();

    gtk_window_set_titlebar(
        GTK_WINDOW(window),
        header
    );

    GtkWidget *content = gtk_box_new(
        GTK_ORIENTATION_VERTICAL,
        12
    );

    gtk_widget_set_halign(content, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(content, GTK_ALIGN_CENTER);

    GtkWidget *icon = gtk_image_new_from_icon_name(
        "folder-download-symbolic"
    );

    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);

    GtkWidget *title = gtk_label_new("SwiftGet");
    gtk_widget_add_css_class(title, "title-1");

    GtkWidget *description = gtk_label_new(
        "Cross-platform download manager"
    );

    gtk_widget_add_css_class(
        description,
        "dim-label"
    );

    gchar *version_text = g_strdup_printf(
        "Version %s",
        sg_core_get_version()
    );

    GtkWidget *version = gtk_label_new(version_text);

    g_free(version_text);

    gtk_box_append(GTK_BOX(content), icon);
    gtk_box_append(GTK_BOX(content), title);
    gtk_box_append(GTK_BOX(content), description);
    gtk_box_append(GTK_BOX(content), version);

    gtk_window_set_child(
        GTK_WINDOW(window),
        content
    );

    gtk_window_present(GTK_WINDOW(window));

    g_debug("Main window created");
}

GtkApplication *
sg_application_new(void)
{
    GtkApplication *app = gtk_application_new(
        "io.github.swiftget.SwiftGet",
        G_APPLICATION_DEFAULT_FLAGS
    );

    g_signal_connect(
        app,
        "activate",
        G_CALLBACK(on_activate),
        NULL
    );

    return app;
}
