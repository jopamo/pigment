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

typedef struct {
    const char* property;
    const StyleValueData* value;
    RsvgStyleOrigin origin;
    guint specificity;
} MatchedStyle;

typedef struct {
    RsvgCssEngine* engine;
    GArray* values;
    GHashTable* selectors;
} StyleMatches;

static gint compare_styles(gconstpointer a, gconstpointer b) {
    const MatchedStyle* left = a;
    const MatchedStyle* right = b;
    if (left->specificity != right->specificity)
        return left->specificity < right->specificity ? -1 : 1;
    if (left->value->source_order != right->value->source_order)
        return left->value->source_order < right->value->source_order ? -1 : 1;
    return 0;
}

static GHashTable* rsvg_css_rules_new(void) {
    return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_destroy);
}

static void collect_styles(StyleMatches* matches, const char* target, guint specificity) {
    GHashTable* props[] = {matches->engine->doc_css_props, matches->engine->user_css_props};
    GHashTable* styles[] = {g_hash_table_lookup(props[0], target), g_hash_table_lookup(props[1], target)};
    if (!styles[0] && !styles[1])
        return;

    if (!matches->values) {
        matches->values = g_array_new(FALSE, FALSE, sizeof(MatchedStyle));
        matches->selectors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    if (g_hash_table_contains(matches->selectors, target))
        return;
    g_hash_table_add(matches->selectors, g_strdup(target));
    for (guint origin = 0; origin < G_N_ELEMENTS(styles); origin++) {
        if (!styles[origin])
            continue;
        GHashTableIter iter;
        gpointer property, value;
        g_hash_table_iter_init(&iter, styles[origin]);
        while (g_hash_table_iter_next(&iter, &property, &value)) {
            MatchedStyle match = {property, value, origin, specificity};
            g_array_append_val(matches->values, match);
        }
    }
}

RsvgCssEngine* rsvg_css_engine_new_with_allocator(RsvgHandle* ctx, const RsvgCssAllocator* allocator) {
    RsvgCssEngine* engine;
    if (allocator == NULL || allocator->allocate == NULL || allocator->resize == NULL || allocator->release == NULL)
        return NULL;

    RsvgCssEngineStorage* storage = g_new0(RsvgCssEngineStorage, 1);
    engine = &storage->engine;
    engine->allocator = *allocator;
    engine->ctx = ctx;
    engine->doc_css_props = rsvg_css_rules_new();
    engine->user_css_props = rsvg_css_rules_new();
    return engine;
}

size_t* rsvg_css_engine_document_order(RsvgCssEngine* engine) {
    return &((RsvgCssEngineStorage*)engine)->document_order;
}

void rsvg_css_engine_free(RsvgCssEngine* engine) {
    if (engine == NULL)
        return;
    g_hash_table_destroy(engine->doc_css_props);
    g_hash_table_destroy(engine->user_css_props);
    g_free(engine);
}

void rsvg_css_define_style(GHashTable* css_props,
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

    styles = g_hash_table_lookup(css_props, selector);
    if (styles == NULL) {
        styles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)rsvg_style_value_data_free);
        g_hash_table_insert(css_props, (gpointer)g_strdup(selector), styles);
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
        return rsvg_css_engine_parse_into_props(engine, engine->doc_css_props, data, len, TRUE);
    }
    return FALSE;
}

gboolean rsvg_css_engine_set_user_stylesheet(RsvgCssEngine* engine, const char* data, size_t len) {
    if (engine) {
        GHashTable* new_props = rsvg_css_rules_new();
        gboolean ok = rsvg_css_engine_parse_into_props(engine, new_props, data, len, FALSE);

        if (!ok) {
            g_hash_table_destroy(new_props);
            return FALSE;
        }

        g_hash_table_destroy(engine->user_css_props);
        engine->user_css_props = new_props;
        return TRUE;
    }
    return FALSE;
}

/* emit_rule limits stored selector keys to RSVG_MAX_CSS_SELECTOR_LENGTH bytes.
   Build from the suffix so an oversized tag prefix cannot hide a shorter match. */
static void collect_target(StyleMatches* matches,
                           const char* tag,
                           size_t tag_len,
                           const char* klass,
                           size_t class_len,
                           const char* id,
                           size_t id_len) {
    char key[RSVG_MAX_CSS_SELECTOR_LENGTH + 1];
    char* p = key + sizeof(key) - 1;
    guint specificity = klass ? (id ? 6 : 2) : 4;
    *p = '\0';
    if (id) {
        if (id_len >= (size_t)(p - key))
            return;
        p -= id_len;
        memcpy(p, id, id_len);
        *--p = '#';
    }
    if (klass) {
        if (class_len >= (size_t)(p - key))
            return;
        p -= class_len;
        memcpy(p, klass, class_len);
        *--p = '.';
    }
    collect_styles(matches, p, specificity);
    if (tag && tag_len <= (size_t)(p - key)) {
        p -= tag_len;
        memcpy(p, tag, tag_len);
        collect_styles(matches, p, specificity + 1);
    }
}

void rsvg_css_engine_apply_styles(RsvgCssEngine* engine,
                                  RsvgNode* node,
                                  RsvgState* state,
                                  const char* tag,
                                  const char* klass,
                                  const char* id,
                                  RsvgPropertyBag* atts) {
    StyleMatches matches = {.engine = engine};

    if (engine == NULL)
        return;

    /* A tag must not introduce a class, id or universal selector into a key. */
    size_t tag_len = tag ? strcspn(tag, ".#*") : 0;
    if (tag && (tag[tag_len] || tag_len > RSVG_MAX_CSS_SELECTOR_LENGTH))
        tag = NULL;
    size_t id_len = id ? strlen(id) : 0;

    if (atts != NULL && rsvg_property_bag_size(atts) > 0)
        rsvg_parse_style_pairs(engine->ctx, state, atts);

    /* * */
    collect_styles(&matches, "*", 0);

    /* tag */
    if (tag)
        collect_styles(&matches, tag, 1);

    for (const char* p = klass; p && *p;) {
        while (g_ascii_isspace(*p))
            ++p;
        const char* start = p;
        gboolean unambiguous = TRUE;
        while (*p && !g_ascii_isspace(*p)) {
            if (*p++ == '#')
                unambiguous = FALSE;
        }
        if (start == p || !unambiguous)
            continue;
        size_t len = (size_t)(p - start);
        collect_target(&matches, tag, tag_len, start, len, NULL, 0);
        if (id)
            collect_target(&matches, tag, tag_len, start, len, id, id_len);
    }
    if (id)
        collect_target(&matches, tag, tag_len, NULL, 0, id, id_len);

    if (matches.values) {
        g_array_sort(matches.values, compare_styles);
        for (guint n = 0; n < matches.values->len; n++) {
            const MatchedStyle* match = &g_array_index(matches.values, MatchedStyle, n);
            rsvg_parse_style_pair(engine->ctx, state, match->property, match->value->value, match->value->important,
                                  match->origin);
        }
        g_array_free(matches.values, TRUE);
        g_hash_table_destroy(matches.selectors);
    }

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
