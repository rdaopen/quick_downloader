#include "sg_application.h"
#include "sg_dashboard.h"

typedef struct {
    SgDatabase *database;
    SgManager *manager;
    gchar *database_path;
    SgDashboard *dashboard;
} AppState;

static void
activate(GtkApplication *app, gpointer user_data)
{
    AppState *s = user_data;
    if (s->dashboard != NULL && sg_dashboard_is_closed(s->dashboard))
        g_clear_pointer(&s->dashboard, sg_dashboard_free);
    if (s->dashboard == NULL)
        s->dashboard = sg_dashboard_new(app, s->database, s->manager, s->database_path);
    sg_dashboard_present(s->dashboard);
}

static void
shutdown_app(GApplication *app, gpointer user_data)
{
    (void) app;
    AppState *s = user_data;
    g_clear_pointer(&s->dashboard, sg_dashboard_free);
}

static void
state_free(gpointer data)
{
    AppState *s = data;
    g_clear_pointer(&s->dashboard, sg_dashboard_free);
    g_free(s->database_path);
    g_free(s);
}

GtkApplication *
sg_application_new(SgDatabase *database, SgManager *manager, const gchar *database_path)
{
    AppState *s = g_new0(AppState, 1);
    s->database = database;
    s->manager = manager;
    s->database_path = g_strdup(database_path);
    /* M6 already serializes the database writer with a process lock. Avoid
     * remote-activation forwarding after this process has opened SQLite. */
    GtkApplication *app = gtk_application_new("org.swiftget.SwiftGet", G_APPLICATION_NON_UNIQUE);
    g_object_set_data_full(G_OBJECT(app), "swiftget-state", s, state_free);
    g_signal_connect(app, "activate", G_CALLBACK(activate), s);
    g_signal_connect(app, "shutdown", G_CALLBACK(shutdown_app), s);
    return app;
}
