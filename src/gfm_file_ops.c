#include "gfm_file_ops.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

gboolean gfm_name_is_safe(const gchar *name) {
    return name != NULL && name[0] != '\0' &&
           strcmp(name, ".") != 0 && strcmp(name, "..") != 0 &&
           strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

GFile *gfm_child_named(GFile *parent, const gchar *name, GError **error) {
    g_return_val_if_fail(G_IS_FILE(parent), NULL);
    if (!gfm_name_is_safe(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Use a single file name, not a path.");
        return NULL;
    }
    return g_file_get_child(parent, name);
}

gchar *gfm_get_path_or_uri(GFile *file) {
    g_return_val_if_fail(G_IS_FILE(file), NULL);
    gchar *path = g_file_get_path(file);
    return path != NULL ? path : g_file_get_uri(file);
}

gboolean gfm_create_file(GFile *parent, const gchar *name, GError **error) {
    g_return_val_if_fail(G_IS_FILE(parent), FALSE);
    GFile *file = gfm_child_named(parent, name, error);
    if (file == NULL) {
        return FALSE;
    }
    GFileOutputStream *stream = g_file_create(
        file, G_FILE_CREATE_NONE, NULL, error);
    gboolean success = stream != NULL;
    g_clear_object(&stream);
    g_object_unref(file);
    return success;
}

gboolean gfm_create_directory(GFile *parent, const gchar *name,
                              GError **error) {
    g_return_val_if_fail(G_IS_FILE(parent), FALSE);
    GFile *directory = gfm_child_named(parent, name, error);
    if (directory == NULL) {
        return FALSE;
    }
    gboolean success = g_file_make_directory(directory, NULL, error);
    g_object_unref(directory);
    return success;
}

gboolean gfm_get_permissions(GFile *file, guint32 *mode, GError **error) {
    g_return_val_if_fail(G_IS_FILE(file), FALSE);
    g_return_val_if_fail(mode != NULL, FALSE);
    GFileInfo *info = g_file_query_info(
        file, G_FILE_ATTRIBUTE_UNIX_MODE, G_FILE_QUERY_INFO_NONE, NULL, error);
    if (info == NULL) {
        return FALSE;
    }
    if (!g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_MODE)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "This location does not expose Unix permissions.");
        g_object_unref(info);
        return FALSE;
    }
    *mode = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE);
    g_object_unref(info);
    return TRUE;
}

gboolean gfm_set_permissions(GFile *file, guint32 mode, GError **error) {
    g_return_val_if_fail(G_IS_FILE(file), FALSE);
    if (g_file_is_native(file)) {
        gchar *path = g_file_get_path(file);
        if (path == NULL) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "The native file has no filesystem path.");
            return FALSE;
        }
        if (g_chmod(path, (mode_t)(mode & 07777U)) != 0) {
            gint saved_errno = errno;
            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno),
                        "Could not change permissions: %s",
                        g_strerror(saved_errno));
            g_free(path);
            return FALSE;
        }
        struct stat status;
        if (g_stat(path, &status) != 0 ||
            ((guint32)status.st_mode & 07777U) != (mode & 07777U)) {
            g_set_error_literal(
                error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                "The filesystem does not preserve Unix permission changes.");
            g_free(path);
            return FALSE;
        }
        g_free(path);
        return TRUE;
    }
    return g_file_set_attribute_uint32(
        file, G_FILE_ATTRIBUTE_UNIX_MODE, mode, G_FILE_QUERY_INFO_NONE, NULL,
        error);
}

static gboolean delete_node(GFile *file, GError **error);

typedef struct {
    goffset total;
    goffset done;
    GfmProgressCallback cb;
    gpointer ud;
} GfmCopyProgress;

static void copy_node_progress(goffset current_num_bytes, goffset total_num_bytes, gpointer user_data) {
    (void)total_num_bytes;
    GfmCopyProgress *p = user_data;
    if (!p || !p->cb) return;
    goffset cur = p->done + current_num_bytes;
    if (cur > p->total && p->total > 0) cur = p->total;
    p->cb(cur, p->total, p->ud);
}

static goffset compute_tree_size(GFile *file, GCancellable *cancellable) {
    GError *err = NULL;
    GFileInfo *info = g_file_query_info(file,
        G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &err);
    if (!info) { g_clear_error(&err); return 0; }
    goffset size = 0;
    if (g_file_info_get_is_symlink(info)) {
        size = 0;
    } else if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
        GFileEnumerator *en = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &err);
        if (en) {
            GFileInfo *child;
            while ((child = g_file_enumerator_next_file(en, cancellable, &err)) != NULL) {
                GFile *child_file = g_file_get_child(file, g_file_info_get_name(child));
                size += compute_tree_size(child_file, cancellable);
                g_object_unref(child_file);
                g_object_unref(child);
            }
            g_object_unref(en);
        }
        g_clear_error(&err);
    } else {
        size = g_file_info_get_size(info);
        if (size < 0) size = 0;
    }
    g_object_unref(info);
    return size;
}

static gboolean copy_node(GFile *source, GFile *destination,
                          GCancellable *cancellable,
                          GfmCopyProgress *prog, GError **error) {
    GFileInfo *info = g_file_query_info(
        source,
        G_FILE_ATTRIBUTE_STANDARD_TYPE ","
        G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
        G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET ","
        G_FILE_ATTRIBUTE_STANDARD_SIZE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, error);
    if (info == NULL) {
        return FALSE;
    }

    gboolean success = FALSE;
    if (g_file_info_get_is_symlink(info)) {
        const gchar *target = g_file_info_get_symlink_target(info);
        if (target == NULL || target[0] == '\0') {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                "The symbolic link has no target.");
        } else {
            success = g_file_make_symbolic_link(destination, target,
                                                 cancellable, error);
        }
    } else if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
        GError *mkdir_error = NULL;
        if (g_file_make_directory(destination, cancellable, &mkdir_error)) {
            GFileEnumerator *enumerator = g_file_enumerate_children(
                source, G_FILE_ATTRIBUTE_STANDARD_NAME,
                G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, error);
            if (enumerator != NULL) {
                success = TRUE;
                GFileInfo *child_info;
                while ((child_info = g_file_enumerator_next_file(
                            enumerator, cancellable, error)) != NULL) {
                    const gchar *child_name = g_file_info_get_name(child_info);
                    GFile *source_child = gfm_child_named(source, child_name, error);
                    GFile *destination_child = source_child != NULL
                        ? gfm_child_named(destination, child_name, error) : NULL;
                    if (source_child == NULL || destination_child == NULL ||
                        !copy_node(source_child, destination_child, cancellable, prog, error)) {
                        success = FALSE;
                        g_clear_object(&source_child);
                        g_clear_object(&destination_child);
                        g_object_unref(child_info);
                        break;
                    }
                    g_object_unref(source_child);
                    g_object_unref(destination_child);
                    g_object_unref(child_info);
                }
                if (success && error != NULL && *error != NULL) success = FALSE;
                g_object_unref(enumerator);
            }
            if (!success) {
                GError *cleanup_error = NULL;
                delete_node(destination, &cleanup_error);
                g_clear_error(&cleanup_error);
            }
        } else if (g_error_matches(mkdir_error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
            /* destination dir exists - merge into it */
            g_clear_error(&mkdir_error);
            GFileEnumerator *enumerator = g_file_enumerate_children(
                source, G_FILE_ATTRIBUTE_STANDARD_NAME,
                G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, error);
            if (enumerator != NULL) {
                success = TRUE;
                GFileInfo *child_info;
                while ((child_info = g_file_enumerator_next_file(
                            enumerator, cancellable, error)) != NULL) {
                    const gchar *child_name = g_file_info_get_name(child_info);
                    GFile *source_child = gfm_child_named(source, child_name, error);
                    GFile *destination_child = source_child != NULL
                        ? gfm_child_named(destination, child_name, error) : NULL;
                    if (source_child == NULL || destination_child == NULL ||
                        !copy_node(source_child, destination_child, cancellable, prog, error)) {
                        success = FALSE;
                        g_clear_object(&source_child);
                        g_clear_object(&destination_child);
                        g_object_unref(child_info);
                        break;
                    }
                    g_object_unref(source_child);
                    g_object_unref(destination_child);
                    g_object_unref(child_info);
                }
                if (success && error != NULL && *error != NULL) success = FALSE;
                g_object_unref(enumerator);
            }
        } else {
            g_propagate_error(error, mkdir_error);
        }
    } else {
        goffset file_size = g_file_info_get_size(info);
        if (file_size < 0) file_size = 0;
        success = g_file_copy(source, destination, G_FILE_COPY_OVERWRITE,
                              cancellable, prog ? copy_node_progress : NULL, prog, error);
        if (success && prog) {
            prog->done += file_size;
            if (prog->cb) prog->cb(prog->done > prog->total ? prog->total : prog->done, prog->total, prog->ud);
        }
    }

    g_object_unref(info);
    return success;
}

static GFile *destination_for_source(GFile *source,
                                     GFile *destination_directory,
                                     GError **error) {
    GFileInfo *destination_info = g_file_query_info(
        destination_directory, G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    if (destination_info == NULL) {
        return NULL;
    }
    if (g_file_info_get_file_type(destination_info) != G_FILE_TYPE_DIRECTORY) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                            "The destination is not a directory.");
        g_object_unref(destination_info);
        return NULL;
    }
    g_object_unref(destination_info);

    GFileInfo *source_info = g_file_query_info(
        source, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    if (source_info == NULL) {
        return NULL;
    }
    gboolean source_is_directory =
        !g_file_info_get_is_symlink(source_info) &&
        g_file_info_get_file_type(source_info) == G_FILE_TYPE_DIRECTORY;
    g_object_unref(source_info);
    if (source_is_directory) {
        gchar *relative = g_file_get_relative_path(source, destination_directory);
        if (relative != NULL) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "A directory cannot be copied or moved into itself.");
            g_free(relative);
            return NULL;
        }
    }

    gchar *basename = g_file_get_basename(source);
    GFile *destination = gfm_child_named(destination_directory, basename,
                                         error);
    g_free(basename);
    if (destination != NULL && g_file_equal(source, destination)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                            "The source and destination are the same.");
        g_clear_object(&destination);
    }
    return destination;
}

gboolean gfm_copy_to_directory(GFile *source, GFile *destination_directory,
                               GError **error) {
    return gfm_copy_to_directory_full(source, destination_directory, NULL,
                                      NULL, NULL, error);
}

gboolean gfm_copy_to_directory_full(
    GFile *source, GFile *destination_directory, GCancellable *cancellable,
    GfmProgressCallback progress_callback, gpointer progress_data,
    GError **error) {
    g_return_val_if_fail(G_IS_FILE(source), FALSE);
    g_return_val_if_fail(G_IS_FILE(destination_directory), FALSE);
    GFile *destination =
        destination_for_source(source, destination_directory, error);
    if (destination == NULL) {
        return FALSE;
    }
    GfmCopyProgress prog = {0};
    prog.total = compute_tree_size(source, cancellable);
    prog.done = 0;
    prog.cb = progress_callback;
    prog.ud = progress_data;
    if (prog.cb) prog.cb(0, prog.total, prog.ud);
    gboolean success = copy_node(source, destination, cancellable, &prog, error);
    if (success && prog.cb) prog.cb(prog.total, prog.total, prog.ud);
    g_object_unref(destination);
    return success;
}

gboolean gfm_move_to_directory_full(
    GFile *source, GFile *destination_directory, GCancellable *cancellable,
    GfmProgressCallback progress_callback, gpointer progress_data,
    GError **error) {
    g_return_val_if_fail(G_IS_FILE(source), FALSE);
    g_return_val_if_fail(G_IS_FILE(destination_directory), FALSE);
    GFile *destination =
        destination_for_source(source, destination_directory, error);
    if (destination == NULL) {
        return FALSE;
    }
    GError *move_error = NULL;
    gboolean success =
        g_file_move(source, destination, G_FILE_COPY_NONE, cancellable, NULL, NULL,
                    &move_error);
    if (!success && move_error != NULL &&
        g_error_matches(move_error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE)) {
        g_clear_error(&move_error);
        GfmCopyProgress prog = {0};
        prog.total = compute_tree_size(source, cancellable);
        prog.done = 0;
        prog.cb = progress_callback;
        prog.ud = progress_data;
        if (prog.cb) prog.cb(0, prog.total, prog.ud);
        success = copy_node(source, destination, cancellable, &prog, &move_error);
        if (success) {
            if (prog.cb) prog.cb(prog.total, prog.total, prog.ud);
            GError *delete_error = NULL;
            if (!delete_node(source, &delete_error)) {
                g_clear_error(&delete_error);
                /* copy succeeded; keep destination, report partial move */
            }
        }
    }
    if (!success) {
        g_propagate_error(error, move_error);
    } else {
        g_clear_error(&move_error);
    }
    g_object_unref(destination);
    return success;
}

gboolean gfm_move_to_directory(GFile *source, GFile *destination_directory,
                               GError **error) {
    return gfm_move_to_directory_full(source, destination_directory, NULL, NULL, NULL, error);
}

gboolean gfm_rename(GFile *source, const gchar *new_name, GError **error) {
    g_return_val_if_fail(G_IS_FILE(source), FALSE);
    GFile *parent = g_file_get_parent(source);
    if (parent == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "The filesystem root cannot be renamed.");
        return FALSE;
    }
    GFile *destination = gfm_child_named(parent, new_name, error);
    g_object_unref(parent);
    if (destination == NULL) {
        return FALSE;
    }
    if (g_file_equal(source, destination)) {
        g_object_unref(destination);
        return TRUE;
    }
    gboolean success = g_file_move(source, destination, G_FILE_COPY_NONE,
                                   NULL, NULL, NULL, error);
    g_object_unref(destination);
    return success;
}

gboolean gfm_trash(GFile *source, GError **error) {
    g_return_val_if_fail(G_IS_FILE(source), FALSE);
    return g_file_trash(source, NULL, error);
}

static gboolean delete_node(GFile *file, GError **error) {
    GFileInfo *info = g_file_query_info(
        file, G_FILE_ATTRIBUTE_STANDARD_TYPE ","
              G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    if (info == NULL) {
        return FALSE;
    }
    gboolean is_directory =
        !g_file_info_get_is_symlink(info) &&
        g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    g_object_unref(info);

    if (is_directory) {
        GFileEnumerator *enumerator = g_file_enumerate_children(
            file, G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
        if (enumerator == NULL) {
            return FALSE;
        }
        GFileInfo *child_info;
        while ((child_info =
                    g_file_enumerator_next_file(enumerator, NULL, error)) !=
               NULL) {
            GFile *child = gfm_child_named(
                file, g_file_info_get_name(child_info), error);
            gboolean success =
                child != NULL && delete_node(child, error);
            g_clear_object(&child);
            g_object_unref(child_info);
            if (!success) {
                g_object_unref(enumerator);
                return FALSE;
            }
        }
        if (error != NULL && *error != NULL) {
            g_object_unref(enumerator);
            return FALSE;
        }
        g_object_unref(enumerator);
    }
    return g_file_delete(file, NULL, error);
}

gboolean gfm_delete(GFile *source, GError **error) {
    g_return_val_if_fail(G_IS_FILE(source), FALSE);
    return delete_node(source, error);
}

GPtrArray *gfm_parse_uri_list(const gchar *contents, gboolean *move) {
    g_return_val_if_fail(contents != NULL, NULL);
    if (move != NULL) {
        *move = FALSE;
    }
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    gchar **lines = g_strsplit(contents, "\n", -1);
    guint first_uri = 0;
    if (g_str_equal(lines[0], "copy") || g_str_equal(lines[0], "cut")) {
        if (move != NULL) {
            *move = g_str_equal(lines[0], "cut");
        }
        first_uri = 1;
    }
    for (guint i = first_uri; lines[i] != NULL; i++) {
        g_strchomp(lines[i]);
        if (lines[i][0] == '\0' || lines[i][0] == '#') {
            continue;
        }
        gchar *scheme = g_uri_parse_scheme(lines[i]);
        if (scheme == NULL) {
            continue;
        }
        g_free(scheme);
        g_ptr_array_add(files, g_file_new_for_uri(lines[i]));
    }
    g_strfreev(lines);
    return files;
}
