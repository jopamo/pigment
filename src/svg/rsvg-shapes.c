/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* vim: set sw=4 sts=4 ts=4 expandtab: */
/*
   rsvg-shapes.c: Draw SVG shapes

   Copyright (C) 2000 Eazel, Inc.
   Copyright (C) 2002 Dom Lachowicz <cinamod@hotmail.com>

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU Library General Public License as
   published by the Free Software Foundation; either version 2 of the
   License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Library General Public License for more details.

   You should have received a copy of the GNU Library General Public
   License along with this program; if not, write to the
   Free Software Foundation, Inc., 59 Temple Place - Suite 330,
   Boston, MA 02111-1307, USA.

   Authors: Raph Levien <raph@artofcode.com>,
            Dom Lachowicz <cinamod@hotmail.com>,
            Caleb Moore <c.moore@student.unsw.edu.au>
*/
#include <string.h>
#include <math.h>
#include <errno.h>
#include <stdio.h>

#include "rsvg-private.h"
#include "rsvg-styles.h"
#include "rsvg-shapes.h"
#include "rsvg-css.h"
#include "rsvg-defs.h"
#include "rsvg-path.h"

/* 4/3 * (1-cos 45)/sin 45 = 4/3 * sqrt(2) - 1 */
#define RSVG_ARC_MAGIC ((double)0.5522847498)

static void rsvg_node_path_free(RsvgNode* self) {
    RsvgNodePath* path = (RsvgNodePath*)self;
    if (path->path)
        rsvg_cairo_path_destroy(path->path);
    _rsvg_node_finalize(&path->super);
    g_free(path);
}

static void rsvg_node_path_draw(RsvgNode* self, RsvgDrawingCtx* ctx, int dominate) {
    RsvgNodePath* path = (RsvgNodePath*)self;

    if (!path->path)
        return;

    rsvg_state_reinherit_top(ctx, self->state, dominate);

    rsvg_render_path(ctx, path->path);
}

static void rsvg_node_path_set_atts(RsvgNode* self, RsvgHandle* ctx, RsvgPropertyBag* atts) {
    const char *klazz = NULL, *id = NULL, *value;
    RsvgNodePath* path = (RsvgNodePath*)self;

    if (rsvg_property_bag_size(atts)) {
        if ((value = rsvg_property_bag_lookup(atts, "d"))) {
            if (path->path)
                rsvg_cairo_path_destroy(path->path);
            path->path = rsvg_parse_path(value);
        }
        if ((value = rsvg_property_bag_lookup(atts, "class")))
            klazz = value;
        if ((value = rsvg_property_bag_lookup(atts, "id"))) {
            id = value;
            rsvg_defs_register_name(ctx->priv->defs, value, self);
        }

        rsvg_parse_style_attrs(ctx, self->state, "path", klazz, id, atts);
    }
}

RsvgNode* rsvg_new_path(void) {
    RsvgNodePath* path;
    path = g_new(RsvgNodePath, 1);
    _rsvg_node_init(&path->super, RSVG_NODE_TYPE_PATH);
    path->path = NULL;
    path->super.free = rsvg_node_path_free;
    path->super.draw = rsvg_node_path_draw;
    path->super.set_atts = rsvg_node_path_set_atts;

    return &path->super;
}

struct _RsvgNodePoly {
    RsvgNode super;
    cairo_path_t* path;
};

typedef struct _RsvgNodePoly RsvgNodePoly;

static cairo_path_t* _rsvg_node_poly_build_path(const char* value, gboolean close_path);

static void _rsvg_node_poly_set_atts(RsvgNode* self, RsvgHandle* ctx, RsvgPropertyBag* atts) {
    RsvgNodePoly* poly = (RsvgNodePoly*)self;
    const char *klazz = NULL, *id = NULL, *value;

    if (rsvg_property_bag_size(atts)) {
        /* support for svg < 1.0 which used verts */
        if ((value = rsvg_property_bag_lookup(atts, "verts")) || (value = rsvg_property_bag_lookup(atts, "points"))) {
            if (poly->path)
                rsvg_cairo_path_destroy(poly->path);
            poly->path = _rsvg_node_poly_build_path(value, RSVG_NODE_TYPE(self) == RSVG_NODE_TYPE_POLYGON);
        }
        if ((value = rsvg_property_bag_lookup(atts, "class")))
            klazz = value;
        if ((value = rsvg_property_bag_lookup(atts, "id"))) {
            id = value;
            rsvg_defs_register_name(ctx->priv->defs, value, self);
        }

        rsvg_parse_style_attrs(ctx, self->state,
                               RSVG_NODE_TYPE(self) == RSVG_NODE_TYPE_POLYLINE ? "polyline" : "polygon", klazz, id,
                               atts);
    }
}

static cairo_path_t* _rsvg_node_poly_build_path(const char* value, gboolean close_path) {
    double* pointlist;
    guint pointlist_len, i;
    RsvgPathBuilder builder;
    cairo_path_t* path;

    pointlist = rsvg_css_parse_number_list(value, &pointlist_len);
    if (pointlist == NULL)
        return NULL;

    if (pointlist_len < 2) {
        g_free(pointlist);
        return NULL;
    }

    /* Calculate the number of cairo_path_data_t we'll need:
     *
     *     pointlist_len / 2 -> number of commands
     *     pointlist_len / 2 -> number of points
     * +   1                 -> closepath
     * ---------------------------------------------
     *     pointlist_len + 1 -> total
     */
    rsvg_path_builder_init(&builder, pointlist_len + 1);

    rsvg_path_builder_move_to(&builder, pointlist[0], pointlist[1]);

    for (i = 2; i < pointlist_len; i += 2) {
        double x, y;

        x = pointlist[i];

        /* We expect points to come in coordinate pairs.  But if there is a
         * missing part of one pair in a corrupt SVG, we'll have an incomplete
         * list.  In that case, we reuse the last-known Y coordinate.
         */
        if (i + 1 < pointlist_len)
            y = pointlist[i + 1];
        else
            y = pointlist[i - 1];

        rsvg_path_builder_line_to(&builder, x, y);
    }

    if (close_path)
        rsvg_path_builder_close_path(&builder);

    path = rsvg_path_builder_finish(&builder);
    g_free(pointlist);

    return path;
}

static void _rsvg_node_poly_draw(RsvgNode* self, RsvgDrawingCtx* ctx, int dominate) {
    RsvgNodePoly* poly = (RsvgNodePoly*)self;

    if (poly->path == NULL)
        return;

    rsvg_state_reinherit_top(ctx, self->state, dominate);

    rsvg_render_path(ctx, poly->path);
}

static void _rsvg_node_poly_free(RsvgNode* self) {
    RsvgNodePoly* poly = (RsvgNodePoly*)self;
    if (poly->path)
        rsvg_cairo_path_destroy(poly->path);
    _rsvg_node_finalize(&poly->super);
    g_free(poly);
}

static RsvgNode* rsvg_new_any_poly(RsvgNodeType type) {
    RsvgNodePoly* poly;
    poly = g_new(RsvgNodePoly, 1);
    _rsvg_node_init(&poly->super, type);
    poly->super.free = _rsvg_node_poly_free;
    poly->super.draw = _rsvg_node_poly_draw;
    poly->super.set_atts = _rsvg_node_poly_set_atts;
    poly->path = NULL;
    return &poly->super;
}

RsvgNode* rsvg_new_polygon(void) {
    return rsvg_new_any_poly(RSVG_NODE_TYPE_POLYGON);
}

RsvgNode* rsvg_new_polyline(void) {
    return rsvg_new_any_poly(RSVG_NODE_TYPE_POLYLINE);
}

struct _RsvgNodeLine {
    RsvgNode super;
    RsvgLength x1, x2, y1, y2;
};

typedef struct _RsvgNodeLine RsvgNodeLine;

static void _rsvg_node_line_set_atts(RsvgNode* self, RsvgHandle* ctx, RsvgPropertyBag* atts) {
    const char *klazz = NULL, *id = NULL, *value;
    RsvgNodeLine* line = (RsvgNodeLine*)self;

    if (rsvg_property_bag_size(atts)) {
        if ((value = rsvg_property_bag_lookup(atts, "x1")))
            line->x1 = _rsvg_css_parse_length(value);
        if ((value = rsvg_property_bag_lookup(atts, "y1")))
            line->y1 = _rsvg_css_parse_length(value);
        if ((value = rsvg_property_bag_lookup(atts, "x2")))
            line->x2 = _rsvg_css_parse_length(value);
        if ((value = rsvg_property_bag_lookup(atts, "y2")))
            line->y2 = _rsvg_css_parse_length(value);
        if ((value = rsvg_property_bag_lookup(atts, "class")))
            klazz = value;
        if ((value = rsvg_property_bag_lookup(atts, "id"))) {
            id = value;
            rsvg_defs_register_name(ctx->priv->defs, value, self);
        }

        rsvg_parse_style_attrs(ctx, self->state, "line", klazz, id, atts);
    }
}

static void _rsvg_node_line_draw(RsvgNode* overself, RsvgDrawingCtx* ctx, int dominate) {
    cairo_path_t* path;
    RsvgPathBuilder builder;
    RsvgNodeLine* self = (RsvgNodeLine*)overself;
    double x1, y1, x2, y2;

    rsvg_path_builder_init(&builder, 4);

    x1 = _rsvg_css_normalize_length(&self->x1, ctx, 'h');
    y1 = _rsvg_css_normalize_length(&self->y1, ctx, 'v');
    x2 = _rsvg_css_normalize_length(&self->x2, ctx, 'h');
    y2 = _rsvg_css_normalize_length(&self->y2, ctx, 'v');

    rsvg_path_builder_move_to(&builder, x1, y1);
    rsvg_path_builder_line_to(&builder, x2, y2);

    path = rsvg_path_builder_finish(&builder);

    rsvg_state_reinherit_top(ctx, overself->state, dominate);

    rsvg_render_path(ctx, path);
    rsvg_cairo_path_destroy(path);
}

RsvgNode* rsvg_new_line(void) {
    RsvgNodeLine* line;
    line = g_new(RsvgNodeLine, 1);
    _rsvg_node_init(&line->super, RSVG_NODE_TYPE_LINE);
    line->super.draw = _rsvg_node_line_draw;
    line->super.set_atts = _rsvg_node_line_set_atts;
    line->x1 = line->x2 = line->y1 = line->y2 = _rsvg_css_parse_length("0");
    return &line->super;
}

/* Coordinates stay in user units until drawing: one node can render into
 * several viewports. Attribute-only shapes need no separate style storage. */
typedef struct {
    RsvgNode super;
    const char* const* names;
    guint count, attributes;
    RsvgLength* effective;
    RsvgLength specified[];
} BasicShape;

static const char* const rect_names[] = {"x", "y", "width", "height", "rx", "ry"};
static const char* const circle_names[] = {"cx", "cy", "r"};
static const char* const ellipse_names[] = {"cx", "cy", "rx", "ry"};

static void basic_shape_set_atts(RsvgNode* node, RsvgHandle* ctx, RsvgPropertyBag* atts) {
    BasicShape* shape = (BasicShape*)node;
    for (guint i = 0; i < shape->count; i++) {
        const char* name = shape->names[i];
        const char* value = rsvg_property_bag_lookup(atts, name);
        if (value && rsvg_parse_geometry_length(rsvg_geometry_kind(name), value, TRUE, &shape->specified[i]))
            shape->attributes |= 1u << i;
    }
    if (node->id)
        rsvg_defs_register_name(ctx->priv->defs, node->id, node);
    rsvg_parse_style_attrs(ctx, node->state, node->name, node->klass, node->id, atts);
}

/* Called after cascading document or replacement user styles. Do not
 * inherit geometry from a group or carry a previous user override forward. */
void rsvg_basic_shape_update_geometry(RsvgNode* node) {
    BasicShape* shape = (BasicShape*)node;
    RsvgLength* next = NULL;
    if (g_hash_table_size(node->state->styles)) {
        for (guint i = 0; i < shape->count; i++) {
            const char* name = shape->names[i];
            const StyleValueData* css = g_hash_table_lookup(node->state->styles, name);
            RsvgLength length;
            if (!css || (css->origin == RSVG_STYLE_ORIGIN_USER && !css->important && (shape->attributes & (1u << i))))
                continue;
            if (!rsvg_parse_geometry_length(rsvg_geometry_kind(name), css->value, FALSE, &length))
                continue;
            if (!next) {
                next = shape->effective != shape->specified ? shape->effective : g_new(RsvgLength, shape->count);
                memcpy(next, shape->specified, shape->count * sizeof(*next));
            }
            next[i] = length;
        }
    }
    if (!next && shape->effective != shape->specified)
        g_free(shape->effective);
    shape->effective = next ? next : shape->specified;
}

static void basic_shape_free(RsvgNode* node) {
    BasicShape* shape = (BasicShape*)node;
    if (shape->effective != shape->specified)
        g_free(shape->effective);
    _rsvg_node_free(node);
}

static RsvgNode* basic_shape_new(RsvgNodeType type, const char* const* names, guint count) {
    BasicShape* shape = g_malloc0(sizeof(*shape) + count * sizeof(RsvgLength));
    _rsvg_node_init(&shape->super, type);
    shape->super.free = basic_shape_free;
    shape->super.set_atts = basic_shape_set_atts;
    shape->names = names;
    shape->count = count;
    shape->effective = shape->specified;
    for (guint i = 0; i < count; i++)
        if (rsvg_geometry_kind(names[i]) == RSVG_GEOMETRY_AUTO_SIZE)
            shape->specified[i].factor = 'a';
    return &shape->super;
}

static void _rsvg_node_rect_draw(RsvgNode* self, RsvgDrawingCtx* ctx, int dominate) {
    double x, y, w, h, rx, ry;
    double half_w, half_h;
    gboolean rx_valid, ry_valid;
    RsvgPathBuilder builder;
    cairo_path_t* path;
    const RsvgLength* geometry = ((BasicShape*)self)->effective;

    rsvg_state_reinherit_top(ctx, self->state, dominate);
    x = _rsvg_css_normalize_length(&geometry[0], ctx, 'h');
    y = _rsvg_css_normalize_length(&geometry[1], ctx, 'v');

    w = _rsvg_css_normalize_length(&geometry[2], ctx, 'h');
    h = _rsvg_css_normalize_length(&geometry[3], ctx, 'v');
    rx = _rsvg_css_normalize_length(&geometry[4], ctx, 'h');
    ry = _rsvg_css_normalize_length(&geometry[5], ctx, 'v');

    /* Per SVG 1.1, negative width/height are in error and the element is not rendered. */
    if (w < 0. || h < 0.)
        return;

    if (w == 0. || h == 0.)
        return;

    /* Negative rx/ry values are invalid declarations; treat them as unspecified. */
    rx_valid = geometry[4].factor != 'a';
    ry_valid = geometry[5].factor != 'a';
    if (!rx_valid && !ry_valid) {
        rx = 0.;
        ry = 0.;
    }
    else if (!rx_valid) {
        rx = ry;
    }
    else if (!ry_valid) {
        ry = rx;
    }

    half_w = w / 2;
    half_h = h / 2;

    if (rx > half_w)
        rx = half_w;

    if (ry > half_h)
        ry = half_h;

    if (rx == 0)
        ry = 0;
    else if (ry == 0)
        rx = 0;

    if (rx == 0) {
        /* Easy case, no rounded corners */

        rsvg_path_builder_init(&builder, 11);

        rsvg_path_builder_move_to(&builder, x, y);
        rsvg_path_builder_line_to(&builder, x + w, y);
        rsvg_path_builder_line_to(&builder, x + w, y + h);
        rsvg_path_builder_line_to(&builder, x, y + h);
        rsvg_path_builder_line_to(&builder, x, y);
        rsvg_path_builder_close_path(&builder);
    }
    else {
        double top_x1, top_x2, top_y;
        double bottom_x1, bottom_x2, bottom_y;
        double left_x, left_y1, left_y2;
        double right_x, right_y1, right_y2;

        /* Hard case, rounded corners
         *
         *      (top_x1, top_y)                   (top_x2, top_y)
         *     *--------------------------------*
         *    /                                  \
         *   * (left_x, left_y1)                  * (right_x, right_y1)
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   |                                    |
         *   * (left_x, left_y2)                  * (right_x, right_y2)
         *    \                                  /
         *     *--------------------------------*
         *      (bottom_x1, bottom_y)            (bottom_x2, bottom_y)
         */

        top_x1 = x + rx;
        top_x2 = x + w - rx;
        top_y = y;

        bottom_x1 = top_x1;
        bottom_x2 = top_x2;
        bottom_y = y + h;

        left_x = x;
        left_y1 = y + ry;
        left_y2 = y + h - ry;

        right_x = x + w;
        right_y1 = left_y1;
        right_y2 = left_y2;

        rsvg_path_builder_init(&builder, 32); /* an estimate; the arc segments may grow the array anyway */

        rsvg_path_builder_move_to(&builder, top_x1, top_y);
        rsvg_path_builder_line_to(&builder, top_x2, top_y);

        rsvg_path_builder_arc(&builder, top_x2, top_y, rx, ry, 0, FALSE, TRUE, right_x, right_y1);

        rsvg_path_builder_line_to(&builder, right_x, right_y2);

        rsvg_path_builder_arc(&builder, right_x, right_y2, rx, ry, 0, FALSE, TRUE, bottom_x2, bottom_y);

        rsvg_path_builder_line_to(&builder, bottom_x1, bottom_y);

        rsvg_path_builder_arc(&builder, bottom_x1, bottom_y, rx, ry, 0, FALSE, TRUE, left_x, left_y2);

        rsvg_path_builder_line_to(&builder, left_x, left_y1);

        rsvg_path_builder_arc(&builder, left_x, left_y1, rx, ry, 0, FALSE, TRUE, top_x1, top_y);

        rsvg_path_builder_close_path(&builder);
    }

    path = rsvg_path_builder_finish(&builder);

    rsvg_render_path(ctx, path);
    rsvg_cairo_path_destroy(path);
}

RsvgNode* rsvg_new_rect(void) {
    RsvgNode* node = basic_shape_new(RSVG_NODE_TYPE_RECT, rect_names, G_N_ELEMENTS(rect_names));
    node->draw = _rsvg_node_rect_draw;
    return node;
}

static void draw_ellipse(RsvgDrawingCtx* ctx, double cx, double cy, double rx, double ry) {
    RsvgPathBuilder builder;
    cairo_path_t* path;
    /* approximate the equivalent clockwise path using 4 bezier curves */

    rsvg_path_builder_init(&builder, 19);

    rsvg_path_builder_move_to(&builder, cx + rx, cy);

    rsvg_path_builder_curve_to(&builder, cx + rx, cy + ry * RSVG_ARC_MAGIC, cx + rx * RSVG_ARC_MAGIC, cy + ry, cx,
                               cy + ry);

    rsvg_path_builder_curve_to(&builder, cx - rx * RSVG_ARC_MAGIC, cy + ry, cx - rx, cy + ry * RSVG_ARC_MAGIC, cx - rx,
                               cy);

    rsvg_path_builder_curve_to(&builder, cx - rx, cy - ry * RSVG_ARC_MAGIC, cx - rx * RSVG_ARC_MAGIC, cy - ry, cx,
                               cy - ry);

    rsvg_path_builder_curve_to(&builder, cx + rx * RSVG_ARC_MAGIC, cy - ry, cx + rx, cy - ry * RSVG_ARC_MAGIC, cx + rx,
                               cy);

    rsvg_path_builder_close_path(&builder);

    path = rsvg_path_builder_finish(&builder);

    rsvg_render_path(ctx, path);
    rsvg_cairo_path_destroy(path);
}

static void _rsvg_node_circle_draw(RsvgNode* self, RsvgDrawingCtx* ctx, int dominate) {
    const RsvgLength* geometry = ((BasicShape*)self)->effective;
    double cx, cy, r;

    rsvg_state_reinherit_top(ctx, self->state, dominate);
    cx = _rsvg_css_normalize_length(&geometry[0], ctx, 'h');
    cy = _rsvg_css_normalize_length(&geometry[1], ctx, 'v');
    r = _rsvg_css_normalize_length(&geometry[2], ctx, 'o');

    if (r <= 0)
        return;

    draw_ellipse(ctx, cx, cy, r, r);
}

RsvgNode* rsvg_new_circle(void) {
    RsvgNode* node = basic_shape_new(RSVG_NODE_TYPE_CIRCLE, circle_names, G_N_ELEMENTS(circle_names));
    node->draw = _rsvg_node_circle_draw;
    return node;
}

static void _rsvg_node_ellipse_draw(RsvgNode* self, RsvgDrawingCtx* ctx, int dominate) {
    const RsvgLength* geometry = ((BasicShape*)self)->effective;
    double cx, cy, rx, ry;

    rsvg_state_reinherit_top(ctx, self->state, dominate);
    cx = _rsvg_css_normalize_length(&geometry[0], ctx, 'h');
    cy = _rsvg_css_normalize_length(&geometry[1], ctx, 'v');
    rx = _rsvg_css_normalize_length(&geometry[2], ctx, 'h');
    ry = _rsvg_css_normalize_length(&geometry[3], ctx, 'v');

    if (geometry[2].factor == 'a')
        rx = ry;
    else if (geometry[3].factor == 'a')
        ry = rx;
    if (rx <= 0 || ry <= 0)
        return;

    draw_ellipse(ctx, cx, cy, rx, ry);
}

RsvgNode* rsvg_new_ellipse(void) {
    RsvgNode* node = basic_shape_new(RSVG_NODE_TYPE_ELLIPSE, ellipse_names, G_N_ELEMENTS(ellipse_names));
    node->draw = _rsvg_node_ellipse_draw;
    return node;
}
