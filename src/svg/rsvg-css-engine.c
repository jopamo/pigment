/*
   rsvg-css-engine.c: CSS Engine Abstraction

   Copyright (C) 2026 ...
*/

#include "config.h"
#include "rsvg-css-engine.h"
#include "rsvg-styles.h"
#include "rsvg-css.h"

#include <string.h>

/* Keep the engine layout reachable through exported helper types unchanged. */
typedef struct {
    RsvgCssEngine engine;
    size_t document_order;
} RsvgCssEngineStorage;

RsvgCssEngine* rsvg_css_engine_new_with_allocator(RsvgHandle* ctx, const RsvgCssAllocator* allocator) {
    RsvgCssEngine* engine;
    if (allocator == NULL || allocator->allocate == NULL || allocator->resize == NULL || allocator->release == NULL)
        return NULL;

    RsvgCssEngineStorage* storage = g_new0(RsvgCssEngineStorage, 1);
    engine = &storage->engine;
    engine->allocator = *allocator;
    engine->ctx = ctx;
    engine->doc_sheet = rsvg_css_sheet_new();
    engine->user_sheet = rsvg_css_sheet_new();
    return engine;
}

size_t* rsvg_css_engine_document_order(RsvgCssEngine* engine) {
    return &((RsvgCssEngineStorage*)engine)->document_order;
}

void rsvg_css_engine_free(RsvgCssEngine* engine) {
    if (engine == NULL)
        return;
    rsvg_css_sheet_free(engine->doc_sheet);
    rsvg_css_sheet_free(engine->user_sheet);
    g_free(engine);
}

void rsvg_css_define_style(RsvgCssSheet* sheet,
                           const gchar* selector,
                           const gchar* style_name,
                           const gchar* style_value,
                           gboolean important,
                           size_t source_order) {
    GHashTable* styles;
    gboolean need_insert = FALSE;
    RsvgLength shift;

    if (g_str_equal(style_name, "baseline-shift") && !rsvg_css_parse_baseline_shift(style_value, &shift))
        return;

    RsvgGeometryKind geometry = rsvg_geometry_kind(style_name);
    if (geometry != RSVG_GEOMETRY_NONE && !rsvg_parse_geometry_length(geometry, style_value, FALSE, &shift))
        return;

    styles = g_hash_table_lookup(sheet->declarations, selector);
    if (styles == NULL) {
        styles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)rsvg_style_value_data_free);
        rsvg_css_sheet_add_selector(sheet, selector, styles);
        need_insert = TRUE;
    }
    else {
        StyleValueData* current_value = g_hash_table_lookup(styles, style_name);
        if (current_value == NULL || !current_value->important || important)
            need_insert = TRUE;
    }

    if (need_insert) {
        StyleValueData* value = rsvg_style_value_data_new(style_value, important);
        value->source_order = source_order;
        g_hash_table_insert(styles, (gpointer)g_strdup(style_name), value);
    }
}

static void* scratch_alloc(void* context G_GNUC_UNUSED, size_t bytes) {
    return g_try_malloc(bytes);
}
static void* scratch_resize(void* context G_GNUC_UNUSED, void* ptr, size_t bytes) {
    return g_try_realloc(ptr, bytes);
}
static void scratch_release(void* context G_GNUC_UNUSED, void* ptr) {
    g_free(ptr);
}

RsvgCssEngine* rsvg_css_engine_new(RsvgHandle* ctx) {
    const RsvgCssAllocator allocator = {NULL, scratch_alloc, scratch_resize, scratch_release};
    return rsvg_css_engine_new_with_allocator(ctx, &allocator);
}

gboolean rsvg_css_engine_parse_stylesheet(RsvgCssEngine* engine, const char* data, size_t len) {
    if (engine) {
        return rsvg_css_engine_parse_into_props(engine, engine->doc_sheet, data, len, TRUE);
    }
    return FALSE;
}

gboolean rsvg_css_engine_set_user_stylesheet(RsvgCssEngine* engine, const char* data, size_t len) {
    if (engine) {
        RsvgCssSheet* new_props = rsvg_css_sheet_new();
        gboolean ok = rsvg_css_engine_parse_into_props(engine, new_props, data, len, FALSE);

        if (!ok) {
            rsvg_css_sheet_free(new_props);
            return FALSE;
        }

        rsvg_css_sheet_free(engine->user_sheet);
        engine->user_sheet = new_props;
        return TRUE;
    }
    return FALSE;
}

void rsvg_css_engine_apply_styles(RsvgCssEngine* engine,
                                  RsvgNode* node,
                                  RsvgState* state,
                                  const char* tag,
                                  const char* klass,
                                  const char* id,
                                  RsvgPropertyBag* atts) {
    if (engine == NULL)
        return;

    if (atts != NULL && rsvg_property_bag_size(atts) > 0)
        rsvg_parse_style_pairs(engine->ctx, state, atts);

    rsvg_css_apply_matching(engine, state, tag, klass, id);

    if (atts != NULL && rsvg_property_bag_size(atts) > 0) {
        const char* value;

        if ((value = rsvg_property_bag_lookup(atts, "style")) != NULL && !rsvg_css_parse_inline(engine, state, value))
            g_warning("Inline style exceeds CSS parser limits");
        if ((value = rsvg_property_bag_lookup(atts, "transform")) != NULL)
            rsvg_parse_transform_attr(engine->ctx, state, value);
    }
    else if (node != NULL && node->style_attr != NULL && !rsvg_css_parse_inline(engine, state, node->style_attr)) {
        g_warning("Inline style exceeds CSS parser limits");
    }
}
