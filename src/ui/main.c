
#include <stdlib.h>

#include "sg_application.h"
#include "swiftget/sg_core.h"

int
main(int argc, char *argv[])
{
    if (!sg_core_init()) {
        return EXIT_FAILURE;
    }

    GtkApplication *app = sg_application_new();

    int status = g_application_run(
        G_APPLICATION(app),
        argc,
        argv
    );

    g_object_unref(app);

    sg_core_shutdown();

    return status;
}
