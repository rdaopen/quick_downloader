
#include <glib.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_version.h"

static void
test_core_lifecycle(void)
{
    g_assert_false(sg_core_is_initialized());

    g_assert_true(sg_core_init());
    g_assert_true(sg_core_is_initialized());

    sg_core_shutdown();

    g_assert_false(sg_core_is_initialized());
}

static void
test_core_version(void)
{
    g_assert_cmpstr(
        sg_core_get_version(),
        ==,
        SG_VERSION_STRING
    );
}

static void
test_core_repeated_init(void)
{
    g_assert_true(sg_core_init());
    g_assert_true(sg_core_init());

    sg_core_shutdown();

    g_assert_false(sg_core_is_initialized());
}

static void
test_core_repeated_shutdown(void)
{
    g_assert_true(sg_core_init());

    sg_core_shutdown();
    sg_core_shutdown();

    g_assert_false(sg_core_is_initialized());
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func(
        "/core/lifecycle",
        test_core_lifecycle
    );

    g_test_add_func(
        "/core/version",
        test_core_version
    );

    g_test_add_func(
        "/core/repeated-init",
        test_core_repeated_init
    );

    g_test_add_func(
        "/core/repeated-shutdown",
        test_core_repeated_shutdown
    );

    return g_test_run();
}
