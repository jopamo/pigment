/* Compiled compound selectors. All retained names and plans belong to one
 * sheet. Nothing in the index points into the scanner or an element. */
#include "config.h"
#include "rsvg-css-engine.h"
#include "rsvg-styles.h"

#include <string.h>

typedef struct _Plan Plan;
typedef struct {
    Plan* subjects;
    char key[];
} Atom;

struct _Plan {
    Plan* next;
    GHashTable* declarations; /* borrowed from sheet */
    guint specificity, count;
    Atom* required[]; /* subject already matched */
};

enum { UNIVERSAL = 1, TAG = 2, CLASS = 4, ID = 8 };

static void atom_free(gpointer data) {
    Atom* atom = data;
    Plan* plan = atom->subjects;
    while (plan) {
        Plan* next = plan->next;
        g_free(plan);
        plan = next;
    }
    g_free(atom);
}

RsvgCssSheet* rsvg_css_sheet_new(void) {
    RsvgCssSheet* sheet = g_new0(RsvgCssSheet, 1);
    sheet->declarations = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_destroy);
    sheet->atoms = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, atom_free);
    return sheet;
}

void rsvg_css_sheet_free(RsvgCssSheet* sheet) {
    g_hash_table_destroy(sheet->atoms);
    g_hash_table_destroy(sheet->declarations);
    g_free(sheet);
}

void rsvg_css_sheet_add_selector(RsvgCssSheet* sheet, const char* key, GHashTable* declarations) {
    /* Each class/ID costs at least two selector bytes. There is at most one tag. */
    Atom* terms[1 + RSVG_MAX_CSS_SELECTOR_LENGTH / 2];
    guint count = 0, anchor = 0, rank = 0, specificity = 0;
    char part[RSVG_MAX_CSS_SELECTOR_LENGTH + 2];
    for (const char* p = key; *p;) {
        const char* end = strchr(p, RSVG_SELECTOR_SEPARATOR);
        size_t len = end ? (size_t)(end - p) : strlen(p);
        memcpy(part, p, len);
        part[len] = 0;
        guint kind = *p == '#' ? ID : *p == '.' ? CLASS : *p == ':' ? TAG : UNIVERSAL;
        /* Nine bits per column: at most 256 simple selectors per column. */
        specificity += kind == ID ? 1u << 18 : kind == CLASS ? 1u << 9 : kind == TAG;
        sheet->kinds |= kind;
        Atom* atom = g_hash_table_lookup(sheet->atoms, part);
        if (!atom) {
            atom = g_malloc(sizeof(*atom) + len + 1);
            atom->subjects = NULL;
            memcpy(atom->key, part, len + 1);
            g_hash_table_insert(sheet->atoms, atom->key, atom);
        }
        if (kind >= rank) {
            rank = kind;
            anchor = count;
        }
        terms[count++] = atom;
        if (!end)
            break;
        p = end + 1;
    }
    Atom* subject = terms[anchor];
    Plan* plan = g_malloc(sizeof(*plan) + (count - 1) * sizeof(Atom*));
    plan->next = subject->subjects;
    plan->declarations = declarations;
    plan->specificity = specificity;
    plan->count = 0;
    for (guint i = 0; i < count; i++)
        if (terms[i] != subject)
            plan->required[plan->count++] = terms[i];
    subject->subjects = plan;
    g_hash_table_insert(sheet->declarations, g_strdup(key), declarations);
}

/* Only names present in this sheet enter the set. A long class attribute
 * cannot allocate storage proportional to the number of irrelevant names. */
typedef struct {
    Atom* local[8];
    guint count;
    GHashTable* overflow;
} Present;

static gboolean contains(const Present* set, Atom* atom) {
    if (set->overflow)
        return g_hash_table_contains(set->overflow, atom);
    for (guint i = 0; i < set->count; i++)
        if (set->local[i] == atom)
            return TRUE;
    return FALSE;
}

static void record(Present* set, Atom* atom) {
    if (!atom || contains(set, atom))
        return;
    if (set->count < G_N_ELEMENTS(set->local)) {
        set->local[set->count++] = atom;
        return;
    }
    if (!set->overflow) {
        set->overflow = g_hash_table_new(g_direct_hash, g_direct_equal);
        for (guint i = 0; i < set->count; i++)
            g_hash_table_add(set->overflow, set->local[i]);
    }
    g_hash_table_add(set->overflow, atom);
}

static void probe(const RsvgCssSheet* sheet, Present* set, char kind, const char* name, size_t len) {
    if (len > RSVG_MAX_CSS_SELECTOR_LENGTH)
        return;
    char key[RSVG_MAX_CSS_SELECTOR_LENGTH + 2];
    key[0] = kind;
    memcpy(key + 1, name, len);
    key[len + 1] = 0;
    record(set, g_hash_table_lookup(sheet->atoms, key));
}

typedef struct {
    const char* property;
    const StyleValueData* value;
    RsvgStyleOrigin origin;
    guint specificity;
} MatchedStyle;

static gint compare_styles(gconstpointer a, gconstpointer b) {
    const MatchedStyle* left = a;
    const MatchedStyle* right = b;
    if (left->specificity != right->specificity)
        return left->specificity < right->specificity ? -1 : 1;
    if (left->value->source_order != right->value->source_order)
        return left->value->source_order < right->value->source_order ? -1 : 1;
    return 0;
}

static void collect(GArray** values, const Present* set, Atom* subject, RsvgStyleOrigin origin) {
    for (Plan* plan = subject->subjects; plan; plan = plan->next) {
        guint i = 0;
        while (i < plan->count && contains(set, plan->required[i]))
            i++;
        if (i != plan->count)
            continue;
        if (!*values)
            *values = g_array_new(FALSE, FALSE, sizeof(MatchedStyle));
        GHashTableIter iter;
        gpointer property, value;
        g_hash_table_iter_init(&iter, plan->declarations);
        while (g_hash_table_iter_next(&iter, &property, &value)) {
            MatchedStyle match = {property, value, origin, plan->specificity};
            g_array_append_val(*values, match);
        }
    }
}

static void match_sheet(const RsvgCssSheet* sheet,
                        RsvgStyleOrigin origin,
                        const char* tag,
                        const char* klass,
                        const char* id,
                        GArray** values) {
    Present set = {0};
    if (sheet->kinds & UNIVERSAL)
        record(&set, g_hash_table_lookup(sheet->atoms, "*"));
    if ((sheet->kinds & TAG) && tag)
        probe(sheet, &set, ':', tag, strlen(tag));
    if ((sheet->kinds & ID) && id)
        probe(sheet, &set, '#', id, strlen(id));
    if ((sheet->kinds & CLASS) && klass) {
        const char* p = klass;
        while (*p) {
            while (g_ascii_isspace(*p))
                p++;
            const char* start = p;
            while (*p && !g_ascii_isspace(*p))
                p++;
            if (start != p)
                probe(sheet, &set, '.', start, p - start);
        }
    }
    if (set.overflow) {
        GHashTableIter iter;
        gpointer atom;
        g_hash_table_iter_init(&iter, set.overflow);
        while (g_hash_table_iter_next(&iter, &atom, NULL))
            collect(values, &set, atom, origin);
        g_hash_table_destroy(set.overflow);
    }
    else
        for (guint i = 0; i < set.count; i++)
            collect(values, &set, set.local[i], origin);
}

void rsvg_css_apply_matching(RsvgCssEngine* engine,
                             RsvgState* state,
                             const char* tag,
                             const char* klass,
                             const char* id) {
    GArray* values = NULL;
    if (engine->doc_sheet->kinds)
        match_sheet(engine->doc_sheet, RSVG_STYLE_ORIGIN_AUTHOR, tag, klass, id, &values);
    if (engine->user_sheet->kinds)
        match_sheet(engine->user_sheet, RSVG_STYLE_ORIGIN_USER, tag, klass, id, &values);
    if (values) {
        g_array_sort(values, compare_styles);
        for (guint n = 0; n < values->len; n++) {
            const MatchedStyle* match = &g_array_index(values, MatchedStyle, n);
            rsvg_parse_style_pair(engine->ctx, state, match->property, match->value->value, match->value->important,
                                  match->origin);
        }
        g_array_free(values, TRUE);
    }
}
