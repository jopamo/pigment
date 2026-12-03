/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*- */
/* GdkPixbuf library - animated gif support
 *
 * Copyright (C) 1999 The Free Software Foundation
 *
 * Authors: Jonathan Blandford <jrb@redhat.com>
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

#include "config.h"
#include <string.h>
#include <errno.h>
#include "gdk-pixbuf-transform.h"
#include "io-gif-animation.h"
#include "lzw.h"

static void gdk_pixbuf_gif_anim_finalize(GObject* object);

static gboolean gdk_pixbuf_gif_anim_is_static_image(GdkPixbufAnimation* animation);
static GdkPixbuf* gdk_pixbuf_gif_anim_get_static_image(GdkPixbufAnimation* animation);

static void gdk_pixbuf_gif_anim_get_size(GdkPixbufAnimation* anim, int* width, int* height);
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static GdkPixbufAnimationIter* gdk_pixbuf_gif_anim_get_iter(GdkPixbufAnimation* anim, const GTimeVal* start_time);
G_GNUC_END_IGNORE_DEPRECATIONS
static GdkPixbuf* gdk_pixbuf_gif_anim_iter_get_pixbuf(GdkPixbufAnimationIter* iter);

G_DEFINE_TYPE(GdkPixbufGifAnim, gdk_pixbuf_gif_anim, GDK_TYPE_PIXBUF_ANIMATION)

static void gdk_pixbuf_gif_anim_init(GdkPixbufGifAnim* anim) {}

static void gdk_pixbuf_gif_anim_class_init(GdkPixbufGifAnimClass* klass) {
    GObjectClass* object_class = G_OBJECT_CLASS(klass);
    GdkPixbufAnimationClass* anim_class = GDK_PIXBUF_ANIMATION_CLASS(klass);

    object_class->finalize = gdk_pixbuf_gif_anim_finalize;

    anim_class->is_static_image = gdk_pixbuf_gif_anim_is_static_image;
    anim_class->get_static_image = gdk_pixbuf_gif_anim_get_static_image;
    anim_class->get_size = gdk_pixbuf_gif_anim_get_size;
    anim_class->get_iter = gdk_pixbuf_gif_anim_get_iter;
}

static void gdk_pixbuf_gif_anim_finalize(GObject* object) {
    GdkPixbufGifAnim* gif_anim = GDK_PIXBUF_GIF_ANIM(object);

    GdkPixbufFrame* frame = gif_anim->first_frame;
    while (frame != NULL) {
        GdkPixbufFrame* next = frame->next;
        g_free(frame->lzw_data);
        if (frame->color_map_allocated)
            g_free(frame->color_map);
        g_free(frame);
        frame = next;
    }

    if (gif_anim->last_frame_data != NULL)
        g_object_unref(gif_anim->last_frame_data);
    gif_anim->last_frame_data = NULL;
    if (gif_anim->last_frame_revert_data != NULL)
        g_object_unref(gif_anim->last_frame_revert_data);
    gif_anim->last_frame_revert_data = NULL;

    G_OBJECT_CLASS(gdk_pixbuf_gif_anim_parent_class)->finalize(object);
}

static gboolean gdk_pixbuf_gif_anim_is_static_image(GdkPixbufAnimation* animation) {
    GdkPixbufGifAnim* gif_anim;

    gif_anim = GDK_PIXBUF_GIF_ANIM(animation);

    return (gif_anim->first_frame != NULL && gif_anim->first_frame->next == NULL);
}

static void gdk_pixbuf_gif_anim_get_size(GdkPixbufAnimation* anim, int* width, int* height) {
    GdkPixbufGifAnim* gif_anim;

    gif_anim = GDK_PIXBUF_GIF_ANIM(anim);

    if (width)
        *width = gif_anim->width;

    if (height)
        *height = gif_anim->height;
}

static void iter_clear(GdkPixbufGifAnimIter* iter) {
    iter->current_frame = NULL;
}

static void iter_restart(GdkPixbufGifAnimIter* iter) {
    iter_clear(iter);

    iter->current_frame = iter->gif_anim->first_frame;
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static GdkPixbufAnimationIter* gdk_pixbuf_gif_anim_get_iter(GdkPixbufAnimation* anim, const GTimeVal* start_time) {
    GdkPixbufGifAnimIter* iter;

    iter = g_object_new(GDK_TYPE_PIXBUF_GIF_ANIM_ITER, NULL);

    iter->gif_anim = GDK_PIXBUF_GIF_ANIM(anim);

    g_object_ref(iter->gif_anim);

    iter_restart(iter);

    iter->start_time = *start_time;
    iter->first_loop_slowness = 0;

    return GDK_PIXBUF_ANIMATION_ITER(iter);
}
G_GNUC_END_IGNORE_DEPRECATIONS

static void gdk_pixbuf_gif_anim_iter_finalize(GObject* object);

static int gdk_pixbuf_gif_anim_iter_get_delay_time(GdkPixbufAnimationIter* iter);
static gboolean gdk_pixbuf_gif_anim_iter_on_currently_loading_frame(GdkPixbufAnimationIter* iter);
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static gboolean gdk_pixbuf_gif_anim_iter_advance(GdkPixbufAnimationIter* iter, const GTimeVal* current_time);
G_GNUC_END_IGNORE_DEPRECATIONS

G_DEFINE_TYPE(GdkPixbufGifAnimIter, gdk_pixbuf_gif_anim_iter, GDK_TYPE_PIXBUF_ANIMATION_ITER)

static void gdk_pixbuf_gif_anim_iter_init(GdkPixbufGifAnimIter* iter) {}

static void gdk_pixbuf_gif_anim_iter_class_init(GdkPixbufGifAnimIterClass* klass) {
    GObjectClass* object_class = G_OBJECT_CLASS(klass);
    GdkPixbufAnimationIterClass* anim_iter_class = GDK_PIXBUF_ANIMATION_ITER_CLASS(klass);

    object_class->finalize = gdk_pixbuf_gif_anim_iter_finalize;

    anim_iter_class->get_delay_time = gdk_pixbuf_gif_anim_iter_get_delay_time;
    anim_iter_class->get_pixbuf = gdk_pixbuf_gif_anim_iter_get_pixbuf;
    anim_iter_class->on_currently_loading_frame = gdk_pixbuf_gif_anim_iter_on_currently_loading_frame;
    anim_iter_class->advance = gdk_pixbuf_gif_anim_iter_advance;
}

static void gdk_pixbuf_gif_anim_iter_finalize(GObject* object) {
    GdkPixbufGifAnimIter* iter = GDK_PIXBUF_GIF_ANIM_ITER(object);

    iter_clear(iter);

    g_object_unref(iter->gif_anim);

    G_OBJECT_CLASS(gdk_pixbuf_gif_anim_iter_parent_class)->finalize(object);
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static gboolean gdk_pixbuf_gif_anim_iter_advance(GdkPixbufAnimationIter* anim_iter, const GTimeVal* current_time) {
    GdkPixbufGifAnimIter* iter = GDK_PIXBUF_GIF_ANIM_ITER(anim_iter);
    GdkPixbufFrame* old = iter->current_frame;
    GdkPixbufFrame* frame = NULL;
    guint64 elapsed = 0;
    guint duration = iter->gif_anim->total_time;

    if (current_time->tv_sec < iter->start_time.tv_sec ||
        (current_time->tv_sec == iter->start_time.tv_sec && current_time->tv_usec < iter->start_time.tv_usec)) {
        iter->start_time = *current_time;
        iter->first_loop_slowness = 0;
    }
    else {
        /* Borrow before converting to milliseconds so a partial millisecond rounds down. */
        guint64 seconds = (guint64)current_time->tv_sec - (guint64)iter->start_time.tv_sec;
        guint64 usec = current_time->tv_usec;
        if (current_time->tv_usec < iter->start_time.tv_usec) {
            seconds--;
            usec += G_USEC_PER_SEC;
        }
        usec -= iter->start_time.tv_usec;
        if (!g_uint64_checked_mul(&elapsed, seconds, 1000) || !g_uint64_checked_add(&elapsed, elapsed, usec / 1000))
            elapsed = G_MAXUINT64;
    }

    g_assert(duration > 0);

    /* If current_frame is NULL at this point, we have loaded the
     * animation from a source which fell behind the speed of the
     * display. We remember how much slower the first loop was due
     * to this and correct the position calculation in order to not
     * jump in the middle of the second loop.
     */
    if (old == NULL)
        iter->first_loop_slowness = elapsed - MIN(elapsed, duration);
    elapsed -= MIN(elapsed, iter->first_loop_slowness);
    iter->position = elapsed % duration;

    if (iter->gif_anim->loop == 0 || elapsed / duration < (guint)iter->gif_anim->loop) {
        frame = old != NULL && old->elapsed <= iter->position ? old : iter->gif_anim->first_frame;
        while (frame != NULL && iter->position >= frame->elapsed + frame->delay_time)
            frame = frame->next;
    }
    iter->current_frame = frame;
    return frame != old;
}
G_GNUC_END_IGNORE_DEPRECATIONS

int gdk_pixbuf_gif_anim_iter_get_delay_time(GdkPixbufAnimationIter* anim_iter) {
    GdkPixbufFrame* frame;
    GdkPixbufGifAnimIter* iter;

    iter = GDK_PIXBUF_GIF_ANIM_ITER(anim_iter);

    if (iter->current_frame) {
        frame = iter->current_frame;

        return frame->delay_time - (iter->position - frame->elapsed);
    }
    else
        return -1; /* show last frame forever */
}

/* The snapshot is a separate RGBA allocation sized to the frame's visible rectangle. */
static void copy_revert_area(GdkPixbuf* canvas, GdkPixbuf* snapshot, const GdkPixbufFrame* frame, gboolean restore) {
    gsize canvas_stride = gdk_pixbuf_get_rowstride(canvas);
    gsize snapshot_stride = gdk_pixbuf_get_rowstride(snapshot);
    gsize row_bytes = (gsize)gdk_pixbuf_get_width(snapshot) * 4;
    int height = gdk_pixbuf_get_height(snapshot);
    guchar* region = gdk_pixbuf_get_pixels(canvas) + frame->y_offset * canvas_stride + frame->x_offset * 4;
    guchar* saved = gdk_pixbuf_get_pixels(snapshot);
    if (row_bytes == canvas_stride && row_bytes == snapshot_stride) {
        /* The clipped rows form one contiguous span in both buffers. */
        memcpy(restore ? region : saved, restore ? saved : region, row_bytes * height);
        return;
    }
    for (int y = 0; y < height; y++) {
        if (restore)
            memcpy(region + y * canvas_stride, saved + y * snapshot_stride, row_bytes);
        else
            memcpy(saved + y * snapshot_stride, region + y * canvas_stride, row_bytes);
    }
}

static void dispose_frame(GdkPixbufGifAnim* anim, gsize stride) {
    GdkPixbufFrame* frame = anim->last_frame;

    /* Remove last frame if required */
    switch (frame->action) {
        case GDK_PIXBUF_FRAME_RETAIN:
            break;
        case GDK_PIXBUF_FRAME_DISPOSE: {
            int width = MIN(frame->width, anim->width - frame->x_offset);
            int height = MIN(frame->height, anim->height - frame->y_offset);
            if (width <= 0 || height <= 0)
                break;
            /* The clipped rows are within the checked stride * canvas height. */
            gsize row_bytes = (gsize)width * 4;
            guchar* region =
                gdk_pixbuf_get_pixels(anim->last_frame_data) + frame->y_offset * stride + frame->x_offset * 4;
            if (row_bytes == stride)
                memset(region, 0, height * stride);
            else
                for (int y = 0; y < height; y++)
                    memset(region + y * stride, 0, row_bytes);
            break;
        }
        case GDK_PIXBUF_FRAME_REVERT:
            /* Replace previous area with last retained area */
            if (anim->last_frame_revert_data != NULL)
                copy_revert_area(anim->last_frame_data, anim->last_frame_revert_data, frame, TRUE);
            break;
    }
}

/* Indices arrive in pass order; a progressive update can end mid-row. */
static void paint_rows(const GdkPixbufFrame* frame,
                       const guint8* indices,
                       gsize remaining,
                       guchar* pixels,
                       gsize stride,
                       int width,
                       int height) {
    static const int starts[] = {0, 4, 2, 1};
    static const int steps[] = {8, 8, 4, 2};
    for (int pass = 0; pass < (frame->interlace ? 4 : 1); pass++) {
        int step = frame->interlace ? steps[pass] : 1;
        for (int row = starts[pass]; row < frame->height && remaining != 0; row += step) {
            gsize count = MIN(remaining, frame->width);
            if (row < height) {
                guchar* dest = pixels + (frame->y_offset + row) * stride + frame->x_offset * 4;
                gsize visible = MIN(count, (gsize)width);
                for (gsize x = 0; x < visible; x++, dest += 4) {
                    guint8 index = indices[x];
                    if (index != frame->transparent_index) {
                        /* The palette has a padding byte for index 255. Force
                         * the fourth byte opaque regardless of host byte order. */
                        guint32 rgba;
                        memcpy(&rgba, frame->color_map + index * 3, sizeof rgba);
                        rgba |= GUINT32_TO_BE(0xffu);
                        memcpy(dest, &rgba, sizeof rgba);
                    }
                }
            }
            indices += count;
            remaining -= count;
        }
    }
}

static gboolean composite_frame(GdkPixbufGifAnim* anim, GdkPixbufFrame* frame, gboolean reset) {
    guint8* index_buffer = NULL;
    gsize canvas_size, n_indexes = 0;
    gsize stride = gdk_pixbuf_get_rowstride(anim->last_frame_data);
    int width = MIN(frame->width, MAX(0, anim->width - frame->x_offset));
    int height = MIN(frame->height, MAX(0, anim->height - frame->y_offset));
    gboolean success = FALSE;
    gboolean reuse_revert = FALSE;
    GdkPixbuf* revert_data = NULL;
    guint code_size = frame->lzw_code_size + 1;
    guint64 codes = (guint64)frame->lzw_length * 8 / code_size;

    if (!g_size_checked_mul(&canvas_size, stride, anim->height))
        goto out;

    if (frame->action == GDK_PIXBUF_FRAME_REVERT && width > 0 && height > 0) {
        GdkPixbuf* saved = anim->last_frame_revert_data;
        /* Disposal restores the saved pixels. For the same clipped rectangle,
         * saving them again would reproduce the snapshot we already own. */
        reuse_revert = !reset && saved != NULL && frame->x_offset == anim->last_frame->x_offset &&
                       frame->y_offset == anim->last_frame->y_offset && width == gdk_pixbuf_get_width(saved) &&
                       height == gdk_pixbuf_get_height(saved);
        if (!reuse_revert) {
            revert_data = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, width, height);
            if (revert_data == NULL)
                goto out;
        }
    }
    if (codes != 0 && width > 0 && height > 0) {
        LZWDecoder* decoder;
        gsize capacity;
        int rows = height;
        /* Row zero arrives first. To reach any visible odd row in the final
         * interlace pass, decode all even rows, then only the visible odd rows. */
        if (frame->interlace && height > 1)
            rows = (frame->height + 1) / 2 + height / 2;
        if (!g_size_checked_mul(&capacity, frame->width, rows))
            goto out;
        capacity -= frame->width - width;
        /* The ith code can produce at most i indices: the first phrase is a
         * literal and each new entry extends an older one by one index. Once
         * the nonliteral slots are full, the maximum phrase length is fixed. */
        guint64 longest = MIN(codes, (1u << LZW_CODE_MAX) - (1u << frame->lzw_code_size) - 1);
        capacity = MIN(capacity, longest * (longest + 1) / 2 + (codes - longest) * longest);
        index_buffer = g_try_malloc(capacity);
        if (index_buffer == NULL)
            goto out;
        decoder = lzw_decoder_new(code_size);
        if (decoder == NULL)
            goto out;
        n_indexes = lzw_decoder_feed(decoder, frame->lzw_data, frame->lzw_length, index_buffer, capacity);
        g_free(decoder);
    }
    /* All fallible allocations precede changes to the cached frame. */
    if (reset)
        memset(gdk_pixbuf_get_pixels(anim->last_frame_data), 0, canvas_size);
    else
        dispose_frame(anim, stride);
    if (revert_data != NULL)
        copy_revert_area(anim->last_frame_data, revert_data, frame, FALSE);

    if (n_indexes != 0)
        paint_rows(frame, index_buffer, n_indexes, gdk_pixbuf_get_pixels(anim->last_frame_data), stride, width, height);

    if (!reuse_revert) {
        g_clear_object(&anim->last_frame_revert_data);
        anim->last_frame_revert_data = g_steal_pointer(&revert_data);
    }
    anim->last_frame = frame;
    success = TRUE;

out:
    g_free(index_buffer);
    g_clear_object(&revert_data);
    return success;
}

static GdkPixbuf* get_frame_pixbuf(GdkPixbufGifAnim* anim, GdkPixbufFrame* requested_frame) {
    if (requested_frame == NULL)
        return NULL;

    /* Frame start times strictly increase, even when delays are clamped. */
    if (anim->last_frame == NULL || requested_frame->elapsed < anim->last_frame->elapsed) {
        if (anim->last_frame_data == NULL)
            anim->last_frame_data = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, anim->width, anim->height);
        if (anim->last_frame_data == NULL)
            return NULL;
        if (!composite_frame(anim, anim->first_frame, TRUE))
            return NULL;
    }

    while (anim->last_frame != requested_frame) {
        GdkPixbufFrame* next = anim->last_frame->next;
        /* An unrequested restore-previous frame leaves no pixels for its successor.
         * Keep the cached frame so its own disposal still runs before painting. */
        while (next != requested_frame && next->action == GDK_PIXBUF_FRAME_REVERT)
            next = next->next;
        if (!composite_frame(anim, next, FALSE))
            return NULL;
    }

    return anim->last_frame_data;
}

static GdkPixbuf* gdk_pixbuf_gif_anim_get_static_image(GdkPixbufAnimation* animation) {
    GdkPixbufGifAnim* anim = GDK_PIXBUF_GIF_ANIM(animation);
    return get_frame_pixbuf(anim, anim->first_frame);
}

static GdkPixbuf* gdk_pixbuf_gif_anim_iter_get_pixbuf(GdkPixbufAnimationIter* anim_iter) {
    GdkPixbufGifAnimIter* iter = GDK_PIXBUF_GIF_ANIM_ITER(anim_iter);
    GdkPixbufGifAnim* anim = iter->gif_anim;
    return get_frame_pixbuf(anim, iter->current_frame ? iter->current_frame : anim->tail_frame);
}

static gboolean gdk_pixbuf_gif_anim_iter_on_currently_loading_frame(GdkPixbufAnimationIter* anim_iter) {
    GdkPixbufGifAnimIter* iter;

    iter = GDK_PIXBUF_GIF_ANIM_ITER(anim_iter);

    return iter->current_frame == NULL || iter->current_frame->next == NULL;
}
