#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#ifndef G_OS_WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "swiftget/sg_platform_file.h"

static void
test_file_ops(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-platform-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *partial = g_build_filename(dir, ".swiftget-part-XXXXXX", NULL);
    gchar *output = g_build_filename(dir, "café-测试.bin", NULL);
    gint fd = sg_file_create_temp(partial);
    g_assert_cmpint(fd, >=, 0);
    SgFileInfo before, after;
    g_assert_true(sg_file_info_fd(fd, &before));
    g_assert_true(sg_file_resize(fd, 8));
    g_assert_cmpint(sg_file_write_at(fd, "EFGH", 4, 4), ==, 4);
    g_assert_cmpint(sg_file_write_at(fd, "ABCD", 4, 0), ==, 4);
    /* Exercise 64-bit offset support without creating a multi-GiB file. */
    g_assert_true(sg_file_seek(fd, ((gint64) 1 << 32) + 19));
    g_assert_true(sg_file_info_fd(fd, &after));
    g_assert_cmpint(after.size, ==, 8);
    g_assert_true(sg_file_resize(fd, 6));
    g_assert_true(sg_file_seek(fd, 6));
    g_assert_cmpint(sg_file_write(fd, "XY", 2), ==, 2);
    g_assert_true(sg_file_sync(fd));
    g_assert_true(g_close(fd, &error));
    g_assert_no_error(error);
    g_assert_true(sg_file_sync_parent(partial, &error));
    g_assert_no_error(error);
    g_assert_true(sg_file_publish(partial, output));
    g_assert_true(sg_file_info(output, &after));
    g_assert_cmpuint(before.device, ==, after.device);
    g_assert_cmpuint(before.inode, ==, after.inode);
    g_assert_cmpint(after.size, ==, 8);

    gchar *other = g_build_filename(dir, ".swiftget-part-XXXXXX", NULL);
    fd = sg_file_create_temp(other);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(sg_file_write(fd, "other", 5), ==, 5);
    g_assert_true(g_close(fd, &error));
    g_assert_no_error(error);
    g_assert_false(sg_file_publish(other, output));
    gchar *body = NULL;
    gsize size;
    g_assert_true(g_file_get_contents(output, &body, &size, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(size, ==, 8);
    g_assert_cmpint(memcmp(body, "ABCDEFXY", 8), ==, 0);
    g_free(body);
    g_assert_false(sg_file_info(dir, &after)); /* reject directory */
    if (g_file_test(partial, G_FILE_TEST_EXISTS)) g_assert_cmpint(g_remove(partial), ==, 0);
    g_assert_cmpint(g_remove(other), ==, 0);
    g_assert_cmpint(g_remove(output), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(other); g_free(output); g_free(partial); g_free(dir);
}

static void
test_lock(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-lock-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = g_build_filename(dir, "history.lock", NULL);
    gint one = sg_file_lock(path);
    g_assert_cmpint(one, >=, 0);
    g_assert_cmpint(sg_file_lock(path), ==, -1);
    sg_file_unlock(one);
    gint two = sg_file_lock(path);
    g_assert_cmpint(two, >=, 0);
    sg_file_unlock(two);
    g_assert_cmpint(g_remove(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path); g_free(dir);
}

static void
test_names(void)
{
    g_assert_true(sg_file_valid_filename("café.bin"));
    g_assert_false(sg_file_valid_filename(""));
    g_assert_false(sg_file_valid_filename("."));
    g_assert_false(sg_file_valid_filename(".."));
    g_assert_false(sg_file_valid_filename("a/b"));
    g_assert_false(sg_file_valid_destination("folder/"));
    g_assert_false(sg_file_valid_destination("folder/.."));
#ifdef G_OS_WIN32
    g_assert_false(sg_file_valid_filename("NUL.txt"));
    g_assert_false(sg_file_valid_filename("COM1"));
    g_assert_false(sg_file_valid_filename("LPT².zip"));
    g_assert_false(sg_file_valid_filename("foo."));
    g_assert_false(sg_file_valid_filename("foo "));
    g_assert_false(sg_file_valid_destination("C:\\folder\\file:stream"));
    g_assert_false(sg_file_valid_destination("\\\\.\\NUL"));
    g_assert_false(sg_file_valid_destination("C:relative.bin"));
    g_assert_true(sg_file_valid_destination("C:\\Users\\Downloads\\file.bin"));
#endif
}

static void
test_partial_safety(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-safety-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *missing = g_build_filename(dir, "missing", ".swiftget-part-XXXXXX", NULL);
    g_assert_cmpint(sg_file_create_temp(missing), ==, -1);
    g_free(missing);
    gchar *path = g_build_filename(dir, ".swiftget-part-XXXXXX", NULL);
    gint fd = sg_file_create_temp(path);
    g_assert_cmpint(fd, >=, 0);
#ifndef G_OS_WIN32
    struct stat info;
    g_assert_cmpint(fstat(fd, &info), ==, 0);
    g_assert_cmpint(info.st_mode & 0077, ==, 0); /* not group/world-accessible */
#endif
    g_assert_true(g_close(fd, &error));
    g_assert_no_error(error);
#ifndef G_OS_WIN32
    gchar *alias = g_build_filename(dir, "alias", NULL);
    g_assert_cmpint(symlink(path, alias), ==, 0);
    SgFileInfo unsafe;
    g_assert_false(sg_file_info(alias, &unsafe));
    g_assert_cmpint(sg_file_open_write(alias), ==, -1);
    g_assert_cmpint(sg_file_lock(alias), ==, -1);
    g_assert_cmpint(g_remove(alias), ==, 0);
    g_free(alias);
#endif
    g_assert_cmpint(g_remove(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path); g_free(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/platform/file-operations", test_file_ops);
    g_test_add_func("/platform/exclusive-lock", test_lock);
    g_test_add_func("/platform/filenames", test_names);
    g_test_add_func("/platform/partial-safety", test_partial_safety);
    return g_test_run();
}
