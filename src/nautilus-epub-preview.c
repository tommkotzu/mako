/*
 * nautilus-epub-preview.c: an e-book's cover and details, and its text to read
 *
 * An EPUB is a zip of XHTML chapters, images and a package file (OPF)
 * listing them. The whole zip is read in the background (fonts and media
 * left out), the package file gives the title, authors and cover, and the
 * chapters become plain text only when reading is asked for: paragraphs
 * and headings, no styling or pictures.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-epub-preview.h"

#include <adwaita.h>
#include <archive.h>
#include <archive_entry.h>
#include <glib/gi18n.h>
#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#include "nautilus-file.h"

#define ENTRY_LIMIT (64 * 1024 * 1024)
#define BOOK_LIMIT (256 * 1024 * 1024)
#define TEXT_LIMIT (6 * 1024 * 1024)

#define XML_OPTIONS (XML_PARSE_RECOVER | XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING)
#define HTML_OPTIONS (HTML_PARSE_RECOVER | HTML_PARSE_NONET | HTML_PARSE_NOERROR | \
                      HTML_PARSE_NOWARNING | HTML_PARSE_NOIMPLIED)

/* ------------------------------------------------------------ The book */

typedef struct
{
    GHashTable *entries;    /* path in the zip -> GBytes */
    char *title;
    char *authors;
    char *publisher;
    char *date;
    char *language;
    char *description;
    GdkTexture *cover;
    GPtrArray *spine;       /* paths of the chapters, in reading order */
} Book;

static void
book_clear (gpointer data)
{
    Book *book = data;

    g_clear_pointer (&book->entries, g_hash_table_unref);
    g_free (book->title);
    g_free (book->authors);
    g_free (book->publisher);
    g_free (book->date);
    g_free (book->language);
    g_free (book->description);
    g_clear_object (&book->cover);
    g_clear_pointer (&book->spine, g_ptr_array_unref);
}

static Book *
book_ref (Book *book)
{
    return g_atomic_rc_box_acquire (book);
}

static void
book_unref (Book *book)
{
    g_atomic_rc_box_release_full (book, book_clear);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Book, book_unref)

typedef struct
{
    int kind;       /* 0 paragraph, 1–3 heading levels, 4 preformatted */
    char *text;
} Segment;

typedef struct
{
    GArray *segments;       /* Segment */
    GArray *chapters;       /* guint: index of each chapter's first segment */
    gboolean cut;
} Text;

static void
segment_clear (gpointer data)
{
    g_free (((Segment *) data)->text);
}

static void
text_free (Text *text)
{
    g_array_unref (text->segments);
    g_array_unref (text->chapters);
    g_free (text);
}

/* ------------------------------------------------------- Reading the zip */

static gboolean
is_left_out (const char *path)
{
    static const char *extensions[] =
    {
        ".ttf", ".otf", ".woff", ".woff2", ".mp3", ".mp4", ".m4a", ".m4v", ".ogg", ".webm", ".wav", ".aac",
    };
    g_autofree char *lower = g_ascii_strdown (path, -1);

    for (guint i = 0; i < G_N_ELEMENTS (extensions); i++)
    {
        if (g_str_has_suffix (lower, extensions[i]))
        {
            return TRUE;
        }
    }
    return FALSE;
}

static GHashTable *
read_zip (GFile         *location,
          GCancellable  *cancellable,
          GError       **error)
{
    g_autoptr (GHashTable) entries = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                            (GDestroyNotify) g_bytes_unref);
    g_autofree char *path = g_file_get_path (location);
    g_autoptr (GBytes) contents = NULL;
    struct archive *zip = archive_read_new ();
    struct archive_entry *entry;
    gsize total = 0;
    int status;

    archive_read_support_format_zip (zip);
    if (path != NULL)
    {
        status = archive_read_open_filename (zip, path, 64 * 1024);
    }
    else
    {
        contents = g_file_load_bytes (location, cancellable, NULL, error);
        if (contents == NULL)
        {
            archive_read_free (zip);
            return NULL;
        }
        status = archive_read_open_memory (zip, g_bytes_get_data (contents, NULL), g_bytes_get_size (contents));
    }
    if (status != ARCHIVE_OK)
    {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", archive_error_string (zip));
        archive_read_free (zip);
        return NULL;
    }

    while ((status = archive_read_next_header (zip, &entry)) == ARCHIVE_OK)
    {
        const char *name = archive_entry_pathname_utf8 (entry);

        if (g_cancellable_set_error_if_cancelled (cancellable, error))
        {
            archive_read_free (zip);
            return NULL;
        }
        if (name == NULL)
        {
            name = archive_entry_pathname (entry);
        }
        if (name == NULL || archive_entry_filetype (entry) != AE_IFREG || is_left_out (name))
        {
            continue;
        }
        while (name[0] == '/' || (name[0] == '.' && name[1] == '/'))
        {
            name += name[0] == '/' ? 1 : 2;
        }

        g_autoptr (GByteArray) data = g_byte_array_new ();
        guint8 buffer[64 * 1024];
        la_ssize_t got;

        while ((got = archive_read_data (zip, buffer, sizeof buffer)) > 0)
        {
            g_byte_array_append (data, buffer, got);
            if (data->len > ENTRY_LIMIT)
            {
                break;
            }
        }
        if (got < 0 || data->len > ENTRY_LIMIT)
        {
            continue;
        }
        total += data->len;
        if (total > BOOK_LIMIT)
        {
            break;
        }
        g_hash_table_insert (entries, g_strdup (name), g_byte_array_free_to_bytes (g_steal_pointer (&data)));
    }
    archive_read_free (zip);

    if (g_hash_table_size (entries) == 0)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _("This e-book can't be read."));
        return NULL;
    }
    return g_steal_pointer (&entries);
}

/* Where @href, relative to the folder @base, is in the zip. */
static char *
resolve (const char *base,
         const char *href)
{
    g_autofree char *bare = g_strndup (href, strcspn (href, "#?"));
    g_autofree char *unescaped = g_uri_unescape_string (bare, NULL);
    g_autofree char *joined = NULL;
    g_auto (GStrv) parts = NULL;
    g_autoptr (GPtrArray) kept = g_ptr_array_new ();
    const char *relative = unescaped != NULL ? unescaped : bare;

    if (relative[0] == '/')
    {
        joined = g_strdup (relative + 1);
    }
    else
    {
        joined = base != NULL && base[0] != '\0' ? g_strconcat (base, "/", relative, NULL) : g_strdup (relative);
    }

    parts = g_strsplit (joined, "/", -1);
    for (guint i = 0; parts[i] != NULL; i++)
    {
        if (parts[i][0] == '\0' || g_str_equal (parts[i], "."))
        {
            continue;
        }
        if (g_str_equal (parts[i], ".."))
        {
            if (kept->len > 0)
            {
                g_ptr_array_remove_index (kept, kept->len - 1);
            }
            continue;
        }
        g_ptr_array_add (kept, parts[i]);
    }
    g_ptr_array_add (kept, NULL);

    return g_strjoinv ("/", (char **) kept->pdata);
}

static GBytes *
lookup (GHashTable *entries,
        const char *path)
{
    GBytes *bytes = g_hash_table_lookup (entries, path);
    GHashTableIter iter;
    gpointer key, value;

    if (bytes != NULL)
    {
        return bytes;
    }
    /* Zips made on Windows don't always match the case of their links. */
    g_hash_table_iter_init (&iter, entries);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        if (g_ascii_strcasecmp (key, path) == 0)
        {
            return value;
        }
    }
    return NULL;
}

static char *
folder_of (const char *path)
{
    const char *slash = strrchr (path, '/');

    return slash != NULL ? g_strndup (path, slash - path) : g_strdup ("");
}

/* -------------------------------------------------------- The package */

static char *
prop (xmlNode    *node,
      const char *name)
{
    xmlChar *value = xmlGetProp (node, (const xmlChar *) name);
    char *copy = value != NULL ? g_strdup ((const char *) value) : NULL;

    xmlFree (value);
    return copy;
}

static char *
content_of (xmlNode *node)
{
    xmlChar *value = xmlNodeGetContent (node);
    g_autofree char *copy = value != NULL ? g_strdup ((const char *) value) : NULL;

    xmlFree (value);
    return copy != NULL ? g_strstrip (g_steal_pointer (&copy)) : NULL;
}

static gboolean
named (xmlNode    *node,
       const char *name)
{
    return node->type == XML_ELEMENT_NODE && g_ascii_strcasecmp ((const char *) node->name, name) == 0;
}

typedef struct
{
    char *href;
    char *media_type;
} Item;

static void
item_free (Item *item)
{
    g_free (item->href);
    g_free (item->media_type);
    g_free (item);
}

typedef struct
{
    const char *base;
    GPtrArray *authors;
    GHashTable *manifest;   /* id -> Item */
    GPtrArray *spine_ids;
    char *cover_href;       /* from the manifest's properties */
    char *cover_id;         /* from <meta name="cover"> */
    char *cover_page;       /* from the guide */
} Package;

static void
read_package (xmlNode *node,
              Book    *book,
              Package *package)
{
    for (; node != NULL; node = node->next)
    {
        if (node->type != XML_ELEMENT_NODE)
        {
            continue;
        }

        if (named (node, "title") && book->title == NULL)
        {
            book->title = content_of (node);
        }
        else if (named (node, "creator"))
        {
            char *author = content_of (node);

            if (author != NULL && author[0] != '\0')
            {
                g_ptr_array_add (package->authors, author);
            }
            else
            {
                g_free (author);
            }
        }
        else if (named (node, "publisher") && book->publisher == NULL)
        {
            book->publisher = content_of (node);
        }
        else if (named (node, "date") && book->date == NULL)
        {
            book->date = content_of (node);
        }
        else if (named (node, "language") && book->language == NULL)
        {
            book->language = content_of (node);
        }
        else if (named (node, "description") && book->description == NULL)
        {
            book->description = content_of (node);
        }
        else if (named (node, "meta"))
        {
            g_autofree char *name = prop (node, "name");

            if (g_strcmp0 (name, "cover") == 0 && package->cover_id == NULL)
            {
                package->cover_id = prop (node, "content");
            }
        }
        else if (named (node, "item"))
        {
            g_autofree char *id = prop (node, "id");
            g_autofree char *href = prop (node, "href");
            g_autofree char *properties = prop (node, "properties");

            if (id != NULL && href != NULL)
            {
                Item *item = g_new0 (Item, 1);

                item->href = resolve (package->base, href);
                item->media_type = prop (node, "media-type");
                if (properties != NULL && strstr (properties, "cover-image") != NULL && package->cover_href == NULL)
                {
                    package->cover_href = g_strdup (item->href);
                }
                g_hash_table_replace (package->manifest, g_steal_pointer (&id), item);
            }
        }
        else if (named (node, "itemref"))
        {
            char *idref = prop (node, "idref");

            if (idref != NULL)
            {
                g_ptr_array_add (package->spine_ids, idref);
            }
        }
        else if (named (node, "reference"))
        {
            g_autofree char *type = prop (node, "type");
            g_autofree char *href = prop (node, "href");

            if (g_strcmp0 (type, "cover") == 0 && href != NULL && package->cover_page == NULL)
            {
                package->cover_page = resolve (package->base, href);
            }
        }

        read_package (node->children, book, package);
    }
}

/* The first picture on a page, for covers that are a page with one. */
static char *
first_image (xmlNode    *node,
             const char *base)
{
    for (; node != NULL; node = node->next)
    {
        if (node->type == XML_ELEMENT_NODE)
        {
            g_autofree char *src = NULL;

            if (named (node, "img"))
            {
                src = prop (node, "src");
            }
            else if (named (node, "image") || named (node, "svg:image"))
            {
                src = prop (node, "href");
                if (src == NULL)
                {
                    src = prop (node, "xlink:href");
                }
            }
            if (src != NULL)
            {
                return resolve (base, src);
            }

            char *found = first_image (node->children, base);

            if (found != NULL)
            {
                return found;
            }
        }
    }
    return NULL;
}

static htmlDocPtr
parse_page (GBytes     *bytes,
            const char *path)
{
    gsize size;
    const char *data = g_bytes_get_data (bytes, &size);

    return htmlReadMemory (data, size, path, "UTF-8", HTML_OPTIONS);
}

/* Plain text from markup, for descriptions written in HTML. */
static char *
strip_markup (const char *text)
{
    if (text == NULL || strchr (text, '<') == NULL)
    {
        return g_strdup (text);
    }

    htmlDocPtr doc = htmlReadMemory (text, strlen (text), NULL, "UTF-8", HTML_OPTIONS);
    xmlNode *root = doc != NULL ? xmlDocGetRootElement (doc) : NULL;
    char *plain = root != NULL ? content_of (root) : g_strdup (text);

    if (doc != NULL)
    {
        xmlFreeDoc (doc);
    }
    return plain;
}

static GdkTexture *
load_cover (Book    *book,
            Package *package)
{
    g_autofree char *path = NULL;
    GBytes *bytes;
    Item *item;

    if (package->cover_href != NULL)
    {
        path = g_strdup (package->cover_href);
    }
    else if (package->cover_id != NULL)
    {
        item = g_hash_table_lookup (package->manifest, package->cover_id);
        path = item != NULL ? g_strdup (item->href) : resolve (package->base, package->cover_id);
    }

    if ((path == NULL || lookup (book->entries, path) == NULL) && package->cover_page != NULL &&
        (bytes = lookup (book->entries, package->cover_page)) != NULL)
    {
        htmlDocPtr doc = parse_page (bytes, package->cover_page);
        g_autofree char *base = folder_of (package->cover_page);

        if (doc != NULL)
        {
            g_free (path);
            path = first_image (xmlDocGetRootElement (doc), base);
            xmlFreeDoc (doc);
        }
    }

    if (path == NULL || lookup (book->entries, path) == NULL)
    {
        GHashTableIter iter;
        gpointer id;

        g_clear_pointer (&path, g_free);
        g_hash_table_iter_init (&iter, package->manifest);
        while (g_hash_table_iter_next (&iter, &id, (gpointer *) &item))
        {
            g_autofree char *lower_id = g_ascii_strdown (id, -1);
            g_autofree char *lower_href = g_ascii_strdown (item->href, -1);

            if (g_str_has_prefix (item->media_type != NULL ? item->media_type : "", "image/") &&
                (strstr (lower_id, "cover") != NULL || strstr (lower_href, "cover") != NULL))
            {
                path = g_strdup (item->href);
                break;
            }
        }
    }

    bytes = path != NULL ? lookup (book->entries, path) : NULL;
    return bytes != NULL ? gdk_texture_new_from_bytes (bytes, NULL) : NULL;
}

static void
load_book (GTask        *task,
           gpointer      source,
           gpointer      task_data,
           GCancellable *cancellable)
{
    g_autoptr (GError) error = NULL;
    g_autoptr (Book) book = g_atomic_rc_box_new0 (Book);
    g_autofree char *opf_path = NULL;
    g_autofree char *base = NULL;
    GBytes *bytes;

    book->entries = read_zip (task_data, cancellable, &error);
    if (book->entries == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    bytes = lookup (book->entries, "META-INF/container.xml");
    if (bytes != NULL)
    {
        xmlDocPtr doc = xmlReadMemory (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes),
                                       "container.xml", NULL, XML_OPTIONS);
        g_autoptr (GQueue) queue = g_queue_new ();

        if (doc != NULL)
        {
            g_queue_push_tail (queue, xmlDocGetRootElement (doc));
        }
        while (!g_queue_is_empty (queue) && opf_path == NULL)
        {
            for (xmlNode *node = g_queue_pop_head (queue); node != NULL; node = node->next)
            {
                if (named (node, "rootfile"))
                {
                    g_autofree char *full_path = prop (node, "full-path");

                    if (full_path != NULL)
                    {
                        opf_path = resolve (NULL, full_path);
                        break;
                    }
                }
                if (node->children != NULL)
                {
                    g_queue_push_tail (queue, node->children);
                }
            }
        }
        if (doc != NULL)
        {
            xmlFreeDoc (doc);
        }
    }
    if (opf_path == NULL || lookup (book->entries, opf_path) == NULL)
    {
        GHashTableIter iter;
        gpointer key;

        g_clear_pointer (&opf_path, g_free);
        g_hash_table_iter_init (&iter, book->entries);
        while (g_hash_table_iter_next (&iter, &key, NULL))
        {
            if (g_str_has_suffix (key, ".opf"))
            {
                opf_path = g_strdup (key);
                break;
            }
        }
    }
    if (opf_path == NULL)
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _("This e-book can't be read."));
        return;
    }

    bytes = lookup (book->entries, opf_path);
    base = folder_of (opf_path);

    xmlDocPtr doc = xmlReadMemory (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes),
                                   opf_path, NULL, XML_OPTIONS);
    g_autoptr (GPtrArray) authors = g_ptr_array_new_with_free_func (g_free);
    g_autoptr (GHashTable) manifest = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                             (GDestroyNotify) item_free);
    g_autoptr (GPtrArray) spine_ids = g_ptr_array_new_with_free_func (g_free);
    Package package = { base, authors, manifest, spine_ids, NULL, NULL, NULL };

    if (doc != NULL)
    {
        read_package (xmlDocGetRootElement (doc), book, &package);
        xmlFreeDoc (doc);
    }

    if (authors->len > 0)
    {
        g_ptr_array_add (authors, NULL);
        book->authors = g_strjoinv (", ", (char **) authors->pdata);
    }
    if (book->description != NULL)
    {
        g_autofree char *raw = g_steal_pointer (&book->description);

        book->description = strip_markup (raw);
    }

    book->spine = g_ptr_array_new_with_free_func (g_free);
    for (guint i = 0; i < spine_ids->len; i++)
    {
        Item *item = g_hash_table_lookup (manifest, spine_ids->pdata[i]);

        if (item != NULL)
        {
            g_ptr_array_add (book->spine, g_strdup (item->href));
        }
    }

    book->cover = load_cover (book, &package);
    g_free (package.cover_href);
    g_free (package.cover_id);
    g_free (package.cover_page);

    g_task_return_pointer (task, g_steal_pointer (&book), (GDestroyNotify) book_unref);
}

/* --------------------------------------------------------- The text */

typedef struct
{
    GArray *segments;
    GString *line;
    gsize total;
    int kind;
    gboolean pre;
} Walk;

static gboolean
is_block (const char *name)
{
    static const char *blocks[] =
    {
        "p", "div", "section", "article", "aside", "header", "footer", "main", "nav", "blockquote",
        "li", "ul", "ol", "dl", "dt", "dd", "table", "tr", "caption", "figure", "figcaption",
        "h1", "h2", "h3", "h4", "h5", "h6", "pre", "hr", "address", "body", "center",
    };

    for (guint i = 0; i < G_N_ELEMENTS (blocks); i++)
    {
        if (g_ascii_strcasecmp (name, blocks[i]) == 0)
        {
            return TRUE;
        }
    }
    return FALSE;
}

static void
flush (Walk *walk)
{
    GString *line = walk->line;

    while (line->len > 0 && g_ascii_isspace (line->str[line->len - 1]))
    {
        g_string_truncate (line, line->len - 1);
    }
    if (line->len > 0)
    {
        Segment segment = { walk->pre ? 4 : walk->kind, g_strndup (line->str, line->len) };

        g_array_append_val (walk->segments, segment);
        walk->total += line->len;
    }
    g_string_truncate (line, 0);
}

static void
add_text (Walk       *walk,
          const char *text)
{
    for (const char *p = text; *p != '\0'; p++)
    {
        if (walk->pre)
        {
            g_string_append_c (walk->line, *p);
        }
        else if (g_ascii_isspace (*p))
        {
            if (walk->line->len > 0 && walk->line->str[walk->line->len - 1] != ' ' &&
                walk->line->str[walk->line->len - 1] != '\n')
            {
                g_string_append_c (walk->line, ' ');
            }
        }
        else
        {
            g_string_append_c (walk->line, *p);
        }
    }
}

static void
walk_page (xmlNode *node,
           Walk    *walk)
{
    for (; node != NULL && walk->total < TEXT_LIMIT; node = node->next)
    {
        if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE)
        {
            if (node->content != NULL)
            {
                add_text (walk, (const char *) node->content);
            }
            continue;
        }
        if (node->type != XML_ELEMENT_NODE)
        {
            continue;
        }

        const char *name = (const char *) node->name;

        if (named (node, "head") || named (node, "script") || named (node, "style") ||
            named (node, "template") || named (node, "svg"))
        {
            continue;
        }
        if (named (node, "br"))
        {
            while (walk->line->len > 0 && walk->line->str[walk->line->len - 1] == ' ')
            {
                g_string_truncate (walk->line, walk->line->len - 1);
            }
            if (walk->line->len > 0)
            {
                g_string_append_c (walk->line, '\n');
            }
            continue;
        }
        if (!is_block (name))
        {
            walk_page (node->children, walk);
            continue;
        }

        int kind = walk->kind;
        gboolean pre = walk->pre;

        flush (walk);
        if (g_ascii_tolower (name[0]) == 'h' && name[1] >= '1' && name[1] <= '6' && name[2] == '\0')
        {
            walk->kind = MIN (name[1] - '0', 3);
        }
        if (named (node, "pre"))
        {
            walk->pre = TRUE;
        }
        walk_page (node->children, walk);
        flush (walk);
        walk->kind = kind;
        walk->pre = pre;
    }
}

static void
load_text (GTask        *task,
           gpointer      source,
           gpointer      task_data,
           GCancellable *cancellable)
{
    Book *book = task_data;
    Text *text = g_new0 (Text, 1);
    g_autoptr (GString) line = g_string_new (NULL);
    Walk walk = { NULL, line, 0, 0, FALSE };

    text->segments = g_array_new (FALSE, FALSE, sizeof (Segment));
    g_array_set_clear_func (text->segments, segment_clear);
    text->chapters = g_array_new (FALSE, FALSE, sizeof (guint));
    walk.segments = text->segments;

    for (guint i = 0; i < book->spine->len && walk.total < TEXT_LIMIT; i++)
    {
        const char *path = book->spine->pdata[i];
        GBytes *bytes = lookup (book->entries, path);
        guint start = text->segments->len;

        if (g_cancellable_is_cancelled (cancellable))
        {
            text_free (text);
            g_task_return_error_if_cancelled (task);
            return;
        }
        if (bytes == NULL)
        {
            continue;
        }

        htmlDocPtr doc = parse_page (bytes, path);

        if (doc == NULL)
        {
            continue;
        }
        walk.kind = 0;
        walk.pre = FALSE;
        walk_page (xmlDocGetRootElement (doc), &walk);
        flush (&walk);
        xmlFreeDoc (doc);

        if (text->segments->len > start)
        {
            g_array_append_val (text->chapters, start);
        }
    }
    text->cut = walk.total >= TEXT_LIMIT;

    g_task_return_pointer (task, text, (GDestroyNotify) text_free);
}

/* ---------------------------------------------------------- The widget */

struct _NautilusEpubPreview
{
    GtkWidget parent_instance;

    GtkStack *stack;
    GtkPicture *cover;
    GtkLabel *title;
    GtkLabel *authors;
    GtkLabel *details;
    GtkLabel *description;
    GtkWidget *read_button;
    GtkScrolledWindow *scroller;
    GtkTextView *view;
    GtkLabel *position;

    Book *book;
    char *file_details;
    GPtrArray *chapter_marks;   /* GtkTextMark */
    GCancellable *cancellable;
    gboolean text_loading;
    gboolean text_loaded;
};

G_DEFINE_TYPE (NautilusEpubPreview, nautilus_epub_preview, GTK_TYPE_WIDGET)

gboolean
nautilus_epub_preview_handles (const char *mime_type)
{
    return mime_type != NULL && g_content_type_is_a (mime_type, "application/epub+zip");
}

static void
set_label (GtkLabel   *label,
           const char *text)
{
    gtk_label_set_text (label, text != NULL ? text : "");
    gtk_widget_set_visible (GTK_WIDGET (label), text != NULL && text[0] != '\0');
}

static void
show_cover_page (NautilusEpubPreview *self)
{
    Book *book = self->book;
    g_autoptr (GPtrArray) parts = g_ptr_array_new ();
    g_autofree char *year = NULL;
    g_autofree char *language = NULL;
    g_autofree char *sections = NULL;
    g_autofree char *details = NULL;

    if (book->publisher != NULL && book->publisher[0] != '\0')
    {
        g_ptr_array_add (parts, book->publisher);
    }
    if (book->date != NULL && strlen (book->date) >= 4 && g_ascii_isdigit (book->date[0]))
    {
        year = g_strndup (book->date, 4);
        g_ptr_array_add (parts, year);
    }
    if (book->language != NULL && book->language[0] != '\0')
    {
        language = g_ascii_strup (book->language, -1);
        g_ptr_array_add (parts, language);
    }
    if (book->spine->len > 0)
    {
        sections = g_strdup_printf (ngettext ("%u section", "%u sections", book->spine->len),
                                    book->spine->len);
        g_ptr_array_add (parts, sections);
    }
    if (self->file_details != NULL)
    {
        g_ptr_array_add (parts, self->file_details);
    }
    g_ptr_array_add (parts, NULL);
    details = g_strjoinv ("  ·  ", (char **) parts->pdata);
    if (book->title != NULL && book->title[0] != '\0')
    {
        set_label (self->title, book->title);
    }
    set_label (self->authors, book->authors);
    set_label (self->details, details);
    set_label (self->description, book->description);
    gtk_picture_set_paintable (self->cover, GDK_PAINTABLE (book->cover));
    gtk_widget_set_visible (GTK_WIDGET (self->cover), book->cover != NULL);
    gtk_widget_set_visible (self->read_button, book->spine->len > 0);
}

static void
update_position (NautilusEpubPreview *self)
{
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (self->scroller);
    double value = gtk_adjustment_get_value (adjustment);
    double range = gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment);
    GtkTextIter iter;
    guint chapter = 0;
    int offset;

    if (!self->text_loaded)
    {
        gtk_label_set_text (self->position, self->text_loading ? _("Loading…") : "");
        return;
    }
    if (self->chapter_marks->len == 0)
    {
        gtk_label_set_text (self->position, _("No text"));
        return;
    }

    gtk_text_view_get_line_at_y (self->view, &iter, (int) value + 1, NULL);
    offset = gtk_text_iter_get_offset (&iter);
    for (guint i = 0; i < self->chapter_marks->len; i++)
    {
        GtkTextIter start;

        gtk_text_buffer_get_iter_at_mark (gtk_text_view_get_buffer (self->view), &start,
                                          self->chapter_marks->pdata[i]);
        if (gtk_text_iter_get_offset (&start) > offset)
        {
            break;
        }
        chapter = i;
    }

    g_autofree char *text = g_strdup_printf (_("Section %u of %u  ·  %d%%"), chapter + 1,
                                             self->chapter_marks->len,
                                             range > 0 ? (int) (100 * value / range + 0.5) : 100);

    gtk_label_set_text (self->position, text);
}

static void
on_text_loaded (GObject      *source,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autoptr (GError) error = NULL;
    Text *text = g_task_propagate_pointer (G_TASK (result), &error);

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        return;
    }

    NautilusEpubPreview *self = user_data;
    GtkTextBuffer *buffer = gtk_text_view_get_buffer (self->view);
    static const char *tags[] = { "paragraph", "heading-1", "heading-2", "heading-3", "preformatted" };
    GtkTextIter end;
    guint next_chapter = 0;

    self->text_loading = FALSE;
    self->text_loaded = TRUE;
    gtk_text_buffer_set_text (buffer, "", -1);
    if (text == NULL)
    {
        gtk_text_buffer_set_text (buffer, error->message, -1);
        update_position (self);
        return;
    }

    for (guint i = 0; i < text->segments->len; i++)
    {
        Segment *segment = &g_array_index (text->segments, Segment, i);
        gboolean starts_chapter = next_chapter < text->chapters->len &&
                                  g_array_index (text->chapters, guint, next_chapter) == i;
        int start;
        GtkTextIter from;

        gtk_text_buffer_get_end_iter (buffer, &end);
        if (i > 0)
        {
            gtk_text_buffer_insert (buffer, &end, "\n", 1);
        }
        start = gtk_text_iter_get_offset (&end);
        gtk_text_buffer_insert_with_tags_by_name (buffer, &end, segment->text, -1, tags[segment->kind],
                                                  starts_chapter && i > 0 ? "chapter" : NULL, NULL);
        if (starts_chapter)
        {
            gtk_text_buffer_get_iter_at_offset (buffer, &from, start);
            g_ptr_array_add (self->chapter_marks, gtk_text_buffer_create_mark (buffer, NULL, &from, TRUE));
            next_chapter++;
        }
    }
    if (text->cut)
    {
        gtk_text_buffer_get_end_iter (buffer, &end);
        gtk_text_buffer_insert_with_tags_by_name (buffer, &end, "\n\n", -1, "paragraph", NULL);
        gtk_text_buffer_insert_with_tags_by_name (buffer, &end, _("The rest of the book is left out of the preview."),
                                                  -1, "note", NULL);
    }
    gtk_text_buffer_get_start_iter (buffer, &end);
    gtk_text_buffer_place_cursor (buffer, &end);
    text_free (text);
    update_position (self);
}

static void
start_text (NautilusEpubPreview *self)
{
    g_autoptr (GTask) task = NULL;

    if (self->book == NULL || self->text_loading || self->text_loaded)
    {
        return;
    }
    self->text_loading = TRUE;
    task = g_task_new (NULL, self->cancellable, on_text_loaded, self);
    g_task_set_task_data (task, book_ref (self->book), (GDestroyNotify) book_unref);
    g_task_run_in_thread (task, load_text);
    update_position (self);
}

static void
on_book_loaded (GObject      *source,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autoptr (GError) error = NULL;
    Book *book = g_task_propagate_pointer (G_TASK (result), &error);

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        return;
    }

    NautilusEpubPreview *self = user_data;

    if (book == NULL)
    {
        set_label (self->description, error->message);
        return;
    }
    self->book = book;
    show_cover_page (self);
}

void
nautilus_epub_preview_set_file (NautilusEpubPreview *self,
                                NautilusFile        *file)
{
    g_cancellable_cancel (self->cancellable);
    g_clear_object (&self->cancellable);
    g_clear_pointer (&self->book, book_unref);
    g_clear_pointer (&self->file_details, g_free);
    g_ptr_array_set_size (self->chapter_marks, 0);
    self->text_loading = FALSE;
    self->text_loaded = FALSE;

    gtk_text_buffer_set_text (gtk_text_view_get_buffer (self->view), "", -1);
    gtk_picture_set_paintable (self->cover, NULL);
    gtk_widget_set_visible (GTK_WIDGET (self->cover), FALSE);
    gtk_widget_set_visible (self->read_button, FALSE);
    set_label (self->authors, NULL);
    set_label (self->details, NULL);
    set_label (self->description, NULL);
    gtk_stack_set_visible_child_name (self->stack, "cover");

    if (file == NULL)
    {
        set_label (self->title, NULL);
        return;
    }

    g_autoptr (GFile) location = nautilus_file_get_location (file);
    g_autoptr (GTask) task = NULL;

    self->file_details = g_format_size (nautilus_file_get_size (file));
    set_label (self->title, nautilus_file_get_display_name (file));
    self->cancellable = g_cancellable_new ();
    task = g_task_new (NULL, self->cancellable, on_book_loaded, self);
    g_task_set_task_data (task, g_object_ref (location), g_object_unref);
    g_task_run_in_thread (task, load_book);
}

gboolean
nautilus_epub_preview_is_reading (NautilusEpubPreview *self)
{
    return g_strcmp0 (gtk_stack_get_visible_child_name (self->stack), "read") == 0;
}

void
nautilus_epub_preview_toggle_read (NautilusEpubPreview *self)
{
    if (nautilus_epub_preview_is_reading (self))
    {
        gtk_stack_set_visible_child_name (self->stack, "cover");
        return;
    }
    if (self->book == NULL || self->book->spine->len == 0)
    {
        return;
    }
    start_text (self);
    gtk_stack_set_visible_child_name (self->stack, "read");
}

void
nautilus_epub_preview_scroll (NautilusEpubPreview *self,
                              double               dy)
{
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (self->scroller);

    gtk_adjustment_set_value (adjustment, gtk_adjustment_get_value (adjustment) + dy);
}

void
nautilus_epub_preview_page (NautilusEpubPreview *self,
                            int                  screens)
{
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (self->scroller);

    nautilus_epub_preview_scroll (self, screens * gtk_adjustment_get_page_size (adjustment) * 0.9);
}

void
nautilus_epub_preview_chapter (NautilusEpubPreview *self,
                               int                  chapters)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer (self->view);
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (self->scroller);
    GtkTextIter iter, start;
    int offset, current = -1, target;

    if (self->chapter_marks->len == 0)
    {
        return;
    }

    gtk_text_view_get_line_at_y (self->view, &iter, (int) gtk_adjustment_get_value (adjustment) + 1, NULL);
    offset = gtk_text_iter_get_offset (&iter);
    for (guint i = 0; i < self->chapter_marks->len; i++)
    {
        gtk_text_buffer_get_iter_at_mark (buffer, &start, self->chapter_marks->pdata[i]);
        if (gtk_text_iter_get_offset (&start) > offset)
        {
            break;
        }
        current = i;
    }

    target = current + chapters;
    if (chapters < 0 && current >= 0)
    {
        /* Back to the start of this one first, unless already there. */
        gtk_text_buffer_get_iter_at_mark (buffer, &start, self->chapter_marks->pdata[current]);
        if (gtk_text_iter_get_line (&iter) > gtk_text_iter_get_line (&start))
        {
            target = current;
        }
    }
    target = CLAMP (target, 0, (int) self->chapter_marks->len - 1);
    gtk_text_view_scroll_to_mark (self->view, self->chapter_marks->pdata[target], 0, TRUE, 0, 0);
}

static void
on_back (NautilusEpubPreview *self)
{
    gtk_stack_set_visible_child_name (self->stack, "cover");
}

static GtkWidget *
make_label (const char *css_class,
            int         lines)
{
    GtkWidget *label = gtk_label_new (NULL);

    gtk_label_set_wrap (GTK_LABEL (label), TRUE);
    gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_label_set_selectable (GTK_LABEL (label), FALSE);
    if (lines > 0)
    {
        gtk_label_set_lines (GTK_LABEL (label), lines);
        gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
    }
    if (css_class != NULL)
    {
        gtk_widget_add_css_class (label, css_class);
    }
    return label;
}

static void
nautilus_epub_preview_init (NautilusEpubPreview *self)
{
    GtkWidget *clamp, *row, *info, *read, *bar, *button, *clamp_scrollable;
    GtkTextBuffer *buffer;

    self->chapter_marks = g_ptr_array_new ();
    self->stack = GTK_STACK (gtk_stack_new ());
    gtk_widget_set_parent (GTK_WIDGET (self->stack), GTK_WIDGET (self));

    /* The cover, and what the book says about itself */
    row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 36);
    gtk_box_set_homogeneous (GTK_BOX (row), TRUE);
    gtk_widget_set_margin_top (row, 24);
    gtk_widget_set_margin_bottom (row, 24);
    gtk_widget_set_margin_start (row, 24);
    gtk_widget_set_margin_end (row, 24);

    self->cover = GTK_PICTURE (gtk_picture_new ());
    gtk_picture_set_content_fit (self->cover, GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_hexpand (GTK_WIDGET (self->cover), TRUE);
    gtk_widget_set_vexpand (GTK_WIDGET (self->cover), TRUE);
    gtk_widget_add_css_class (GTK_WIDGET (self->cover), "epub-cover");
    gtk_box_append (GTK_BOX (row), GTK_WIDGET (self->cover));

    info = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_valign (info, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand (info, TRUE);
    self->title = GTK_LABEL (make_label ("title-1", 4));
    gtk_box_append (GTK_BOX (info), GTK_WIDGET (self->title));
    self->authors = GTK_LABEL (make_label ("title-3", 2));
    gtk_box_append (GTK_BOX (info), GTK_WIDGET (self->authors));
    self->details = GTK_LABEL (make_label ("dim-label", 2));
    gtk_box_append (GTK_BOX (info), GTK_WIDGET (self->details));
    self->description = GTK_LABEL (make_label (NULL, 12));
    gtk_widget_set_margin_top (GTK_WIDGET (self->description), 8);
    gtk_box_append (GTK_BOX (info), GTK_WIDGET (self->description));

    self->read_button = gtk_button_new_with_mnemonic (_("_Read"));
    gtk_widget_set_tooltip_text (self->read_button, _("Read the text (R)"));
    gtk_widget_add_css_class (self->read_button, "pill");
    gtk_widget_add_css_class (self->read_button, "suggested-action");
    gtk_widget_set_halign (self->read_button, GTK_ALIGN_START);
    gtk_widget_set_margin_top (self->read_button, 16);
    gtk_widget_set_focusable (self->read_button, FALSE);
    g_signal_connect_swapped (self->read_button, "clicked", G_CALLBACK (nautilus_epub_preview_toggle_read), self);
    gtk_box_append (GTK_BOX (info), self->read_button);
    gtk_box_append (GTK_BOX (row), info);

    clamp = adw_clamp_new ();
    adw_clamp_set_maximum_size (ADW_CLAMP (clamp), 1100);
    adw_clamp_set_child (ADW_CLAMP (clamp), row);
    gtk_stack_add_named (self->stack, clamp, "cover");

    /* The text */
    read = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);

    self->view = GTK_TEXT_VIEW (gtk_text_view_new ());
    gtk_text_view_set_editable (self->view, FALSE);
    gtk_text_view_set_cursor_visible (self->view, FALSE);
    gtk_text_view_set_wrap_mode (self->view, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_pixels_inside_wrap (self->view, 3);
    gtk_text_view_set_top_margin (self->view, 32);
    gtk_text_view_set_bottom_margin (self->view, 48);
    gtk_text_view_set_left_margin (self->view, 24);
    gtk_text_view_set_right_margin (self->view, 24);
    gtk_widget_set_focusable (GTK_WIDGET (self->view), FALSE);
    gtk_widget_add_css_class (GTK_WIDGET (self->view), "epub-text");

    buffer = gtk_text_view_get_buffer (self->view);
    gtk_text_buffer_create_tag (buffer, "paragraph", "pixels-below-lines", 12, NULL);
    gtk_text_buffer_create_tag (buffer, "heading-1", "scale", 1.6, "weight", PANGO_WEIGHT_BOLD,
                                "pixels-above-lines", 16, "pixels-below-lines", 16, NULL);
    gtk_text_buffer_create_tag (buffer, "heading-2", "scale", 1.35, "weight", PANGO_WEIGHT_BOLD,
                                "pixels-above-lines", 12, "pixels-below-lines", 12, NULL);
    gtk_text_buffer_create_tag (buffer, "heading-3", "scale", 1.15, "weight", PANGO_WEIGHT_BOLD,
                                "pixels-above-lines", 8, "pixels-below-lines", 10, NULL);
    gtk_text_buffer_create_tag (buffer, "preformatted", "family", "monospace", "wrap-mode", GTK_WRAP_NONE,
                                "pixels-below-lines", 12, NULL);
    gtk_text_buffer_create_tag (buffer, "chapter", "pixels-above-lines", 64, NULL);
    gtk_text_buffer_create_tag (buffer, "note", "style", PANGO_STYLE_ITALIC, "foreground-rgba",
                                &(GdkRGBA){ 0.5, 0.5, 0.5, 1 }, NULL);

    clamp_scrollable = adw_clamp_scrollable_new ();
    adw_clamp_scrollable_set_maximum_size (ADW_CLAMP_SCROLLABLE (clamp_scrollable), 760);
    adw_clamp_scrollable_set_tightening_threshold (ADW_CLAMP_SCROLLABLE (clamp_scrollable), 600);
    adw_clamp_scrollable_set_child (ADW_CLAMP_SCROLLABLE (clamp_scrollable), GTK_WIDGET (self->view));

    self->scroller = GTK_SCROLLED_WINDOW (gtk_scrolled_window_new ());
    gtk_scrolled_window_set_policy (self->scroller, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child (self->scroller, clamp_scrollable);
    gtk_widget_set_vexpand (GTK_WIDGET (self->scroller), TRUE);
    gtk_widget_add_css_class (GTK_WIDGET (self->scroller), "view");
    g_signal_connect_swapped (gtk_scrolled_window_get_vadjustment (self->scroller), "value-changed",
                              G_CALLBACK (update_position), self);
    g_signal_connect_swapped (gtk_scrolled_window_get_vadjustment (self->scroller), "changed",
                              G_CALLBACK (update_position), self);
    gtk_box_append (GTK_BOX (read), GTK_WIDGET (self->scroller));

    bar = gtk_center_box_new ();
    gtk_widget_add_css_class (bar, "epub-bar");
    button = gtk_button_new_from_icon_name ("go-previous-symbolic");
    gtk_widget_set_tooltip_text (button, _("Back to the cover (R)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focusable (button, FALSE);
    g_signal_connect_swapped (button, "clicked", G_CALLBACK (on_back), self);
    gtk_center_box_set_start_widget (GTK_CENTER_BOX (bar), button);
    self->position = GTK_LABEL (gtk_label_new (NULL));
    gtk_widget_add_css_class (GTK_WIDGET (self->position), "dim-label");
    gtk_widget_add_css_class (GTK_WIDGET (self->position), "numeric");
    gtk_center_box_set_center_widget (GTK_CENTER_BOX (bar), GTK_WIDGET (self->position));
    gtk_box_append (GTK_BOX (read), bar);

    gtk_stack_add_named (self->stack, read, "read");
    gtk_stack_set_visible_child_name (self->stack, "cover");
}

static void
nautilus_epub_preview_dispose (GObject *object)
{
    NautilusEpubPreview *self = NAUTILUS_EPUB_PREVIEW (object);

    g_cancellable_cancel (self->cancellable);
    g_clear_object (&self->cancellable);
    g_clear_pointer (&self->book, book_unref);
    g_clear_pointer (&self->file_details, g_free);
    g_clear_pointer (&self->chapter_marks, g_ptr_array_unref);
    if (self->stack != NULL)
    {
        gtk_widget_unparent (GTK_WIDGET (self->stack));
        self->stack = NULL;
    }

    G_OBJECT_CLASS (nautilus_epub_preview_parent_class)->dispose (object);
}

static void
nautilus_epub_preview_class_init (NautilusEpubPreviewClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = nautilus_epub_preview_dispose;
    gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
    gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "nautilus-epub-preview");
}

GtkWidget *
nautilus_epub_preview_new (void)
{
    return g_object_new (NAUTILUS_TYPE_EPUB_PREVIEW, NULL);
}
