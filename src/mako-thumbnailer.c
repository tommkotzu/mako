/*
 * mako-thumbnailer.c: thumbnails for files with a picture inside
 *
 * iWork documents, icon files (.icns) and camera raw files, for any app
 * that uses the freedesktop thumbnailers (Mako, GNOME Files, the file
 * chooser). The picture comes out with nautilus-preview-formats.c and is
 * decoded with GdkPixbuf's built-in JPEG, PNG and PNM loaders, which work
 * inside the thumbnailer sandbox.
 *
 * usage: mako-thumbnailer -s SIZE INPUT OUTPUT.png
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <stdlib.h>

#include "nautilus-preview-formats.h"

static GdkPixbuf *
decode (GBytes  *bytes,
        GError **error)
{
    g_autoptr (GdkPixbufLoader) loader = gdk_pixbuf_loader_new ();
    GdkPixbuf *pixbuf;

    if (!gdk_pixbuf_loader_write_bytes (loader, bytes, error) || !gdk_pixbuf_loader_close (loader, error))
    {
        return NULL;
    }
    pixbuf = gdk_pixbuf_loader_get_pixbuf (loader);
    if (pixbuf == NULL)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Undecodable picture");
        return NULL;
    }

    /* Turned as its Exif block says (raw files' camera orientation). */
    return gdk_pixbuf_apply_embedded_orientation (pixbuf);
}

int
main (int    argc,
      char **argv)
{
    int size = 256;
    g_autoptr (GOptionContext) context = g_option_context_new ("INPUT OUTPUT");
    GOptionEntry entries[] =
    {
        { "size", 's', 0, G_OPTION_ARG_INT, &size, "Largest side, in pixels", "SIZE" },
        { NULL },
    };
    g_autoptr (GError) error = NULL;
    g_autoptr (GFile) input = NULL;
    g_autoptr (GFileInfo) info = NULL;
    g_autofree char *path = NULL;
    g_autoptr (GBytes) bytes = NULL;
    g_autoptr (GdkPixbuf) pixbuf = NULL;
    int width, height;

    g_option_context_add_main_entries (context, entries, NULL);
    if (!g_option_context_parse (context, &argc, &argv, &error) || argc != 3 || size < 1)
    {
        g_printerr ("usage: mako-thumbnailer -s SIZE INPUT OUTPUT\n");
        return EXIT_FAILURE;
    }

    input = g_file_new_for_commandline_arg (argv[1]);
    path = g_file_get_path (input);
    info = g_file_query_info (input,
                              G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE "," G_FILE_ATTRIBUTE_STANDARD_NAME,
                              G_FILE_QUERY_INFO_NONE, NULL, &error);
    if (path == NULL || info == NULL)
    {
        g_printerr ("%s: %s\n", argv[1], error != NULL ? error->message : "not a local file");
        return EXIT_FAILURE;
    }

    bytes = nautilus_preview_formats_extract (path, g_file_info_get_content_type (info),
                                              g_file_info_get_name (info), &error);
    if (bytes != NULL)
    {
        pixbuf = decode (bytes, &error);
    }
    if (pixbuf == NULL)
    {
        g_printerr ("%s: %s\n", argv[1], error->message);
        return EXIT_FAILURE;
    }

    width = gdk_pixbuf_get_width (pixbuf);
    height = gdk_pixbuf_get_height (pixbuf);
    if (width > size || height > size)
    {
        double scale = (double) size / MAX (width, height);
        GdkPixbuf *scaled = gdk_pixbuf_scale_simple (pixbuf, MAX (1, width * scale), MAX (1, height * scale),
                                                     GDK_INTERP_BILINEAR);

        g_object_unref (pixbuf);
        pixbuf = scaled;
    }

    if (!gdk_pixbuf_save (pixbuf, argv[2], "png", &error, NULL))
    {
        g_printerr ("%s: %s\n", argv[2], error->message);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
