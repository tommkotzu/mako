/*
 * nautilus-preview-formats.h: formats Quick Look shows by other means
 *
 * Formats Quick Look shows through something other than their own
 * decoder: the preview picture inside iWork documents, icon files and
 * camera raw files, and binary property lists as text.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Whether the file carries a picture Quick Look can show in its place. */
gboolean nautilus_preview_formats_embedded       (const char          *mime_type,
                                                  const char          *name);

/* The embedded picture, as an encoded image (JPEG, PNG, JPEG 2000 or
 * PPM) for glycin to decode. A raw file's JPEG states the camera's
 * orientation. The async version runs in a thread. */
GBytes  *nautilus_preview_formats_extract        (const char          *path,
                                                  const char          *mime_type,
                                                  const char          *name,
                                                  GError             **error);
void     nautilus_preview_formats_extract_async  (GFile               *location,
                                                  const char          *mime_type,
                                                  const char          *name,
                                                  GCancellable        *cancellable,
                                                  GAsyncReadyCallback  callback,
                                                  gpointer             user_data);
GBytes  *nautilus_preview_formats_extract_finish (GAsyncResult        *result,
                                                  GError             **error);

/* Property lists, binary ones included, shown as text. */
gboolean nautilus_preview_formats_is_plist       (const char          *mime_type,
                                                  const char          *name);

/* A binary property list ("bplist00") written out as XML, or NULL when
 * the data isn't one. */
char    *nautilus_preview_formats_bplist_to_xml  (const guint8        *data,
                                                  gsize                size);

G_END_DECLS
