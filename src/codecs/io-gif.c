/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*- */
/* GdkPixbuf library - GIF image loader
 *
 * Copyright (C) 1999 Mark Crichton
 * Copyright (C) 1999 The Free Software Foundation
 *
 * Authors: Jonathan Blandford <jrb@redhat.com>
 *          Adapted from the gimp gif filter written by Adam Moss <adam@gimp.org>
 *          Gimp work based on earlier work.
 *          Permission to relicense under the LGPL obtained.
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

/* This loader is very hairy code.
 *
 * The main loop was not designed for incremental loading, so when it was hacked
 * in it got a bit messy.  Basically, every function is written to expect a failed
 * read_gif, and lets you call it again assuming that the bytes are there.
 *
 * Return vals.
 * Unless otherwise specified, these are the return vals for most functions:
 *
 *  0 -> success
 * -1 -> more bytes needed.
 * -2 -> failure; abort the load
 * -3 -> control needs to be passed back to the main loop
 *        \_ (most of the time returning 0 will get this, but not always)
 *
 * >1 -> for functions that get a guchar, the char will be returned.
 *
 * -jrb (11/03/1999)
 */

/*
 * If you have any images that crash this code, please, please let me know and
 * send them to me.
 *                                            <jrb@redhat.com>
 */

#include "config.h"
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "gdk-pixbuf-io.h"
#include "io-gif-animation.h"

#define INTERLACE 0x40
#define LOCALCOLORMAP 0x80
#define BitSet(byte, bit) (((byte) & (bit)) == (bit))
#define LM_to_uint(a, b) (((b) << 8) | (a))

/* Possible states we can be in. */
enum {
    GIF_START,
    GIF_GET_COLORMAP,
    GIF_GET_NEXT_STEP,
    GIF_GET_FRAME_INFO,
    GIF_GET_EXTENSION,
    GIF_PREPARE_LZW,
    GIF_GET_LZW,
    GIF_DONE
};

typedef enum { EXT_LABEL, EXT_CONTROL, EXT_APPLICATION, EXT_LOOP, EXT_SKIP } GifExtensionPhase;

typedef struct _GifContext GifContext;
struct _GifContext {
    int state; /* really only relevant for progressive loading */
    unsigned int width;
    unsigned int height;

    gboolean has_global_cmap;

    gsize palette_bytes, palette_pos;
    guchar* local_palette; /* Owned here until transferred to the frame. */

    GdkPixbufGifAnim* animation;
    GdkPixbufFrame* frame;
    guint lzw_capacity, skipped_length;
    int transparent_index;
    int delay_time;
    int disposal;

    /* stuff per frame. */
    int frame_len;
    int frame_height;
    int frame_interlace;
    int x_offset;
    int y_offset;

    /* File loading (single image or animation). */
    FILE* file;
    gboolean first_frame_only;

    /* progressive read, only. */
    GdkPixbufModuleSizeFunc size_func;
    GdkPixbufModulePreparedFunc prepared_func;
    GdkPixbufModuleUpdatedFunc updated_func;
    gpointer user_data;
    const guchar* input; /* Borrowed for this write only. */
    gsize input_len;
    guchar pending[255]; /* Unread prefix of an incomplete header or sub-block. */
    gsize pending_len;

    /* extension context */
    GifExtensionPhase extension_phase;

    /* get block context */
    guchar block_count;

    guchar lzw_set_code_size;

    /* error pointer */
    GError** error;
};

/* A loader write supplies at most G_MAXUINT bytes; include the saved prefix
 * without overflowing even if the write is at that limit. */
static guint64 gif_available(const GifContext* context) {
    return (guint64)context->input_len + context->pending_len;
}

/* A short progressive read leaves the cursor unchanged. */
static gboolean gif_read(GifContext* context, guchar* buffer, size_t len) {
    gboolean retval;
    if (context->file) {
        retval = (fread(buffer, 1, len, context->file) == len);

        if (!retval && ferror(context->file)) {
            gint save_errno = errno;
            g_set_error(context->error, G_FILE_ERROR, g_file_error_from_errno(save_errno), "Failure reading GIF: %s",
                        g_strerror(save_errno));
        }

        return retval;
    }
    if (context->pending_len) {
        gsize prefix = MIN(len, context->pending_len);
        if (len - prefix > context->input_len)
            return FALSE;
        memcpy(buffer, context->pending, prefix);
        context->pending_len -= prefix;
        if (context->pending_len)
            memmove(context->pending, context->pending + prefix, context->pending_len);
        buffer += prefix;
        len -= prefix;
    }
    else if (len > context->input_len)
        return FALSE;
    if (len != 0) {
        memcpy(buffer, context->input, len);
        context->input += len;
        context->input_len -= len;
    }
    return TRUE;
}

static guint gif_palette_bytes(guchar flags) {
    return 3 * (2u << (flags & 7));
}

static void gif_start_palette(GifContext* context, guchar flags) {
    context->palette_bytes = gif_palette_bytes(flags);
    context->palette_pos = 0;
    context->state = GIF_GET_COLORMAP;
}

static gint gif_read_palette(GifContext* context) {
    guchar* palette = context->local_palette ? context->local_palette : context->animation->color_map;
    gsize count = context->palette_bytes - context->palette_pos;
    if (context->file == NULL)
        count = MIN(count, gif_available(context));
    if (!gif_read(context, palette + context->palette_pos, count))
        return -1;
    context->palette_pos += count;
    if (context->palette_pos != context->palette_bytes)
        return -1;
    context->state = context->local_palette ? GIF_PREPARE_LZW : GIF_GET_NEXT_STEP;
    return 0;
}

static int gif_get_extension(GifContext* context) {
    guchar block_buffer[255];
    if (context->extension_phase == EXT_LABEL) {
        guchar label;
        if (!gif_read(context, &label, 1))
            return -1;
        switch (label) {
            case 0xf9:
                context->extension_phase = EXT_CONTROL;
                break;
            case 0xff:
                context->extension_phase = EXT_APPLICATION;
                break;
            default:
                context->extension_phase = EXT_SKIP;
                break;
        }
    }

    while (TRUE) {
        const guchar* block;
        guint count;
        if (context->block_count == 0) {
            if (!gif_read(context, &context->block_count, 1))
                return -1;
            if (context->block_count == 0)
                return 0;
        }
        count = context->block_count;
        if (context->file || context->pending_len) {
            if (!gif_read(context, block_buffer, count))
                return -1;
            block = block_buffer;
        }
        else {
            gsize available = context->input_len;
            if (available < count) {
                /* Skipped data need not be carried over to the next write. */
                if (context->extension_phase == EXT_SKIP) {
                    context->input_len = 0;
                    context->block_count -= available;
                }
                return -1;
            }
            block = context->input;
            context->input += count;
            context->input_len -= count;
        }
        context->block_count = 0;
        switch (context->extension_phase) {
            case EXT_CONTROL:
                if (count >= 4 && context->frame == NULL) {
                    context->disposal = (block[0] >> 2) & 7;
                    context->delay_time = LM_to_uint(block[1], block[2]);
                    context->transparent_index = (block[0] & 1) ? block[3] : -1;
                }
                context->extension_phase = EXT_SKIP;
                break;
            case EXT_APPLICATION:
                context->extension_phase =
                    count >= 11 && (memcmp(block, "NETSCAPE2.0", 11) == 0 || memcmp(block, "ANIMEXTS1.0", 11) == 0)
                        ? EXT_LOOP
                        : EXT_SKIP;
                break;
            case EXT_LOOP:
                if (count >= 3 && block[0] == 1) {
                    int repeats = LM_to_uint(block[1], block[2]);
                    context->animation->loop = repeats == 0 ? 0 : repeats + 1;
                }
                break;
            default:
                break;
        }
    }
}

static void gif_set_get_lzw(GifContext* context) {
    context->state = GIF_GET_LZW;
}

static gboolean gif_check_size(GifContext* context, guint width, guint height) {
    int rowstride;
    guint64 len;

    if (width == 0 || height == 0) {
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "Resulting GIF image has zero size");
        return FALSE;
    }

    rowstride = gdk_pixbuf_calculate_rowstride(GDK_COLORSPACE_RGB, TRUE, 8, width, height);
    if (rowstride < 0 || !g_uint64_checked_mul(&len, rowstride, height) || len >= G_MAXINT) {
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                            "Not enough memory to load GIF file");
        return FALSE;
    }
    return TRUE;
}

/* Return 1 for a complete data block, 0 for its terminator, or a parser error. */
static int gif_read_lzw_block(GifContext* context, gboolean retain) {
    GdkPixbufFrame* frame = context->frame;
    guint length;
    if (context->block_count == 0 && !gif_read(context, &context->block_count, 1))
        return -1;
    if (context->block_count == 0)
        return 0;
    if (!context->file && context->block_count > gif_available(context))
        return -1;

    guint* consumed = retain ? &frame->lzw_length : &context->skipped_length;
    if (!g_uint_checked_add(&length, *consumed, context->block_count))
        goto no_memory;
    if (retain) {
        if (length > context->lzw_capacity) {
            guint doubled = context->lzw_capacity <= G_MAXUINT / 2 ? context->lzw_capacity * 2 : G_MAXUINT;
            guint capacity = MAX(length, doubled);
            guint8* data = g_try_realloc(frame->lzw_data, capacity);
            if (data == NULL)
                goto no_memory;
            frame->lzw_data = data;
            context->lzw_capacity = capacity;
        }
        if (!gif_read(context, frame->lzw_data + frame->lzw_length, context->block_count))
            return -1;
        if (context->animation->last_frame == frame)
            context->animation->last_frame = NULL;
    }
    else if (context->file || context->pending_len) {
        guchar discard[255];
        if (!gif_read(context, discard, context->block_count))
            return -1;
    }
    else {
        context->input += context->block_count;
        context->input_len -= context->block_count;
    }
    *consumed = length;
    context->block_count = 0;
    return 1;

no_memory:
    g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                        "Not enough memory to load GIF file");
    return -2;
}

static int gif_read_lzw_blocks(GifContext* context, gboolean retain) {
    int retval;
    do {
        retval = gif_read_lzw_block(context, retain);
    } while (retval == 1);
    return retval;
}

static gboolean gif_skipping_frame(const GifContext* context) {
    return context->first_frame_only && context->animation->first_frame != NULL;
}

static int gif_get_lzw(GifContext* context) {
    int retval;
    guint previous_length;
    if (context->frame == NULL) {
        /* Convert hundredths to milliseconds and retain the default and minimum delays. */
        int delay_time = context->delay_time * 10;

        if (!gif_check_size(context, context->frame_len, context->frame_height))
            return -2;

        if (delay_time == 0)
            delay_time = 100;
        if (delay_time < 20)
            delay_time = 20;
        if (context->animation->total_time > G_MAXINT - delay_time) {
            g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                                "GIF animation duration is too long");
            return -2;
        }

        context->skipped_length = 0;
        if (gif_skipping_frame(context)) {
            /* Static file reads never resume after a short read. No playback record is needed. */
            context->animation->total_time += delay_time;
            retval = gif_read_lzw_blocks(context, FALSE);
            goto frame_done;
        }

        context->frame = g_try_malloc0(sizeof *context->frame);
        if (context->frame == NULL) {
            g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                                "Not enough memory to load GIF file");
            return -2;
        }

        context->lzw_capacity = 0;
        context->frame->lzw_code_size = context->lzw_set_code_size;

        context->frame->width = context->frame_len;
        context->frame->height = context->frame_height;
        context->frame->x_offset = context->x_offset;
        context->frame->y_offset = context->y_offset;
        context->frame->interlace = context->frame_interlace;

        if (context->local_palette != NULL) {
            context->frame->color_map = g_steal_pointer(&context->local_palette);
            context->frame->color_map_allocated = TRUE;
        }
        else {
            context->frame->color_map = context->animation->color_map;
        }

        context->frame->transparent_index = context->transparent_index;

        context->frame->delay_time = delay_time;
        context->frame->elapsed = context->animation->total_time;
        context->animation->total_time += context->frame->delay_time;

        switch (context->disposal) {
            case 0:
            case 1:
                context->frame->action = GDK_PIXBUF_FRAME_RETAIN;
                break;
            case 2:
                context->frame->action = GDK_PIXBUF_FRAME_DISPOSE;
                break;
            case 3:
                /* The canvas before the first frame is transparent, including on rewind. */
                context->frame->action =
                    context->animation->first_frame == NULL ? GDK_PIXBUF_FRAME_DISPOSE : GDK_PIXBUF_FRAME_REVERT;
                break;
            default:
                context->frame->action = GDK_PIXBUF_FRAME_RETAIN;
                break;
        }

        if (context->animation->tail_frame != NULL)
            context->animation->tail_frame->next = context->frame;
        else
            context->animation->first_frame = context->frame;
        context->animation->tail_frame = context->frame;

        /* Only progressive readers see the canvas before the first data block. */
        if (context->file == NULL && context->animation->first_frame == context->frame) {
            GdkPixbuf* pixbuf = gdk_pixbuf_animation_get_static_image(GDK_PIXBUF_ANIMATION(context->animation));
            if (pixbuf == NULL) {
                g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                                    "Not enough memory to load GIF file");
                return -2;
            }
            (*context->prepared_func)(pixbuf, GDK_PIXBUF_ANIMATION(context->animation), context->user_data);
        }
    }

    GdkPixbufFrame* frame = context->frame;
    int width = MIN(frame->width, context->animation->width - frame->x_offset);
    int height = MIN(frame->height, context->animation->height - frame->y_offset);
    previous_length = frame->lzw_length;
    retval = gif_read_lzw_blocks(context, width > 0 && height > 0);
    /* File loads render once, even for an empty first frame. Progressive
     * readers need an update only when a complete block changed the canvas. */
    if (retval != -2 && context->animation->first_frame == frame &&
        (context->file != NULL || frame->lzw_length != previous_length)) {
        GdkPixbuf* pixbuf = gdk_pixbuf_animation_get_static_image(GDK_PIXBUF_ANIMATION(context->animation));
        if (pixbuf == NULL) {
            if (context->error == NULL || *context->error == NULL)
                g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                                    "Not enough memory to load GIF file");
            return -2;
        }
        (*context->updated_func)(pixbuf, frame->x_offset, frame->y_offset, width, height, context->user_data);
    }
frame_done:
    if (retval == 0) {
        context->frame = NULL;
        context->state = GIF_GET_NEXT_STEP;
    }
    return retval;
}

static void gif_set_prepare_lzw(GifContext* context) {
    context->state = GIF_PREPARE_LZW;
}
static int gif_prepare_lzw(GifContext* context) {
    if (!gif_read(context, &(context->lzw_set_code_size), 1)) {
        return -1;
    }

    if (context->lzw_set_code_size >= 12) {
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "GIF image is corrupt (incorrect LZW compression)");
        return -2;
    }

    gif_set_get_lzw(context);

    return 0;
}

/*
 * Read the GIF signature and screen descriptor.
 *
 * | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9  | 10     | 11 | 12 |
 * |-----------|-----------|-----------------------------------|
 * | magic     | version   | screen descriptor                 |
 * | G | I | F | 8 | 9 | a | width | height | colors | ignored |
 */
static gint gif_init(GifContext* context) {
    unsigned char buf[13];
    char version[4];
    gint width, height;

    if (!gif_read(context, buf, 13)) {
        /* Unable to read magic number,
         * gif_read() should have set error
         */
        return -1;
    }

    if (strncmp((char*)buf, "GIF", 3) != 0) {
        /* Not a GIF file */
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "File does not appear to be a GIF file");
        return -2;
    }

    strncpy(version, (char*)buf + 3, 3);
    version[3] = '\0';

    if ((strcmp(version, "87a") != 0) && (strcmp(version, "89a") != 0)) {
        gchar* escaped_version;

        /* bad version number, not '87a' or '89a' */
        escaped_version = g_strescape(version, NULL);
        g_set_error(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                    "Version %s of the GIF file format is not supported", escaped_version);
        g_free(escaped_version);
        return -2;
    }

    context->width = LM_to_uint(buf[6], buf[7]);
    context->height = LM_to_uint(buf[8], buf[9]);
    /* The 4th byte is
     * high bit: whether to use the background index
     * next 3:   color resolution
     * next:     whether colormap is sorted by priority of allocation
     * last 3:   size of colormap
     */
    context->has_global_cmap = (buf[10] & 0x80) != 0;

    context->animation->width = context->width;
    context->animation->height = context->height;

    width = context->width;
    height = context->height;

    (*context->size_func)(&width, &height, context->user_data);

    if (width == 0 || height == 0) {
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "Resulting GIF image has zero size");
        return -2;
    }

    if (!gif_check_size(context, context->width, context->height))
        return -2;

    if (context->has_global_cmap) {
        gif_start_palette(context, buf[10]);
    }
    else {
        context->state = GIF_GET_NEXT_STEP;
    }

    return 0;
}

static void gif_set_get_frame_info(GifContext* context) {
    context->state = GIF_GET_FRAME_INFO;
}

static gint gif_get_frame_info(GifContext* context) {
    unsigned char buf[9];

    if (!gif_read(context, buf, 9)) {
        return -1;
    }

    /* Okay, we got all the info we need.  Lets record it */
    context->frame_len = LM_to_uint(buf[4], buf[5]);
    context->frame_height = LM_to_uint(buf[6], buf[7]);
    if (context->frame_len == 0 || context->frame_height == 0) {
        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "GIF image frame has zero size");
        return -2;
    }
    context->x_offset = LM_to_uint(buf[0], buf[1]);
    context->y_offset = LM_to_uint(buf[2], buf[3]);

    context->frame_interlace = BitSet(buf[8], INTERLACE);

    if (BitSet(buf[8], LOCALCOLORMAP)) {
        if (gif_skipping_frame(context)) {
            guchar discard[sizeof context->animation->color_map];
            if (!gif_read(context, discard, gif_palette_bytes(buf[8])))
                return -1;
            gif_set_prepare_lzw(context);
            return 0;
        }
        /* All byte indices remain addressable; undeclared entries are black. */
        context->local_palette = g_try_malloc0(sizeof context->animation->color_map);
        if (context->local_palette == NULL) {
            g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                                "Not enough memory to load GIF file");
            return -2;
        }
        gif_start_palette(context, buf[8]);
        return 0;
    }

    if (!context->has_global_cmap) {
        context->state = GIF_DONE;

        g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "GIF image has no global colormap, and a frame inside it has no local colormap.");

        return -2;
    }

    gif_set_prepare_lzw(context);
    return 0;
}

static gint gif_get_next_step(GifContext* context) {
    unsigned char c;
    while (TRUE) {
        if (!gif_read(context, &c, 1)) {
            return -1;
        }
        if (c == ';') {
            /* GIF terminator */
            /* hmm.  Not 100% sure what to do about this.  Should
             * i try to return a blank image instead? */
            context->state = GIF_DONE;
            return 0;
        }

        if (c == '!') {
            /* Check the extension */
            context->extension_phase = EXT_LABEL;
            context->state = GIF_GET_EXTENSION;
            return 0;
        }

        /* look for frame */
        if (c != ',') {
            /* Not a valid start character */
            continue;
        }
        /* load the frame */
        gif_set_get_frame_info(context);
        return 0;
    }
}

#define LOG(x) /* g_print ("%s: %s\n", G_STRLOC, x); */

static gint gif_main_loop(GifContext* context) {
    gint retval = 0;

    do {
        switch (context->state) {
            case GIF_START:
                LOG("start\n");
                retval = gif_init(context);
                break;

            case GIF_GET_COLORMAP:
                LOG("get_colormap\n");
                retval = gif_read_palette(context);
                break;

            case GIF_GET_NEXT_STEP:
                LOG("next_step\n");
                retval = gif_get_next_step(context);
                break;

            case GIF_GET_FRAME_INFO:
                LOG("frame_info\n");
                retval = gif_get_frame_info(context);
                break;

            case GIF_GET_EXTENSION:
                LOG("get_extension\n");
                retval = gif_get_extension(context);
                if (retval == 0)
                    context->state = GIF_GET_NEXT_STEP;
                break;

            case GIF_PREPARE_LZW:
                LOG("prepare_lzw\n");
                retval = gif_prepare_lzw(context);
                break;

            case GIF_GET_LZW:
                LOG("get_lzw\n");
                retval = gif_get_lzw(context);
                break;

            case GIF_DONE:
                LOG("done\n");
                /* fall through */
            default:
                retval = 0;
                goto done;
        };
    } while ((retval == 0) || (retval == -3));
done:
    return retval;
}

static GifContext* new_context(GdkPixbufModuleSizeFunc size_func,
                               GdkPixbufModulePreparedFunc prepared_func,
                               GdkPixbufModuleUpdatedFunc updated_func,
                               gpointer user_data) {
    GifContext* context;

    g_assert(size_func != NULL);
    g_assert(prepared_func != NULL);
    g_assert(updated_func != NULL);

    context = g_try_malloc(sizeof(GifContext));
    if (context == NULL)
        return NULL;

    memset(context, 0, sizeof(GifContext));

    context->animation = g_object_new(GDK_TYPE_PIXBUF_GIF_ANIM, NULL);
    context->frame = NULL;
    context->transparent_index = -1;
    context->file = NULL;
    context->state = GIF_START;
    context->size_func = size_func;
    context->prepared_func = prepared_func;
    context->updated_func = updated_func;
    context->user_data = user_data;
    context->animation->loop = 1;

    return context;
}

static void free_context(GifContext* context) {
    g_free(context->local_palette);
    g_free(context);
}

static void noop_size_notify(gint* width, gint* height, gpointer data) {}

static void noop_prepared_notify(GdkPixbuf* pixbuf, GdkPixbufAnimation* anim, gpointer user_data) {}

static void noop_updated_notify(GdkPixbuf* pixbuf, int x, int y, int width, int height, gpointer user_data) {}

static GifContext* new_context_without_callbacks(void) {
    return new_context(noop_size_notify, noop_prepared_notify, noop_updated_notify, NULL);
}

/* Shared library entry point */
static GdkPixbuf* gdk_pixbuf__gif_image_load(FILE* file, GError** error) {
    GifContext* context;
    GdkPixbuf* pixbuf;
    gint retval;

    g_return_val_if_fail(file != NULL, NULL);

    context = new_context_without_callbacks();

    if (context == NULL) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                            "Not enough memory to load GIF file");
        return NULL;
    }

    context->file = file;
    context->first_frame_only = TRUE;
    context->error = error;

    retval = gif_main_loop(context);
    if (retval == -1 || context->animation->first_frame == NULL) {
        if (context->error && *(context->error) == NULL)
            g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                                "GIF file was missing some data (perhaps it was truncated somehow?)");
    }
    else if (retval == -2) {
        pixbuf = NULL;
        goto out;
    }

    pixbuf = gdk_pixbuf_animation_get_static_image(GDK_PIXBUF_ANIMATION(context->animation));

    if (pixbuf)
        g_object_ref(pixbuf);
    else if (context->animation->first_frame != NULL && (error == NULL || *error == NULL))
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                            "Not enough memory to load GIF file");

out:
    g_object_unref(context->animation);

    free_context(context);

    return pixbuf;
}

static gpointer gdk_pixbuf__gif_image_begin_load(GdkPixbufModuleSizeFunc size_func,
                                                 GdkPixbufModulePreparedFunc prepared_func,
                                                 GdkPixbufModuleUpdatedFunc updated_func,
                                                 gpointer user_data,
                                                 GError** error) {
    GifContext* context;

    g_assert(size_func != NULL);
    g_assert(prepared_func != NULL);
    g_assert(updated_func != NULL);

    context = new_context(size_func, prepared_func, updated_func, user_data);

    if (context == NULL) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                            "Not enough memory to load GIF file");
        return NULL;
    }

    context->error = error;

    return (gpointer)context;
}

static gboolean gdk_pixbuf__gif_image_stop_load(gpointer data, GError** error) {
    GifContext* context = (GifContext*)data;
    gboolean retval = TRUE;

    if (context->animation->first_frame == NULL) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                            "GIF image was truncated or incomplete.");

        retval = FALSE;
    }
    else if (context->state != GIF_DONE) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INCOMPLETE_ANIMATION,
                            "Not all frames of the GIF image were loaded.");

        retval = FALSE;
    }

    g_object_unref(context->animation);

    free_context(context);

    return retval;
}

static gboolean gdk_pixbuf__gif_image_load_increment(gpointer data, const guchar* buf, guint size, GError** error) {
    gint retval;
    GifContext* context = (GifContext*)data;

    if (context->state == GIF_DONE)
        return TRUE;
    context->input = buf;
    context->input_len = size;
    context->error = error;
    retval = gif_main_loop(context);
    if (retval == -1 && context->input_len) {
        if (context->input_len > sizeof context->pending - context->pending_len) {
            g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_FAILED, "GIF input fragment is too large");
            retval = -2;
        }
        else {
            memcpy(context->pending + context->pending_len, context->input, context->input_len);
            context->pending_len += context->input_len;
        }
    }
    context->input = NULL;
    context->input_len = 0;
    return retval != -2;
}

static GdkPixbufAnimation* gdk_pixbuf__gif_image_load_animation(FILE* file, GError** error) {
    GifContext* context;
    GdkPixbufAnimation* animation;

    g_return_val_if_fail(file != NULL, NULL);

    context = new_context_without_callbacks();

    if (context == NULL) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY,
                            "Not enough memory to load GIF file");
        return NULL;
    }

    context->error = error;
    context->file = file;

    if (gif_main_loop(context) < 0 || context->animation->first_frame == NULL) {
        if (context->error && *(context->error) == NULL)
            g_set_error_literal(context->error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE,
                                "GIF file was missing some data (perhaps it was truncated somehow?)");

        g_object_unref(context->animation);
        context->animation = NULL;
    }

    if (context->animation)
        animation = GDK_PIXBUF_ANIMATION(context->animation);
    else
        animation = NULL;

    if (context->error && *(context->error))
        g_print("%s\n", (*(context->error))->message);

    free_context(context);
    return animation;
}

#ifndef INCLUDE_gif
#define MODULE_ENTRY(function) G_MODULE_EXPORT void function
#else
#define MODULE_ENTRY(function) void _gdk_pixbuf__gif_##function
#endif

MODULE_ENTRY(fill_vtable)(GdkPixbufModule* module) {
    module->load = gdk_pixbuf__gif_image_load;
    module->begin_load = gdk_pixbuf__gif_image_begin_load;
    module->stop_load = gdk_pixbuf__gif_image_stop_load;
    module->load_increment = gdk_pixbuf__gif_image_load_increment;
    module->load_animation = gdk_pixbuf__gif_image_load_animation;
}

MODULE_ENTRY(fill_info)(GdkPixbufFormat* info) {
    static const GdkPixbufModulePattern signature[] = {{"GIF8", NULL, 100}, {NULL, NULL, 0}};
    static const gchar* mime_types[] = {"image/gif", NULL};
    static const gchar* extensions[] = {"gif", NULL};

    info->name = "gif";
    info->signature = (GdkPixbufModulePattern*)signature;
    info->description = "GIF";
    info->mime_types = (gchar**)mime_types;
    info->extensions = (gchar**)extensions;
    info->flags = GDK_PIXBUF_FORMAT_THREADSAFE;
    info->license = "LGPL";
}
