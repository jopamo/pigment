/* Compiled compound selectors. All retained names and plans belong to one
 * sheet. Nothing in the index points into the scanner or an element. */
#include "config.h"
#include "rsvg-css-engine.h"
#include "rsvg-styles.h"

#include <string.h>

typedef struct _Plan Plan;
typedef struct _RsvgCssAtom {
    union {
        Plan* subjects;
        struct {
            gint32 a, b;
        } position; /* general progressions are tests, never anchors */
    };
    char key[];
} Atom;

struct _Plan {
    Plan* next;
    GHashTable* declarations; /* borrowed from sheet */
    guint specificity, subject_count, count;
    Atom* required[]; /* subject already matched */
};

enum { UNIVERSAL = 1, TAG = 2, CLASS = 4, ID = 8, ATTRIBUTE = 16, STRUCTURAL = 32, POSITION = 64, EXACT = 128 };

static gboolean positional(const Atom* atom) {
    return atom->key[0] == '%' || atom->key[0] == '^';
}

static void atom_free(gpointer data) {
    Atom* atom = data;
    Plan* plan = positional(atom) ? NULL : atom->subjects;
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
    g_clear_pointer(&sheet->exact[0], g_hash_table_destroy);
    g_clear_pointer(&sheet->exact[1], g_hash_table_destroy);
    g_clear_pointer(&sheet->attributes, g_hash_table_destroy);
    g_hash_table_destroy(sheet->atoms);
    g_hash_table_destroy(sheet->declarations);
    g_free(sheet);
}

/* Separators in the compiled right-to-left test sequence; neither can be
 * an interned atom. */
static Atom child, descendant;

typedef struct {
    Atom* atom;
    const char* value;
    guint length;
    guint16* fallback; /* only for a folded substring search */
} Predicate;

enum { OPERAND_SENSITIVE = 1, OPERAND_FOLDED = 2, OPERAND_MANY = 4 };

typedef struct {
    Atom* exemplar; /* one operand, or a representative with the shared prefix */
    guint16 prefix_len, max_operand;
    guint modes;
} OperandIndex;

typedef struct {
    Atom* presence;
    GArray* remaining; /* |=, ^=, $=, *= */
    OperandIndex equal, word;
    guint word_count; /* distinct matchable word atoms */
} AttributeIndex;

G_STATIC_ASSERT(RSVG_MAX_CSS_SELECTOR_LENGTH + 4 <= G_MAXUINT16);

static void attribute_index_free(gpointer data) {
    AttributeIndex* index = data;
    g_clear_pointer(&index->remaining, g_array_unref);
    g_free(index);
}

static char ascii_fold(char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

/* Only inspect predicates for names present on the element. The canonical
 * atom owns the operand bytes, independent of the input and parser scratch. */
static void index_attribute(RsvgCssSheet* sheet, Atom* atom, char* part) {
    char* separator = strchr(part + 3, RSVG_ATTRIBUTE_SEPARATOR);
    const char* value = atom->key + (separator - part) + 1;
    *separator = 0;
    const char* name = part + 3;
    if (strchr(name, ':') || !strcmp(name, "xmlns"))
        return; /* not a null-namespace attribute */
    if (part[1] == '~' && (!*value || strpbrk(value, " \t\r\n\f")))
        return; /* valid selector, but never a single nonempty CSS word */
    if (!sheet->attributes)
        sheet->attributes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, attribute_index_free);
    AttributeIndex* index = g_hash_table_lookup(sheet->attributes, name);
    if (!index) {
        index = g_new0(AttributeIndex, 1);
        g_hash_table_insert(sheet->attributes, g_strdup(name), index);
    }
    if (part[1] == '?') {
        index->presence = atom;
        return;
    }
    if (part[1] == '=' || part[1] == '~') {
        OperandIndex* operands = part[1] == '=' ? &index->equal : &index->word;
        if (part[1] == '~')
            index->word_count++;
        if (operands->exemplar)
            operands->modes |= OPERAND_MANY;
        operands->exemplar = atom;
        operands->prefix_len = value - atom->key;
        operands->max_operand = MAX(operands->max_operand, strlen(value));
        operands->modes |= part[2] == 'i' ? OPERAND_FOLDED : OPERAND_SENSITIVE;
        return;
    }
    if (!index->remaining)
        index->remaining = g_array_new(FALSE, FALSE, sizeof(Predicate));
    Predicate test = {atom, value, strlen(value), NULL};
    if (atom->key[1] == '*' && atom->key[2] == 'i' && test.length) {
        /* The atom allocation includes aligned trailing prefix lengths. */
        test.fallback = (guint16*)(atom->key + ((strlen(atom->key) + 2) & ~(size_t)1));
        test.fallback[0] = 0;
        for (guint i = 1, k = 0; i < test.length; i++) {
            char c = ascii_fold(value[i]);
            while (k && ascii_fold(value[k]) != c)
                k = test.fallback[k - 1];
            if (ascii_fold(value[k]) == c)
                k++;
            test.fallback[i] = k;
        }
    }
    g_array_append_val(index->remaining, test);
}

void rsvg_css_sheet_add_selector(RsvgCssSheet* sheet, const char* key, GHashTable* declarations) {
    /* Every emitted term or relation costs at least one cooked CSS byte. */
    Atom* terms[RSVG_MAX_CSS_SELECTOR_LENGTH];
    guint count = 0, anchor = 0, subject_start = 0, rank = 0, specificity = 0;
    char part[RSVG_MAX_CSS_SELECTOR_LENGTH + 4];
    for (const char* p = key; *p;) {
        const char* end = strchr(p, RSVG_SELECTOR_SEPARATOR);
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (*p == '>' || *p == ' ') {
            terms[count++] = *p == '>' ? &child : &descendant;
            subject_start = count;
            rank = 0;
            p = end + 1; /* never a trailing relation */
            continue;
        }
        memcpy(part, p, len);
        part[len] = 0;
        guint kind = *p == '#'                  ? ID
                     : *p == '.'                ? CLASS
                     : *p == ':'                ? TAG
                     : *p == '['                ? ATTRIBUTE
                     : *p == '!'                ? STRUCTURAL
                     : (*p == '%' || *p == '^') ? POSITION
                     : (*p == '=' || *p == '?') ? EXACT
                                                : UNIVERSAL;
        /* Nine bits per column: at most 256 simple selectors per column. */
        specificity += kind == ID ? 1u << 18 : kind == TAG ? 1 : kind == UNIVERSAL ? 0 : 1u << 9;
        sheet->kinds |= kind;
        /* Equivalent i-operands share an atom, not a declaration map. */
        if (kind == ATTRIBUTE && (part[1] == '=' || part[1] == '~') && part[2] == 'i') {
            for (char* v = strchr(part + 3, RSVG_ATTRIBUTE_SEPARATOR) + 1; *v; v++)
                *v = ascii_fold(*v);
        }
        Atom* atom = g_hash_table_lookup(sheet->atoms, part);
        if (!atom) {
            size_t bytes = len + 1;
            if (kind == ATTRIBUTE && part[1] == '*' && part[2] == 'i')
                bytes = ((bytes + 1) & ~(size_t)1) +
                        sizeof(guint16) * strlen(strchr(part + 3, RSVG_ATTRIBUTE_SEPARATOR) + 1);
            atom = g_malloc(sizeof(*atom) + bytes);
            atom->subjects = NULL;
            memcpy(atom->key, part, len + 1);
            g_hash_table_insert(sheet->atoms, atom->key, atom);
            if (kind == POSITION) {
                /* The parser emitted two canonical, clamped decimal integers. */
                char* comma;
                atom->position.a = g_ascii_strtoll(part + 1, &comma, 10);
                atom->position.b = g_ascii_strtoll(comma + 1, NULL, 10);
            }
            else if (kind == EXACT) {
                gint32 b = g_ascii_strtoll(part + 1, NULL, 10);
                if (b > 0) {
                    GHashTable** index = &sheet->exact[*p == '?'];
                    if (!*index)
                        *index = g_hash_table_new(g_direct_hash, g_direct_equal);
                    g_hash_table_insert(*index, GUINT_TO_POINTER((guint)b), atom);
                }
            }
            else if (kind == ATTRIBUTE)
                index_attribute(sheet, atom, part);
            else if (kind == STRUCTURAL)
                sheet->structural[part[1] - '0'] = atom;
        }
        guint priority = kind == EXACT        ? ID - 1
                         : kind == ATTRIBUTE  ? CLASS
                         : kind == STRUCTURAL ? TAG
                         : kind == POSITION   ? 0
                                              : kind;
        if (priority >= rank) {
            rank = priority;
            anchor = count;
        }
        terms[count++] = atom;
        if (!end)
            break;
        p = end + 1;
    }
    Atom* subject = terms[anchor];
    /* A subject consisting solely of general progressions has no indexed
     * term. Give these plans a universal anchor; #id:nth-child(...) stays on its ID bucket. */
    if (!rank) {
        subject = g_hash_table_lookup(sheet->atoms, "*");
        if (!subject) {
            subject = g_malloc0(sizeof(*subject) + 2);
            memcpy(subject->key, "*", 2);
            g_hash_table_insert(sheet->atoms, subject->key, subject);
        }
        sheet->kinds |= UNIVERSAL;
    }
    Plan* plan = g_malloc(sizeof(*plan) + (count - (rank != 0)) * sizeof(Atom*));
    plan->next = subject->subjects;
    plan->declarations = declarations;
    plan->specificity = specificity;
    plan->count = 0;
    for (guint i = subject_start; i < count; i++)
        if (terms[i] != subject)
            plan->required[plan->count++] = terms[i];
    plan->subject_count = plan->count;
    while (subject_start > 0)
        plan->required[plan->count++] = terms[--subject_start];
    subject->subjects = plan;
    g_hash_table_insert(sheet->declarations, g_strdup(key), declarations);
}

/* Only names present in this sheet enter the set. A long class attribute
 * cannot allocate storage proportional to the number of irrelevant names. */
typedef struct {
    Atom* local[8];
    guint count, forward, reverse;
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

static gboolean matches_term(const Present* set, Atom* term) {
    if (!positional(term))
        return contains(set, term);
    guint position = term->key[0] == '%' ? set->forward : set->reverse;
    if (!position)
        return FALSE;
    gint64 delta = (gint64)position - term->position.b;
    gint32 a = term->position.a;
    if (!delta)
        return TRUE; /* the first term (n = 0) */
    return (delta > 0 ? a > 0 : a < 0) && delta % a == 0;
}

static gboolean record(Present* set, Atom* atom) {
    if (!atom || contains(set, atom))
        return FALSE;
    if (set->count < G_N_ELEMENTS(set->local)) {
        set->local[set->count++] = atom;
        return TRUE;
    }
    if (!set->overflow) {
        set->overflow = g_hash_table_new(g_direct_hash, g_direct_equal);
        for (guint i = 0; i < set->count; i++)
            g_hash_table_add(set->overflow, set->local[i]);
    }
    g_hash_table_add(set->overflow, atom);
    return TRUE;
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

static gboolean attr_equal(const char* a, const char* b, size_t n, gboolean fold) {
    return fold ? !g_ascii_strncasecmp(a, b, n) : !memcmp(a, b, n);
}

static gboolean attribute_matches(const Predicate* test, const char* text, size_t len) {
    char op = test->atom->key[1];
    const char* value = test->value;
    size_t n = test->length;
    gboolean fold = test->atom->key[2] == 'i';
    if (len < n)
        return FALSE;
    if (op == '|')
        return (len == n || text[n] == '-') && attr_equal(text, value, n, fold);
    if (!n)
        return FALSE;
    if (op == '^')
        return attr_equal(text, value, n, fold);
    if (op == '$')
        return attr_equal(text + len - n, value, n, fold);
    /* Remaining operator: substring. */
    if (!fold)
        return strstr(text, value) != NULL;
    for (size_t i = 0, k = 0; i < len; i++) {
        char c = ascii_fold(text[i]);
        while (k && ascii_fold(value[k]) != c)
            k = test->fallback[k - 1];
        if (ascii_fold(value[k]) == c && ++k == n)
            return TRUE;
    }
    return FALSE;
}

/* The prefix and the longest operand come from admitted atoms for this
 * same name, so their combined length fits the compiled term buffer. */
static guint probe_operand(const RsvgCssSheet* sheet,
                           Present* set,
                           const OperandIndex* index,
                           const char* text,
                           size_t len) {
    guint hits = 0;
    char key[RSVG_MAX_CSS_SELECTOR_LENGTH + 4];
    memcpy(key, index->exemplar->key, index->prefix_len);
    char* operand = key + index->prefix_len;
    if (index->modes & OPERAND_SENSITIVE) {
        key[2] = 's';
        memcpy(operand, text, len);
        operand[len] = 0; /* a word may end before the attribute does */
        hits += record(set, g_hash_table_lookup(sheet->atoms, key));
    }
    if (index->modes & OPERAND_FOLDED) {
        key[2] = 'i';
        for (size_t i = 0; i < len; i++)
            operand[i] = ascii_fold(text[i]);
        operand[len] = 0;
        hits += record(set, g_hash_table_lookup(sheet->atoms, key));
    }
    return hits;
}

/* XML attribute values cannot contain vertical tab. Enumerate complete
 * CSS words once for this name, independent of the number of selectors. */
static void match_words(const RsvgCssSheet* sheet, Present* set, const AttributeIndex* index, const char* text) {
    const OperandIndex* words = &index->word;
    guint left = index->word_count;
    while (*text) {
        while (g_ascii_isspace(*text))
            text++;
        const char* start = text;
        while (*text && !g_ascii_isspace(*text))
            text++;
        size_t len = text - start;
        if (!len || len > words->max_operand)
            continue;
        if (words->modes & OPERAND_MANY) {
            /* Repeated words and folded aliases must not exhaust the count. */
            left -= probe_operand(sheet, set, words, start, len);
            if (!left)
                return;
        }
        else if (len == words->max_operand &&
                 attr_equal(start, words->exemplar->key + words->prefix_len, len, words->modes & OPERAND_FOLDED)) {
            record(set, words->exemplar);
            return; /* the only possible hit for this operator and name */
        }
    }
}

static void identify(const RsvgCssSheet* sheet, const RsvgNode* node, Present* set) {
    const char *tag = node->name, *klass = node->klass, *id = node->id;
    if (sheet->kinds & (POSITION | EXACT | STRUCTURAL)) {
        set->forward = node->element_position;
        set->reverse = !node->parent                   ? 1
                       : node->parent->children_closed ? node->parent->element_children - set->forward + 1
                                                       : 0;
        if (sheet->exact[0])
            record(set, g_hash_table_lookup(sheet->exact[0], GUINT_TO_POINTER(set->forward)));
        if (sheet->exact[1] && set->reverse)
            record(set, g_hash_table_lookup(sheet->exact[1], GUINT_TO_POINTER(set->reverse)));
        if (sheet->kinds & STRUCTURAL) {
            if (!node->parent)
                record(set, sheet->structural[RSVG_PSEUDO_ROOT]);
            if (set->forward == 1)
                record(set, sheet->structural[RSVG_PSEUDO_FIRST]);
            if (set->reverse == 1) {
                record(set, sheet->structural[RSVG_PSEUDO_LAST]);
                if (set->forward == 1)
                    record(set, sheet->structural[RSVG_PSEUDO_ONLY]);
            }
        }
    }
    if (sheet->attributes && node->atts) {
        for (const char** entry = node->atts; *entry; entry += 2) {
            const AttributeIndex* index = g_hash_table_lookup(sheet->attributes, entry[0]);
            if (!index)
                continue;
            record(set, index->presence);
            size_t len = index->remaining ? strlen(entry[1]) : 0;
            if (index->equal.modes & OPERAND_MANY) {
                if (!index->remaining)
                    len = strnlen(entry[1], index->equal.max_operand + 1);
                if (len <= index->equal.max_operand)
                    probe_operand(sheet, set, &index->equal, entry[1], len);
            }
            else if (index->equal.exemplar) {
                /* No hash or key construction for a single operand. */
                const char* operand = index->equal.exemplar->key + index->equal.prefix_len;
                if (!(index->equal.modes & OPERAND_FOLDED ? g_ascii_strcasecmp(entry[1], operand)
                                                          : strcmp(entry[1], operand)))
                    record(set, index->equal.exemplar);
            }
            if (index->word.exemplar)
                match_words(sheet, set, index, entry[1]);
            if (!index->remaining)
                continue;
            for (guint i = 0; i < index->remaining->len; i++) {
                const Predicate* test = &g_array_index(index->remaining, Predicate, i);
                if (attribute_matches(test, entry[1], len))
                    record(set, test->atom);
            }
        }
    }
    if (sheet->kinds & UNIVERSAL)
        record(set, g_hash_table_lookup(sheet->atoms, "*"));
    if ((sheet->kinds & TAG) && tag)
        probe(sheet, set, ':', tag, strlen(tag));
    if ((sheet->kinds & ID) && id)
        probe(sheet, set, '#', id, strlen(id));
    if ((sheet->kinds & CLASS) && klass) {
        const char* p = klass;
        while (*p) {
            while (g_ascii_isspace(*p))
                p++;
            const char* start = p;
            while (*p && !g_ascii_isspace(*p))
                p++;
            if (start != p)
                probe(sheet, set, '.', start, p - start);
        }
    }
}

typedef struct {
    const RsvgCssSheet* sheet;
    const RsvgNode* next;
    GArray* levels; /* populated only after a matching relational subject */
} Ancestors;

static const Present* ancestor_at(Ancestors* ancestors, guint depth) {
    if (ancestors->levels && depth < ancestors->levels->len)
        return &g_array_index(ancestors->levels, Present, depth);
    /* Callers visit new levels sequentially. */
    if (!ancestors->next)
        return NULL;
    if (!ancestors->levels)
        ancestors->levels = g_array_new(FALSE, FALSE, sizeof(Present));
    Present level = {0};
    identify(ancestors->sheet, ancestors->next, &level);
    ancestors->next = ancestors->next->parent;
    g_array_append_val(ancestors->levels, level);
    return &g_array_index(ancestors->levels, Present, depth);
}

/* Match whole child chains, nearest first. Once a chain matches, a more
 * distant occurrence could only remove ancestor choices for the next chain.
 * No recursion/backtracking across descendant combinators. */
static gboolean matches_ancestry(Ancestors* ancestors, const Plan* plan) {
    guint i = plan->subject_count, depth = 0;
    while (i < plan->count) {
        gboolean search = plan->required[i++] == &descendant;
        guint chain = i, start = depth;
        for (;;) {
            const Present* level = ancestor_at(ancestors, depth);
            if (!level)
                return FALSE;
            Atom* term = plan->required[i];
            if (!matches_term(level, term)) {
                if (!search)
                    return FALSE;
                i = chain;
                depth = ++start;
                continue;
            }
            if (++i == plan->count)
                return TRUE;
            if (plan->required[i] == &descendant) {
                depth++;
                break;
            }
            if (plan->required[i] == &child) {
                depth++;
                i++;
            }
        }
    }
    return TRUE;
}

static void collect(GArray** values, const Present* set, Atom* subject, RsvgStyleOrigin origin, Ancestors* ancestors) {
    for (Plan* plan = subject->subjects; plan; plan = plan->next) {
        guint i = 0;
        while (i < plan->subject_count && matches_term(set, plan->required[i]))
            i++;
        if (i != plan->subject_count || (i < plan->count && !matches_ancestry(ancestors, plan)))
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

static void match_sheet(const RsvgCssSheet* sheet, RsvgStyleOrigin origin, const RsvgNode* node, GArray** values) {
    Present set = {0};
    identify(sheet, node, &set);
    Ancestors ancestors = {.sheet = sheet, .next = node->parent};
    if (set.overflow) {
        GHashTableIter iter;
        gpointer atom;
        g_hash_table_iter_init(&iter, set.overflow);
        while (g_hash_table_iter_next(&iter, &atom, NULL))
            collect(values, &set, atom, origin, &ancestors);
        g_hash_table_destroy(set.overflow);
    }
    else
        for (guint i = 0; i < set.count; i++)
            collect(values, &set, set.local[i], origin, &ancestors);
    if (ancestors.levels) {
        for (guint i = 0; i < ancestors.levels->len; i++)
            g_clear_pointer(&g_array_index(ancestors.levels, Present, i).overflow, g_hash_table_destroy);
        g_array_free(ancestors.levels, TRUE);
    }
}

void rsvg_css_apply_matching(RsvgCssEngine* engine, RsvgNode* node) {
    if (!node->name)
        return; /* character data is not a selector subject */
    GArray* values = NULL;
    if (engine->doc_sheet->kinds)
        match_sheet(engine->doc_sheet, RSVG_STYLE_ORIGIN_AUTHOR, node, &values);
    if (engine->user_sheet->kinds)
        match_sheet(engine->user_sheet, RSVG_STYLE_ORIGIN_USER, node, &values);
    if (values) {
        g_array_sort(values, compare_styles);
        for (guint n = 0; n < values->len; n++) {
            const MatchedStyle* match = &g_array_index(values, MatchedStyle, n);
            rsvg_parse_style_pair(engine->ctx, node->state, match->property, match->value->value,
                                  match->value->important, match->origin);
        }
        g_array_free(values, TRUE);
    }
}
