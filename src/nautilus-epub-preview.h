/*
 * nautilus-epub-preview.h: an e-book's cover and details, and its text to read
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

#include "nautilus-types.h"

G_BEGIN_DECLS

#define NAUTILUS_TYPE_EPUB_PREVIEW (nautilus_epub_preview_get_type ())

G_DECLARE_FINAL_TYPE (NautilusEpubPreview, nautilus_epub_preview, NAUTILUS, EPUB_PREVIEW, GtkWidget)

GtkWidget *nautilus_epub_preview_new         (void);
void       nautilus_epub_preview_set_file    (NautilusEpubPreview *self,
                                              NautilusFile        *file);
gboolean   nautilus_epub_preview_handles     (const char          *mime_type);

/* Between the cover and the text. */
void       nautilus_epub_preview_toggle_read (NautilusEpubPreview *self);
gboolean   nautilus_epub_preview_is_reading  (NautilusEpubPreview *self);

/* While reading: by pixels (G_MAXINT / 2 for the ends), by screens, and
 * to the previous or next chapter. */
void       nautilus_epub_preview_scroll      (NautilusEpubPreview *self,
                                              double               dy);
void       nautilus_epub_preview_page        (NautilusEpubPreview *self,
                                              int                  screens);
void       nautilus_epub_preview_chapter     (NautilusEpubPreview *self,
                                              int                  chapters);

G_END_DECLS
