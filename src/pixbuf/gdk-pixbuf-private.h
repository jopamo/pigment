/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*- */
/* GdkPixbuf library - Private declarations
 *
 * Copyright (C) 1999 The Free Software Foundation
 *
 * Authors: Mark Crichton <crichton@gimp.org>
 *          Miguel de Icaza <miguel@gnu.org>
 *          Federico Mena-Quintero <federico@gimp.org>
 *          Havoc Pennington <hp@redhat.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef GDK_PIXBUF_PRIVATE_H
#define GDK_PIXBUF_PRIVATE_H

#include <stdio.h>
#include <math.h>
#include <string.h>

#include <glib-object.h>

#include "gdk-pixbuf-core.h"
#include "gdk-pixbuf-loader.h"
#include "gdk-pixbuf-io.h"

#define LOAD_BUFFER_SIZE 65536
#define SNIFF_BUFFER_SIZE 4096

typedef struct _GdkPixbufClass GdkPixbufClass;

/* Default fill color */
#define DEFAULT_FILL_COLOR 0x979899ff

typedef enum { STORAGE_UNINITIALIZED, STORAGE_PIXELS, STORAGE_BYTES } Storage;

typedef struct {
    /* The pixel array */
    guchar* pixels;

    /* Destroy notification function; it is supposed to free the pixel array */
    GdkPixbufDestroyNotify destroy_fn;

    /* User data for the destroy notification function */
    gpointer destroy_fn_data;
} Pixels;

typedef struct {
    GBytes* bytes;
} Bytes;

/* Private part of the GdkPixbuf structure */
struct _GdkPixbuf {
    GObject parent_instance;

    /* Color space */
    GdkColorspace colorspace;

    /* Number of channels, alpha included */
    int n_channels;

    /* Bits per channel */
    int bits_per_sample;

    /* Size */
    int width, height;

    /* Offset between rows */
    int rowstride;

    Storage storage;

    struct {
        Pixels pixels;
        Bytes bytes;
    } s;

    /* Do we have an alpha channel? */
    guint has_alpha : 1;
};

struct _GdkPixbufClass {
    GObjectClass parent_class;
};

static inline gboolean _gdk_pixbuf_offset_extent_valid(int offset, int extent, int limit) {
    return offset >= 0 && extent >= 0 && offset <= limit && extent <= limit - offset;
}

/* Plan an append without wrapping the required length or the growth hint. */
static inline gboolean _gdk_pixbuf_save_buffer_sizes(gsize len,
                                                     gsize capacity,
                                                     gsize count,
                                                     gsize* required,
                                                     gsize* next_capacity) {
    if (!g_size_checked_add(required, len, count))
        return FALSE;
    if (*required <= capacity)
        *next_capacity = capacity;
    else if (capacity <= G_MAXSIZE / 2)
        *next_capacity = MAX(*required, capacity * 2);
    else
        *next_capacity = *required;
    return TRUE;
}

static inline gboolean _gdk_pixbuf_pixel_data_size(int width,
                                                   int height,
                                                   int rowstride,
                                                   int channels,
                                                   int bits_per_sample,
                                                   gsize* size) {
    gsize bits_per_pixel, row_width, preceding_rows;

    if (width < 1 || height < 1 || rowstride < 1 || channels < 1 || bits_per_sample < 1)
        return FALSE;
    return g_size_checked_mul(&bits_per_pixel, (gsize)channels, (gsize)bits_per_sample) &&
           g_size_checked_add(&bits_per_pixel, bits_per_pixel, 7) &&
           g_size_checked_mul(&row_width, (gsize)width, bits_per_pixel / 8) && (gsize)rowstride >= row_width &&
           g_size_checked_mul(&preceding_rows, (gsize)(height - 1), (gsize)rowstride) &&
           g_size_checked_add(size, preceding_rows, row_width);
}

#ifdef GDK_PIXBUF_ENABLE_BACKEND

/* Used before emitting a pattern and after decoding it from the cache. */
static inline const char* _gdk_pixbuf_pattern_error(const GdkPixbufModulePattern* pattern) {
    if (!*pattern->prefix)
        return "empty pattern";
    if (pattern->mask) {
        size_t len = strlen(pattern->mask);
        if (len != strlen(pattern->prefix))
            return "mask length mismatch";
        if (strspn(pattern->mask, " !xzn*") != len)
            return "bad char in mask";
    }
    return NULL;
}

GdkPixbufModule* _gdk_pixbuf_get_module(guchar* buffer, guint size, const gchar* filename, GError** error);
GdkPixbufModule* _gdk_pixbuf_get_named_module(const char* name, GError** error);
gboolean _gdk_pixbuf_load_module(GdkPixbufModule* image_module, GError** error);

GdkPixbuf* _gdk_pixbuf_generic_image_load(GdkPixbufModule* image_module, FILE* f, GError** error);

GdkPixbufFormat* _gdk_pixbuf_get_format(GdkPixbufModule* image_module);

#endif /* GDK_PIXBUF_ENABLE_BACKEND */

GdkPixbuf* _gdk_pixbuf_new_from_resource_try_pixdata(const char* resource_path);
GdkPixbufLoader* _gdk_pixbuf_loader_new_with_filename(const char* filename);

#endif /* GDK_PIXBUF_PRIVATE_H */

#ifdef GDK_PIXBUF_RELOCATABLE

gchar* gdk_pixbuf_get_toplevel(void);

#endif /* GDK_PIXBUF_RELOCATABLE */
