#include <stdlib.h>

#include "sg_application.h"
#include "swiftget/sg_core.h"
#include "swiftget/sg_database.h"

int
main(int argc, char *argv[])
{
    if (!sg_core_init()) {
        return EXIT_FAILURE;
    }

    GError *error = NULL;

    SgDatabase *database =
        sg_database_open_default(&error);

    if (database == NULL) {
        g_printerr(
            "Database initialization failed: %s\n",
            error != NULL
                ? error->message
                : "Unknown error"
        );

        g_clear_error(&error);
        sg_core_shutdown();

        return EXIT_FAILURE;
    }

    GtkApplication *app = sg_application_new();

    g_object_set_data(
        G_OBJECT(app),
        "swiftget-database",
        database
    );

    int status = g_application_run(
        G_APPLICATION(app),
        argc,
        argv
    );

    g_object_unref(app);

    sg_database_close(database);
    sg_core_shutdown();

    return status;
}
