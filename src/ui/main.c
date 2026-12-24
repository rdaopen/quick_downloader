#include <stdlib.h>

#include "sg_application.h"
#include "swiftget/sg_core.h"
#include "swiftget/sg_database.h"
#include "swiftget/sg_network.h"
#include "swiftget/sg_manager.h"

int
main(int argc, char *argv[])
{
    if (!sg_core_init()) {
        return EXIT_FAILURE;
    }

    GError *error = NULL;
    SgDatabase *database = sg_database_open_default(&error);
    if (database == NULL) {
        g_printerr("Database initialization failed: %s\n",
                   error != NULL ? error->message : "Unknown error");
        g_clear_error(&error);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }

    SgNetwork *network = sg_network_new(g_main_context_default(), &error);
    if (network == NULL) {
        g_printerr("Network initialization failed: %s\n",
                   error != NULL ? error->message : "Unknown error");
        g_clear_error(&error);
        sg_database_close(database);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }

    SgManagerOptions options = { .max_active = 3, .max_retries = 2, .max_segments = 4 };
#ifdef G_OS_UNIX
    gchar *database_path = g_build_filename(g_get_user_data_dir(), "swiftget", "swiftget.db", NULL);
    options.recovery_path = database_path;
#endif
    SgManager *manager = sg_manager_new(database, network, g_main_context_default(),
                                       &options, &error);
#ifdef G_OS_UNIX
    g_free(database_path);
#endif
    if (manager == NULL) {
        g_printerr("Manager initialization failed: %s\n",
                   error != NULL ? error->message : "Unknown error");
        g_clear_error(&error);
        sg_network_free(network);
        sg_database_close(database);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }

    GtkApplication *app = sg_application_new();
    g_object_set_data(G_OBJECT(app), "swiftget-database", database);
    g_object_set_data(G_OBJECT(app), "swiftget-network", network);
    g_object_set_data(G_OBJECT(app), "swiftget-manager", manager);

    int status = g_application_run(G_APPLICATION(app), argc, argv);

    g_object_unref(app);
    sg_manager_free(manager);
    sg_network_free(network);
    sg_database_close(database);
    sg_core_shutdown();
    return status;
}
