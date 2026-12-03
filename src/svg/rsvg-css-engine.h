/*
   rsvg-css-engine.h: CSS Engine Abstraction

   Copyright (C) 2026 ...
*/

#ifndef RSVG_CSS_ENGINE_H
#define RSVG_CSS_ENGINE_H

#include <glib.h>
#include <glib-object.h>
#include "rsvg-private.h"

G_BEGIN_DECLS

/* Private scratch allocator. Preserve the engine layout reachable through SVG types. */
typedef struct {
    void* context;
    void* (*allocate)(void*, size_t);
    void* (*resize)(void*, void*, size_t);
    void (*release)(void*, void*);
} RsvgCssAllocator;

typedef enum {
    RSVG_PSEUDO_ROOT,
    RSVG_PSEUDO_FIRST,
    RSVG_PSEUDO_LAST,
    RSVG_PSEUDO_ONLY,
    RSVG_PSEUDO_COUNT
} RsvgStructuralPseudo;

/* Entries in the atom index and the declaration map share a sheet lifetime. */
typedef struct {
    GHashTable* declarations;
    GHashTable* atoms;
    GHashTable* attributes; /* optional name -> compiled predicates */
    struct _RsvgCssAtom* structural[RSVG_PSEUDO_COUNT]; /* borrowed from atoms */
    GHashTable* exact[2];                               /* optional forward/reverse ordinal -> borrowed atom */
    unsigned kinds;
} RsvgCssSheet;

/* Invalid in UTF-8, so decoded CSS identifiers can never contain the separator. */
#define RSVG_SELECTOR_SEPARATOR 0xff
#define RSVG_ATTRIBUTE_SEPARATOR 0xfe

struct _RsvgCssEngine {
    RsvgHandle* ctx;
    RsvgCssSheet* doc_sheet;
    RsvgCssSheet* user_sheet;
    /* Conservative retained-style charges across document style elements.
       A replacement sheet is charged while the old user sheet is still live. */
    size_t doc_retained, user_retained;
    RsvgCssAllocator allocator; /* fixed before the first parser allocation */
};

#define RSVG_MAX_CSS_SIZE (1024 * 1024) /* 1MB */
#define RSVG_MAX_CSS_RULES 5000
#define RSVG_MAX_CSS_DECLARATIONS 50000
#define RSVG_MAX_CSS_SELECTOR_LENGTH 512

G_GNUC_INTERNAL
RsvgCssSheet* rsvg_css_sheet_new(void);
G_GNUC_INTERNAL
void rsvg_css_sheet_free(RsvgCssSheet* sheet);
G_GNUC_INTERNAL
void rsvg_css_sheet_add_selector(RsvgCssSheet* sheet, const char* key, GHashTable* declarations);
G_GNUC_INTERNAL
void rsvg_css_apply_matching(RsvgCssEngine* engine, RsvgNode* node);

G_GNUC_INTERNAL
gboolean rsvg_css_engine_parse_into_props(RsvgCssEngine* engine,
                                          RsvgCssSheet* sheet,
                                          const char* data,
                                          size_t len,
                                          gboolean emit_warnings);

G_GNUC_INTERNAL
gboolean rsvg_css_parse_inline(RsvgCssEngine* engine, RsvgState* state, const char* str);

G_GNUC_INTERNAL
void rsvg_css_define_style(RsvgCssSheet* sheet,
                           const gchar* selector,
                           const gchar* style_name,
                           const gchar* style_value,
                           gboolean important,
                           size_t source_order);

G_GNUC_INTERNAL
void rsvg_css_engine_free(RsvgCssEngine* engine);

G_GNUC_INTERNAL
gboolean rsvg_css_engine_parse_stylesheet(RsvgCssEngine* engine, const char* data, size_t len);

G_GNUC_INTERNAL
gboolean rsvg_css_engine_set_user_stylesheet(RsvgCssEngine* engine, const char* data, size_t len);

G_GNUC_INTERNAL
void rsvg_css_engine_apply_styles(RsvgCssEngine* engine, RsvgNode* node, RsvgPropertyBag* atts);

G_GNUC_INTERNAL
RsvgCssEngine* rsvg_css_engine_new(RsvgHandle* ctx);

G_GNUC_INTERNAL
size_t* rsvg_css_engine_document_order(RsvgCssEngine* engine);

/* Internal constructor for deterministic allocator-failure qualification.
   The borrowed allocator context outlives the returned engine. */
G_GNUC_INTERNAL
RsvgCssEngine* rsvg_css_engine_new_with_allocator(RsvgHandle* ctx, const RsvgCssAllocator* allocator);

G_END_DECLS

#endif /* RSVG_CSS_ENGINE_H */
