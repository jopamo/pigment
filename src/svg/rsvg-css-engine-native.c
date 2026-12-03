/* Native, consumer-scoped stylesheet adapter. No libcroco objects. */
#include "config.h"
#include "rsvg-css-engine.h"
#include "rsvg-styles.h"

#include <string.h>
#include "liblexa2/css.h"

#define RSVG_MAX_CSS_AGGREGATE (16u * RSVG_MAX_CSS_SIZE)
#define RSVG_MAX_CSS_IMPORT_DEPTH 8
#define RSVG_MAX_CSS_CONDITION_DEPTH 32

typedef struct {
    RsvgCssEngine* engine;
    RsvgCssSheet* sheet;
    GHashTable* imports; /* active URI keys, not a resource cache */
    size_t input_left, memory_left, work_left, tokens_left;
    size_t rules, declarations;
    size_t new_user_retained;
    size_t source_order;
    size_t* document_order;
    gboolean document_sheet;
} ParseSession;

/* Nested imports share the session. Input and work are cumulative; release
 * only the allocated scratch capacity when its owner finishes. */
static gboolean take(size_t* left, size_t amount) {
    if (amount > *left)
        return FALSE;
    *left -= amount;
    return TRUE;
}

#define CSS_MEMORY_LIMIT (64u * 1024u * 1024u)
#define CSS_TOKEN_BYTES (16u * 1024u * 1024u)
#define CSS_NAME_BYTES (1024u * 1024u)
#define CSS_BLOCK_DEPTH 4096u

typedef struct {
    ParseSession* session;
    size_t stride, count, capacity; /* capacity in bytes, count in elements */
    uint8_t* data;
} Scratch;

static gboolean reserve(Scratch* buffer, size_t needed) {
    if (needed <= buffer->capacity)
        return TRUE;
    if (needed > CSS_MEMORY_LIMIT)
        return FALSE;
    size_t bytes = buffer->capacity ? buffer->capacity : 16;
    while (bytes < needed)
        bytes *= 2; /* Both the limit and each capacity are powers of two. */
    ParseSession* session = buffer->session;
    size_t growth = bytes - buffer->capacity;
    if (growth > session->memory_left)
        return FALSE;
    const RsvgCssAllocator* a = &session->engine->allocator;
    void* next = buffer->data ? a->resize(a->context, buffer->data, bytes) : a->allocate(a->context, bytes);
    if (!next)
        return FALSE;
    session->memory_left -= growth;
    buffer->data = next;
    buffer->capacity = bytes;
    return TRUE;
}

static gboolean push(Scratch* buffer, const void* item) {
    /* count * stride <= capacity <= CSS_MEMORY_LIMIT; strides are fixed, small record sizes. */
    size_t used = buffer->count * buffer->stride;
    if (!reserve(buffer, used + buffer->stride))
        return FALSE;
    memcpy(buffer->data + used, item, buffer->stride);
    buffer->count++;
    return TRUE;
}

static void* entry_at(const Scratch* buffer, size_t index) {
    return index < buffer->count ? buffer->data + index * buffer->stride : NULL;
}

static void drop(Scratch* buffer) {
    if (buffer->data) {
        const RsvgCssAllocator* a = &buffer->session->engine->allocator;
        a->release(a->context, buffer->data);
        buffer->session->memory_left += buffer->capacity;
    }
}

typedef struct {
    size_t at, after;
} RuleFrame;

typedef struct {
    size_t first, end; /* Prelude, excluding the at-keyword. */
    size_t body_after; /* Zero for a statement or an ignored qualified rule. */
    size_t commas;     /* top-level only; bounded before preparing a qualified rule */
} SheetRule;

static gboolean parse_sheet(ParseSession* session, const char* source, size_t length, unsigned depth);

static gboolean keyword(lxa2_span text, const char* word) {
    size_t length = strlen(word);
    if (text.size != length)
        return FALSE;
    for (size_t i = 0; i < length; i++) {
        uint8_t c = text.data[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != word[i])
            return FALSE;
    }
    return TRUE;
}

static void fold_property_name(char* name, size_t len) {
    if (len >= 2 && !memcmp(name, "--", 2))
        return;
    for (size_t i = 0; i < len; i++)
        if (name[i] >= 'A' && name[i] <= 'Z')
            name[i] += 'a' - 'A';
}

/* Sheet-local records borrow the immutable input, except for cooked spellings
 * in the decoded buffer. Offsets survive growth; walk starts after scanning. */
typedef struct {
    uint32_t offset, length, value, bytes, detail; /* delimiter or dimension prefix */
    uint8_t kind, flags;
} SheetToken;

typedef struct {
    lxa2_span source;
    Scratch entries;
    Scratch decoded;
} SheetTokens;

static lxa2_status collect_token(void* context, const lxa2_css_token* token) {
    SheetTokens* sheet = context;
    ParseSession* session = sheet->entries.session;
    size_t offset = token->spelling.size ? (size_t)(token->spelling.data - sheet->source.data) : 0;
    size_t bytes = token->spelling.size, length = token->end - token->begin;
    size_t detail = token->kind == LXA2_CSS_DIMENSION ? offset - token->begin : token->delimiter;
    if ((token->flags & LXA2_CSS_DECODE) && lxa2_css_decode(token->spelling, NULL, 0, &bytes) != LXA2_OK)
        return LXA2_LIMIT;
    if (!take(&session->tokens_left, 1) || !take(&session->work_left, 1 + length + bytes) || length > CSS_TOKEN_BYTES ||
        bytes > CSS_TOKEN_BYTES)
        return LXA2_LIMIT;
    if ((token->kind == LXA2_CSS_IDENT || token->kind == LXA2_CSS_FUNCTION || token->kind == LXA2_CSS_AT ||
         token->kind == LXA2_CSS_HASH || token->kind == LXA2_CSS_DIMENSION) &&
        bytes > CSS_NAME_BYTES)
        return LXA2_LIMIT;
    if ((token->flags & LXA2_CSS_DECODE) && bytes) {
        offset = sheet->decoded.count;
        if (bytes > UINT32_MAX - offset)
            return LXA2_LIMIT;
        if (!reserve(&sheet->decoded, offset + bytes))
            return LXA2_CANCELLED;
        size_t written;
        if (lxa2_css_decode(token->spelling, sheet->decoded.data + offset, bytes, &written) != LXA2_OK ||
            written != bytes)
            return LXA2_STATE;
        sheet->decoded.count += bytes;
    }
    /* Raw extents fit the checked sheet limit; decoded extents fit the checked arena. */
    SheetToken entry = {token->begin, length, offset, bytes, detail, token->kind, token->flags};
    return push(&sheet->entries, &entry) ? LXA2_OK : LXA2_CANCELLED;
}

static gboolean sheet_token(SheetTokens* sheet, size_t index, SheetToken* token, lxa2_span* text) {
    const void* slot = entry_at(&sheet->entries, index);
    if (!slot)
        return FALSE;
    *token = *(const SheetToken*)slot;
    const uint8_t* base = token->flags & LXA2_CSS_DECODE ? sheet->decoded.data : sheet->source.data;
    *text = (lxa2_span){token->bytes ? base + token->value : NULL, token->bytes};
    return TRUE;
}

/* Only block openers need an index entry. During construction close links
 * to the previous opener (one-based); once popped, it holds the closing
 * token offset, or the EOF offset for an unfinished component. */
typedef struct {
    uint32_t open, close;
    uint8_t expected, has_error;
} Block;

typedef struct {
    Scratch entries;
    size_t end;
} Blocks;

typedef struct {
    size_t after;
    gboolean closed;
    gboolean has_error;
} Component;

static lxa2_css_kind closer(lxa2_css_kind kind) {
    switch (kind) {
        case LXA2_CSS_LEFT_BRACE:
            return LXA2_CSS_RIGHT_BRACE;
        case LXA2_CSS_LEFT_SQUARE:
            return LXA2_CSS_RIGHT_SQUARE;
        case LXA2_CSS_FUNCTION:
        case LXA2_CSS_LEFT_PAREN:
            return LXA2_CSS_RIGHT_PAREN;
        default:
            return LXA2_CSS_EOF;
    }
}

static gboolean index_blocks(ParseSession* session, SheetTokens* tokens, Blocks* blocks) {
    size_t count = tokens->entries.count, depth = 0;
    uint32_t top = 0, last_error_after = 0;
    if (!count || count > UINT32_MAX || !take(&session->work_left, count))
        return FALSE;
    blocks->end = count - 1;
    for (size_t i = 0; i < count; i++) {
        SheetToken t;
        lxa2_span text;
        if (!sheet_token(tokens, i, &t, &text) || (t.kind == LXA2_CSS_EOF) != (i == blocks->end))
            return FALSE;
        lxa2_css_kind expected = closer(t.kind);
        if (expected != LXA2_CSS_EOF) {
            Block entry = {(uint32_t)i, top, expected, 0};
            /* No nested parse runs while this sheet's index is being built. */
            if (++depth > CSS_BLOCK_DEPTH || !push(&blocks->entries, &entry))
                return FALSE;
            top = (uint32_t)blocks->entries.count;
        }
        else if (t.kind == LXA2_CSS_EOF || t.kind == LXA2_CSS_RIGHT_BRACE || t.kind == LXA2_CSS_RIGHT_PAREN ||
                 t.kind == LXA2_CSS_RIGHT_SQUARE) {
            if (t.kind == LXA2_CSS_EOF && !take(&session->work_left, depth))
                return FALSE;
            while (top) {
                void* slot;
                if (!(slot = entry_at(&blocks->entries, top - 1)))
                    return FALSE;
                Block* b = slot;
                if (t.kind != LXA2_CSS_EOF && t.kind != b->expected) {
                    last_error_after = (uint32_t)i + 1;
                    break;
                }
                /* This includes errors in nested components, without rescanning. */
                b->has_error = last_error_after > b->open;
                top = b->close;
                b->close = (uint32_t)i;
                depth--;
                if (t.kind != LXA2_CSS_EOF)
                    break;
            }
        }
        else if (t.kind == LXA2_CSS_BAD_STRING || t.kind == LXA2_CSS_BAD_URL)
            last_error_after = (uint32_t)i + 1;
    }
    return TRUE;
}

static gboolean component(ParseSession* session,
                          Blocks* blocks,
                          size_t at,
                          size_t limit,
                          lxa2_css_kind kind,
                          Component* part) {
    if (at >= limit || limit > blocks->end || !take(&session->work_left, 1))
        return FALSE;
    if (closer(kind) == LXA2_CSS_EOF) {
        *part = (Component){.after = at + 1};
        return TRUE;
    }
    size_t lo = 0, hi = blocks->entries.count;
    while (lo < hi) {
        void* slot;
        size_t mid = lo + (hi - lo) / 2;
        if (!take(&session->work_left, 1) || !(slot = entry_at(&blocks->entries, mid)))
            return FALSE;
        const Block* b = slot;
        if (b->open == at) {
            part->closed = b->close < blocks->end;
            part->has_error = b->has_error;
            part->after = (size_t)b->close + part->closed;
            return b->close > at && part->after <= limit;
        }
        if (b->open < at)
            lo = mid + 1;
        else
            hi = mid;
    }
    return FALSE;
}

/* Match [only|not] type per top-level group. Unsupported terms invalidate
 * that group, not its neighbours. Visit the whole range even after a match
 * so a resource failure in a later group still rejects the stylesheet. */
static gboolean screen_media(ParseSession* session,
                             SheetTokens* tokens,
                             Blocks* blocks,
                             size_t at,
                             size_t after,
                             gboolean* applies) {
    enum { START, NEED_TYPE, MATCH, MISS, INVALID } state = START;
    gboolean negated = FALSE;
    *applies = at == after; /* No media qualifier. An empty list member is different. */
    while (at < after) {
        SheetToken token;
        lxa2_span text;
        if (!take(&session->work_left, 1) || !sheet_token(tokens, at, &token, &text))
            return FALSE;
        if (token.kind == LXA2_CSS_COMMA) {
            *applies |= state == MATCH;
            state = START;
            negated = FALSE;
            at++;
            continue;
        }
        Component part;
        if (!component(session, blocks, at, after, token.kind, &part))
            return FALSE;
        at = part.after;
        if (state == INVALID)
            continue;
        if (!take(&session->work_left, 1))
            return FALSE;
        if (token.kind == LXA2_CSS_SPACE)
            continue;
        if (token.kind != LXA2_CSS_IDENT || state == MATCH || state == MISS)
            state = INVALID;
        else if (keyword(text, "not") || keyword(text, "only")) {
            negated = keyword(text, "not");
            state = state == START ? NEED_TYPE : INVALID;
        }
        else if (keyword(text, "and") || keyword(text, "or"))
            state = INVALID;
        else
            state = ((keyword(text, "screen") || keyword(text, "all")) != negated) ? MATCH : MISS;
    }
    *applies |= state == MATCH;
    return TRUE;
}

/* Leave at on the next non-whitespace token, or exactly at the limit. */
static gboolean nonspace(ParseSession* session,
                         SheetTokens* tokens,
                         size_t* at,
                         size_t after,
                         SheetToken* token,
                         lxa2_span* text) {
    for (; *at < after; (*at)++) {
        if (!take(&session->work_left, 1) || !sheet_token(tokens, *at, token, text))
            return FALSE;
        if (token->kind != LXA2_CSS_SPACE)
            break;
    }
    return TRUE;
}

static gboolean import_sheet(ParseSession* session,
                             SheetTokens* tokens,
                             Blocks* blocks,
                             const SheetRule* rule,
                             unsigned depth) {
    size_t at = rule->first, after = rule->end;
    SheetToken token;
    lxa2_span text, target;
    gboolean applies;
    char *uri, *data, *mime = NULL;
    gsize size = 0;
    gboolean ok;
    if (!nonspace(session, tokens, &at, after, &token, &text))
        return FALSE;
    if (at == after)
        return TRUE;
    if (token.kind == LXA2_CSS_STRING || token.kind == LXA2_CSS_URL) {
        target = text;
        at++;
    }
    else if (token.kind == LXA2_CSS_FUNCTION && keyword(text, "url")) {
        Component part;
        if (!component(session, blocks, at, after, token.kind, &part))
            return FALSE;
        if (!part.closed)
            return TRUE;
        at++;
        if (!nonspace(session, tokens, &at, part.after - 1, &token, &text))
            return FALSE;
        if (at >= part.after - 1 || token.kind != LXA2_CSS_STRING)
            return TRUE;
        target = text;
        at++;
        if (!nonspace(session, tokens, &at, part.after - 1, &token, &text))
            return FALSE;
        if (at != part.after - 1)
            return TRUE;
        at = part.after;
    }
    else
        return TRUE;
    if (!target.size)
        return TRUE;
    if (!nonspace(session, tokens, &at, after, &token, &text) ||
        !screen_media(session, tokens, blocks, at, after, &applies))
        return FALSE;
    if (!applies)
        return TRUE;
    if (depth >= RSVG_MAX_CSS_IMPORT_DEPTH)
        return FALSE;
    uri = g_strndup((const char*)target.data, target.size);
    if (g_hash_table_lookup(session->imports, uri) != NULL) {
        g_free(uri); /* Cyclic @import has no effect. */
        return TRUE;
    }
    g_hash_table_insert(session->imports, uri, GINT_TO_POINTER(1));
    data = _rsvg_handle_acquire_data(session->engine->ctx, uri, &mime, &size, NULL);
    if (data == NULL || mime == NULL || strcmp(mime, "text/css") != 0) {
        ok = TRUE; /* Resource policy and MIME checks stay in librsvg. */
    }
    else {
        ok = parse_sheet(session, data, size, depth + 1);
    }
    g_hash_table_remove(session->imports, uri);
    g_free(data);
    g_free(mime);
    return ok;
}

/* The configured limit counts cooked CSS bytes. One discriminator and
 * separator per term also fit in this scratch representation. */
#define SELECTOR_CAPACITY (3 * RSVG_MAX_CSS_SELECTOR_LENGTH + 1)

static void selector_term(char* key, size_t* used, size_t* css_bytes, char kind, lxa2_span text) {
    *css_bytes += text.size + (kind != ':');
    if (!key || *css_bytes > RSVG_MAX_CSS_SELECTOR_LENGTH)
        return; /* finish validation before returning a size failure */
    if (*used)
        key[(*used)++] = (char)RSVG_SELECTOR_SEPARATOR;
    key[(*used)++] = kind;
    if (text.size) {
        memcpy(key + *used, text.data, text.size);
        *used += text.size;
    }
}

/* [ op case name <fe> value. Both separators are impossible in a
 * decoded UTF-8 identifier or string. Presence has its own operator. */
static gboolean attribute_key(ParseSession* session,
                              SheetTokens* tokens,
                              size_t* cursor,
                              size_t after,
                              char* key,
                              size_t* used,
                              size_t* css_bytes,
                              gboolean* valid) {
    size_t at = *cursor + 1;
    SheetToken token;
    lxa2_span name, text, value = {0};
    char op = '?', mode = 's';
    *valid = FALSE;
    if (!nonspace(session, tokens, &at, after, &token, &name))
        return FALSE;
    if (at == after || token.kind != LXA2_CSS_IDENT)
        return TRUE;
    size_t width = name.size + 2; /* brackets */
    at++;
    if (!nonspace(session, tokens, &at, after, &token, &text))
        return FALSE;
    if (at == after)
        return TRUE;
    if (token.kind != LXA2_CSS_RIGHT_SQUARE) {
        if (token.kind != LXA2_CSS_DELIM || token.detail > 127 || !strchr("=~|^$*", (int)token.detail))
            return TRUE;
        op = (char)token.detail;
        if (op != '=') {
            if (++at == after)
                return TRUE;
            if (!take(&session->work_left, 1) || !sheet_token(tokens, at, &token, &text))
                return FALSE;
            if (token.kind != LXA2_CSS_DELIM || token.detail != '=')
                return TRUE;
            width++;
        }
        at++;
        if (!nonspace(session, tokens, &at, after, &token, &value))
            return FALSE;
        if (at == after || (token.kind != LXA2_CSS_STRING && token.kind != LXA2_CSS_IDENT))
            return TRUE;
        width += 1 + value.size + 2 * (token.kind == LXA2_CSS_STRING);
        at++;
        if (!nonspace(session, tokens, &at, after, &token, &text))
            return FALSE;
        if (at < after && token.kind == LXA2_CSS_IDENT) {
            if (keyword(text, "i"))
                mode = 'i';
            else if (!keyword(text, "s"))
                return TRUE;
            width++;
            at++;
            if (!nonspace(session, tokens, &at, after, &token, &text))
                return FALSE;
        }
        if (at == after || token.kind != LXA2_CSS_RIGHT_SQUARE)
            return TRUE;
    }
    *valid = TRUE;
    *cursor = at;
    *css_bytes += width;
    if (!key || *css_bytes > RSVG_MAX_CSS_SELECTOR_LENGTH)
        return TRUE;
    if (*used)
        key[(*used)++] = (char)RSVG_SELECTOR_SEPARATOR;
    key[(*used)++] = '[';
    key[(*used)++] = op;
    key[(*used)++] = mode;
    memcpy(key + *used, name.data, name.size);
    *used += name.size;
    key[(*used)++] = (char)RSVG_ATTRIBUTE_SEPARATOR;
    if (value.size)
        memcpy(key + *used, value.data, value.size);
    *used += value.size;
    return TRUE;
}

/* CSS Syntax An+B consumes at most four non-space tokens. Keep their
 * lexical boundaries: n +1 is valid, n 1 and + n are not. */
typedef struct {
    lxa2_css_kind kind;
    guint delim;
    lxa2_span number, name;
    gboolean spaced;
} AnbToken;

static gboolean anb_integer(lxa2_span digits, int sign, gint32* out) {
    if (!digits.size)
        return FALSE;
    guint32 value = 0, limit = (guint32)G_MAXINT32 + (sign < 0);
    for (size_t i = 0; i < digits.size; i++) {
        guint digit = (guint)digits.data[i] - '0';
        if (digit > 9)
            return FALSE; /* fractional and exponent spellings are not integers */
        value = value > (limit - digit) / 10 ? limit : 10 * value + digit;
    }
    *out = sign < 0 ? -(gint64)value : value;
    return TRUE;
}

static int anb_sign(lxa2_span* number) {
    if (number->size && (*number->data == '+' || *number->data == '-')) {
        number->size--;
        return *number->data++ == '-' ? -1 : 1;
    }
    return 0;
}

static gboolean anb_formula(AnbToken* t, size_t count, gint32* a, gint32* b) {
    if (!count)
        return FALSE;
    if (count == 1 && t->kind == LXA2_CSS_IDENT && (keyword(t->name, "odd") || keyword(t->name, "even"))) {
        *a = 2;
        *b = keyword(t->name, "odd");
        return TRUE;
    }
    int sign = anb_sign(&t->number);
    if (t->kind == LXA2_CSS_NUMBER)
        return count == 1 && anb_integer(t->number, sign ? sign : 1, b);
    gboolean plus = t->kind == LXA2_CSS_DELIM && t->delim == '+';
    if (plus && (--count == 0 || (++t)->spaced))
        return FALSE;
    lxa2_span unit = t->name;
    if (!plus && t->kind == LXA2_CSS_DIMENSION) {
        if (!anb_integer(t->number, sign ? sign : 1, a))
            return FALSE;
    }
    else if (t->kind == LXA2_CSS_IDENT) {
        *a = 1;
        if (!plus && unit.size && *unit.data == '-') {
            unit.data++;
            unit.size--;
            *a = -1;
        }
    }
    else
        return FALSE;
    if (!unit.size || (*unit.data != 'n' && *unit.data != 'N'))
        return FALSE;
    count--;
    t++;
    sign = 0;
    if (unit.size > 1) {
        if (unit.data[1] != '-')
            return FALSE;
        if (unit.size > 2)
            return !count && anb_integer((lxa2_span){unit.data + 2, unit.size - 2}, -1, b);
        sign = -1;
    }
    else if (!count)
        return TRUE;
    else if (t->kind == LXA2_CSS_DELIM && (t->delim == '+' || t->delim == '-')) {
        sign = t->delim == '-' ? -1 : 1;
        t++;
        count--;
    }
    if (count != 1 || t->kind != LXA2_CSS_NUMBER)
        return FALSE;
    int explicit_sign = anb_sign(&t->number);
    return (!!sign != !!explicit_sign) && anb_integer(t->number, sign ? sign : explicit_sign, b);
}

static gboolean position_key(ParseSession* session,
                             SheetTokens* tokens,
                             size_t* cursor,
                             size_t after,
                             char kind,
                             size_t width,
                             char* key,
                             size_t* used,
                             size_t* css_bytes,
                             gboolean* valid) {
    AnbToken parts[4];
    size_t count = 0;
    *valid = FALSE;
    for (size_t at = *cursor + 1; at < after; at++) {
        size_t start = at;
        SheetToken t;
        lxa2_span name;
        if (!nonspace(session, tokens, &at, after, &t, &name))
            return FALSE;
        if (at == after)
            break;
        if (t.kind == LXA2_CSS_RIGHT_PAREN) {
            gint32 a = 0, b = 0;
            if (!anb_formula(parts, count, &a, &b))
                break;
            *valid = TRUE;
            *cursor = at;
            *css_bytes += width;
            if (key && *css_bytes <= RSVG_MAX_CSS_SELECTOR_LENGTH) {
                if (*used)
                    key[(*used)++] = (char)RSVG_SELECTOR_SEPARATOR;
                if (a) {
                    key[(*used)++] = kind;
                    *used += g_snprintf(key + *used, 24, "%d,%d", a, b);
                }
                else {
                    key[(*used)++] = kind == '%' ? '=' : '?';
                    *used += g_snprintf(key + *used, 12, "%d", b);
                }
            }
            break;
        }
        if (count == G_N_ELEMENTS(parts))
            break;
        size_t prefix = t.kind == LXA2_CSS_DIMENSION ? t.detail : t.kind == LXA2_CSS_NUMBER ? t.length : 0;
        if (t.kind != LXA2_CSS_IDENT && t.kind != LXA2_CSS_DIMENSION && t.kind != LXA2_CSS_NUMBER &&
            t.kind != LXA2_CSS_DELIM)
            break;
        width += prefix + (t.kind == LXA2_CSS_DELIM ? 1 : t.kind == LXA2_CSS_NUMBER ? 0 : name.size);
        parts[count++] = (AnbToken){t.kind, t.detail, {tokens->source.data + t.offset, prefix}, name, at != start};
    }
    return TRUE;
}

static gboolean selector_key(ParseSession* session,
                             SheetTokens* tokens,
                             size_t* cursor,
                             size_t after,
                             char key[SELECTOR_CAPACITY],
                             size_t* length) {
    size_t used = 0, css_bytes = 0;
    gboolean started = FALSE, bare_universal = FALSE, dot = FALSE;
    char relation = 0;
    *length = 0;
    size_t at = *cursor;
    for (; at < after; at++) {
        SheetToken t;
        lxa2_span text;
        if (!take(&session->work_left, 1) || !sheet_token(tokens, at, &t, &text))
            return FALSE;
        if (t.kind == LXA2_CSS_COMMA)
            break;
        if (t.kind == LXA2_CSS_SPACE) {
            if (dot)
                return TRUE;
            if (started && !relation)
                relation = ' ';
            continue;
        }
        if (dot && t.kind != LXA2_CSS_IDENT)
            return TRUE;
        if (t.kind == LXA2_CSS_DELIM && t.detail == '>') {
            if (!started || relation == '>')
                return TRUE;
            relation = '>';
            continue;
        }
        if (relation) {
            if (bare_universal)
                selector_term(key, &used, &css_bytes, '*', (lxa2_span){0});
            selector_term(key, &used, &css_bytes, relation, (lxa2_span){0});
            relation = 0;
            bare_universal = started = FALSE;
        }
        if (t.kind == LXA2_CSS_COLON) {
            static const char* const names[RSVG_PSEUDO_COUNT] = {[RSVG_PSEUDO_ROOT] = "root",
                                                                 [RSVG_PSEUDO_FIRST] = "first-child",
                                                                 [RSVG_PSEUDO_LAST] = "last-child",
                                                                 [RSVG_PSEUDO_ONLY] = "only-child"};
            if (++at == after)
                return TRUE;
            if (!take(&session->work_left, 1) || !sheet_token(tokens, at, &t, &text))
                return FALSE;
            if (t.kind == LXA2_CSS_FUNCTION) {
                char kind = keyword(text, "nth-child") ? '%' : keyword(text, "nth-last-child") ? '^' : 0;
                gboolean valid;
                if (!kind)
                    return TRUE;
                if (!position_key(session, tokens, &at, after, kind, text.size + 3, key, &used, &css_bytes, &valid))
                    return FALSE;
                if (!valid)
                    return TRUE;
                started = TRUE;
                bare_universal = FALSE;
                continue;
            }
            if (t.kind != LXA2_CSS_IDENT)
                return TRUE;
            guint n = 0;
            while (n < G_N_ELEMENTS(names) && !keyword(text, names[n]))
                n++;
            if (n == G_N_ELEMENTS(names))
                return TRUE;
            /* Canonical key byte, original cooked length for the input limit. */
            uint8_t code = '0' + n;
            css_bytes += text.size - 1;
            selector_term(key, &used, &css_bytes, '!', (lxa2_span){&code, 1});
            started = TRUE;
            bare_universal = FALSE;
            continue;
        }
        if (t.kind == LXA2_CSS_LEFT_SQUARE) {
            gboolean valid;
            if (!attribute_key(session, tokens, &at, after, key, &used, &css_bytes, &valid))
                return FALSE;
            if (!valid)
                return TRUE;
            started = TRUE;
            bare_universal = FALSE;
            continue;
        }
        char kind;
        if (t.kind == LXA2_CSS_IDENT && (dot || !started)) {
            kind = dot ? '.' : ':';
            dot = FALSE;
        }
        else if (t.kind == LXA2_CSS_HASH && (t.flags & LXA2_CSS_ID_HASH))
            kind = '#';
        else if (t.kind == LXA2_CSS_DELIM && t.detail == '.') {
            started = dot = TRUE;
            continue;
        }
        else if (t.kind == LXA2_CSS_DELIM && t.detail == '*' && !started) {
            bare_universal = started = TRUE;
            continue;
        }
        else
            return TRUE;
        started = TRUE;
        bare_universal = FALSE;
        selector_term(key, &used, &css_bytes, kind, text);
    }
    if (!started || dot || relation == '>')
        return TRUE;
    if (bare_universal)
        selector_term(key, &used, &css_bytes, '*', (lxa2_span){0});
    if (css_bytes > RSVG_MAX_CSS_SELECTOR_LENGTH)
        return FALSE;
    if (key)
        key[used] = 0;
    *cursor = at;
    *length = key ? used : css_bytes; /* validation only for selector() */
    return TRUE;
}

/* INVALID at the outermost level skips the rule. Inside a well-formed
 * parenthesis block it falls back to <general-enclosed>, which tests false.
 * For valid terms NO < OPAQUE < YES: conjunction is the minimum and
 * disjunction the maximum. Negation leaves unevaluated probes OPAQUE.
 * A FALSE return, unlike any condition result, rejects the stylesheet. */
typedef enum { CONDITION_INVALID, CONDITION_NO, CONDITION_OPAQUE, CONDITION_YES } Condition;

static gboolean supports_condition(ParseSession* session,
                                   SheetTokens* tokens,
                                   Blocks* blocks,
                                   size_t at,
                                   size_t end,
                                   unsigned depth,
                                   Condition* result) {
    SheetToken t;
    lxa2_span text;
    *result = CONDITION_INVALID;
    if (!nonspace(session, tokens, &at, end, &t, &text))
        return FALSE;
    gboolean negate = at < end && t.kind == LXA2_CSS_IDENT && keyword(text, "not");
    if (depth > 1 && at < end && t.kind == LXA2_CSS_IDENT) {
        size_t next = at + 1;
        SheetToken token;
        lxa2_span name;
        if (!nonspace(session, tokens, &next, end, &token, &name))
            return FALSE;
        if (next < end && token.kind == LXA2_CSS_COLON) {
            *result = CONDITION_OPAQUE; /* (property: value) */
            return TRUE;
        }
    }
    if (negate) {
        at++;
        if (!nonspace(session, tokens, &at, end, &t, &text))
            return FALSE;
    }
    enum { FIRST, AND, OR } op = FIRST;
    Condition value = CONDITION_NO;
    while (at < end) {
        gboolean group = t.kind == LXA2_CSS_LEFT_PAREN;
        if (!group && t.kind != LXA2_CSS_FUNCTION)
            return TRUE;
        Component part;
        if (!component(session, blocks, at, end, t.kind, &part))
            return FALSE;
        if (!part.closed || part.has_error)
            return TRUE;
        Condition item;
        if (group) {
            if (depth == RSVG_MAX_CSS_CONDITION_DEPTH ||
                !supports_condition(session, tokens, blocks, at + 1, part.after - 1, depth + 1, &item))
                return FALSE;
            if (item == CONDITION_INVALID)
                item = CONDITION_NO;
        }
        else if (keyword(text, "selector")) {
            size_t cursor = at + 1, length;
            if (!selector_key(session, tokens, &cursor, part.after - 1, NULL, &length))
                return FALSE;
            item = length && cursor == part.after - 1 ? CONDITION_YES : CONDITION_NO;
        }
        else if (keyword(text, "font-tech") || keyword(text, "font-format") || keyword(text, "at-rule") ||
                 keyword(text, "named-feature"))
            item = CONDITION_OPAQUE;
        else
            item = CONDITION_NO; /* Unrecognized function: <general-enclosed>. */
        /* A decisive value does not end parsing: later syntax and resource
         * failures must still have their normal effect. */
        value = op == FIRST ? item : op == AND ? MIN(value, item) : MAX(value, item);
        at = part.after;
        if (!nonspace(session, tokens, &at, end, &t, &text))
            return FALSE;
        if (at == end) {
            *result = !negate || value == CONDITION_OPAQUE ? value
                      : value == CONDITION_YES             ? CONDITION_NO
                                                           : CONDITION_YES;
            return TRUE;
        }
        if (negate || t.kind != LXA2_CSS_IDENT)
            return TRUE;
        if (op != OR && keyword(text, "and"))
            op = AND;
        else if (op != AND && keyword(text, "or"))
            op = OR;
        else
            return TRUE;
        at++;
        if (!nonspace(session, tokens, &at, end, &t, &text))
            return FALSE;
    }
    return TRUE; /* missing operand */
}

/* Only top-level braces and at-rule semicolons terminate the prelude. A
 * declaration-shaped --name: prelude is not a qualified rule and must not
 * end the import prefix. Do not allocate selector offsets for opaque rules. */
static gboolean read_rule(ParseSession* session,
                          SheetTokens* tokens,
                          Blocks* blocks,
                          RuleFrame* frame,
                          SheetToken token,
                          lxa2_span text,
                          SheetRule* rule) {
    gboolean at_rule = token.kind == LXA2_CSS_AT;
    gboolean custom = token.kind == LXA2_CSS_IDENT && text.size >= 2 && text.data[0] == '-' && text.data[1] == '-';
    gboolean declaration = FALSE;
    *rule = (SheetRule){.first = frame->at + at_rule, .end = frame->after};
    for (;;) {
        size_t at = frame->at;
        if (at_rule && token.kind == LXA2_CSS_SEMICOLON) {
            rule->end = at;
            frame->at++;
            return TRUE;
        }
        Component part;
        if (!component(session, blocks, at, frame->after, token.kind, &part))
            return FALSE;
        frame->at = part.after;
        if (token.kind == LXA2_CSS_LEFT_BRACE) {
            rule->end = at;
            if (!declaration)
                rule->body_after = part.after - part.closed;
            return TRUE;
        }
        rule->commas += token.kind == LXA2_CSS_COMMA;
        if (frame->at == frame->after)
            return TRUE;
        if (!take(&session->work_left, 1) || !sheet_token(tokens, frame->at, &token, &text))
            return FALSE;
        if (custom && token.kind != LXA2_CSS_SPACE) {
            declaration = token.kind == LXA2_CSS_COLON;
            custom = FALSE;
        }
    }
}

typedef struct {
    size_t name, first, after;
    gboolean important;
} Declaration;

typedef struct {
    Declaration first;
    Scratch rest;
    size_t count;
} Declarations;

/* Validate the rule before publishing its first property. Scan values as
 * components: a nested semicolon or !important is part of the value. */
static gboolean declarations(ParseSession* session,
                             SheetTokens* tokens,
                             Blocks* blocks,
                             RuleFrame frame,
                             gboolean nested_rules,
                             Declarations* list) {
    gboolean no_more_blocks = FALSE;
    while (frame.at < frame.after) {
        SheetToken t;
        lxa2_span text;
        if (!nonspace(session, tokens, &frame.at, frame.after, &t, &text))
            return FALSE;
        if (frame.at == frame.after)
            break;
        if (t.kind == LXA2_CSS_SEMICOLON) {
            frame.at++;
            continue;
        }
        if (t.kind == LXA2_CSS_AT) {
            SheetRule ignored;
            if (!read_rule(session, tokens, blocks, &frame, t, text, &ignored))
                return FALSE;
            continue;
        }
        Declaration decl = {.name = frame.at};
        gboolean custom = t.kind == LXA2_CSS_IDENT && text.size >= 2 && !memcmp(text.data, "--", 2);
        gboolean value = FALSE, bang = FALSE;
        size_t components = 0, before_bang = 0, brace_after = 0;
        if (t.kind == LXA2_CSS_IDENT) {
            frame.at++;
            if (!nonspace(session, tokens, &frame.at, frame.after, &t, &text))
                return FALSE;
            if (frame.at < frame.after && t.kind == LXA2_CSS_COLON) {
                value = TRUE;
                frame.at++;
                if (!nonspace(session, tokens, &frame.at, frame.after, &t, &text))
                    return FALSE;
                decl.first = decl.after = frame.at;
            }
        }
        while (frame.at < frame.after && t.kind != LXA2_CSS_SEMICOLON) {
            size_t at = frame.at++;
            if (t.kind == LXA2_CSS_LEFT_BRACE || t.kind == LXA2_CSS_FUNCTION || t.kind == LXA2_CSS_LEFT_PAREN ||
                t.kind == LXA2_CSS_LEFT_SQUARE) {
                Component part;
                if (!component(session, blocks, at, frame.after, t.kind, &part))
                    return FALSE;
                frame.at = part.after;
                if (!brace_after && t.kind == LXA2_CSS_LEFT_BRACE)
                    brace_after = frame.at;
            }
            decl.important = bang && t.kind == LXA2_CSS_IDENT && keyword(text, "important");
            bang = t.kind == LXA2_CSS_DELIM && t.detail == '!';
            if (bang)
                before_bang = decl.after;
            decl.after = frame.at;
            components++;
            if (nested_rules && brace_after && (!value || (!custom && components > 3))) {
                value = FALSE;
                break;
            }
            if (!nonspace(session, tokens, &frame.at, frame.after, &t, &text))
                return FALSE;
        }
        if (frame.at < frame.after && t.kind == LXA2_CSS_SEMICOLON)
            frame.at++;
        if (value && (custom || !brace_after || components - (decl.important ? 2 : 0) == 1)) {
            if (list->count >= RSVG_MAX_CSS_DECLARATIONS - session->declarations)
                return FALSE;
            if (decl.important)
                decl.after = before_bang;
            if (!list->count)
                list->first = decl;
            else if (!push(&list->rest, &decl))
                return FALSE;
            list->count++;
        }
        else if (nested_rules && brace_after)
            frame.at = brace_after;
        else if (nested_rules && !no_more_blocks && frame.at < frame.after) {
            /* An invalid declaration may start a nested qualified rule
             * whose block follows a semicolon. Search the remaining suffix
             * once; absent a block, resume just after this declaration. */
            RuleFrame rest = frame;
            SheetRule ignored;
            /* Start on the consumed semicolon, never on a later at-keyword. */
            rest.at--;
            if (!read_rule(session, tokens, blocks, &rest, t, text, &ignored))
                return FALSE;
            if (ignored.body_after)
                frame.at = rest.at;
            else
                no_more_blocks = TRUE;
        }
    }
    session->declarations += list->count;
    return TRUE;
}

/* Short values stay in the rule frame. Reserve the terminator along with
 * each piece; only publish a C string after the complete declaration. */
typedef struct {
    char short_text[64];
    char* text;
    size_t length;
    Scratch overflow;
} PropertyText;

static gboolean value_piece(PropertyText* value, const void* bytes, size_t length) {
    if (length > RSVG_MAX_CSS_SIZE - value->length)
        return FALSE;
    size_t end = value->length + length;
    if (end >= sizeof(value->short_text)) {
        if (end >= value->overflow.capacity && !reserve(&value->overflow, end + 1))
            return FALSE;
        if (value->length < sizeof(value->short_text))
            memcpy(value->overflow.data, value->short_text, value->length);
        value->text = (char*)value->overflow.data;
    }
    if (length)
        memcpy(value->text + value->length, bytes, length);
    value->length = end;
    return TRUE;
}

static gboolean append_property_text(ParseSession* session,
                                     SheetTokens* tokens,
                                     lxa2_span source,
                                     const Declaration* decl,
                                     PropertyText* value) {
    size_t end = 0;
    for (size_t i = decl->first; i < decl->after; i++) {
        SheetToken token;
        lxa2_span cooked;
        if (!take(&session->work_left, 1) || !sheet_token(tokens, i, &token, &cooked) || token.offset < end ||
            token.offset > source.size || token.length > source.size - token.offset)
            return FALSE;
        if (i != decl->first && end != token.offset && !value_piece(value, " ", 1))
            return FALSE; /* Don't join tokens separated by a discarded comment. */
        end = token.offset + token.length;
        lxa2_span raw = {source.data + token.offset, token.length};
        switch (token.kind) {
            case LXA2_CSS_HASH:
                if (!value_piece(value, "#", 1))
                    return FALSE;
                break;
            case LXA2_CSS_IDENT:
                break;
            case LXA2_CSS_FUNCTION:
                if (keyword(cooked, "url"))
                    cooked = (lxa2_span){(const uint8_t*)"url", 3};
                if (!value_piece(value, cooked.data, cooked.size))
                    return FALSE;
                cooked = (lxa2_span){(const uint8_t*)"(", 1};
                break;
            case LXA2_CSS_DIMENSION: {
                if (!take(&session->work_left, raw.size))
                    return FALSE;
                size_t n = token.detail;
                if (!n || n >= raw.size || !value_piece(value, raw.data, n))
                    return FALSE;
                break;
            }
            case LXA2_CSS_URL: {
                if (!take(&session->work_left, cooked.size))
                    return FALSE;
                size_t j = 0;
                while (j < cooked.size && cooked.data[j] > ' ' && !strchr("()'\"\\", cooked.data[j]))
                    j++;
                if (!j || j != cooked.size) {
                    cooked = raw;
                    break;
                }
                if (!value_piece(value, "url(", 4) || !value_piece(value, cooked.data, j))
                    return FALSE;
                cooked = (lxa2_span){(const uint8_t*)")", 1};
                break;
            }
            case LXA2_CSS_SPACE:
                cooked = (lxa2_span){(const uint8_t*)" ", 1};
                break;
            default:
                cooked = raw;
        }
        if (!value_piece(value, cooked.data, cooked.size))
            return FALSE;
    }
    value->text[value->length] = '\0';
    return TRUE;
}

/* Ordinary selector lists are unforgiving: a syntax error or unsupported
 * selector discards every branch. A zero output size means ignore the rule;
 * FALSE is reserved for resource failure. No key is published here. */
static gboolean prepare_keys(ParseSession* session,
                             SheetTokens* tokens,
                             const SheetRule* rule,
                             char single[SELECTOR_CAPACITY],
                             Scratch* packed,
                             size_t* bytes) {
    *bytes = 0;
    size_t at = rule->first;
    for (;;) {
        size_t length;
        if (!selector_key(session, tokens, &at, rule->end, single, &length))
            return FALSE;
        if (!length)
            return TRUE;
        if (!rule->commas) {
            *bytes = length + 1;
            return TRUE;
        }
        if (!reserve(packed, packed->count + length + 1))
            return FALSE;
        memcpy(packed->data + packed->count, single, length + 1);
        packed->count += length + 1;
        if (at == rule->end)
            break;
        at++; /* selector_key consumed a complete branch up to the comma */
    }
    *bytes = packed->count;
    return TRUE;
}

static gboolean emit_rule(ParseSession* session,
                          SheetTokens* tokens,
                          Blocks* blocks,
                          const SheetRule* rule,
                          lxa2_span source) {
    Declarations list = {.rest = {session, sizeof(Declaration)}};
    PropertyText value = {.overflow = {session, 1}};
    char single[SELECTOR_CAPACITY];
    size_t bytes;
    Scratch packed = {session, 1};
    gboolean ok = FALSE;
    if (++session->rules > RSVG_MAX_CSS_RULES || rule->commas >= RSVG_MAX_CSS_RULES)
        return FALSE;
    if (rule->end + 1 == rule->body_after)
        return TRUE; /* empty body: count the rule and branches, but need no keys */
    if (!prepare_keys(session, tokens, rule, single, &packed, &bytes))
        goto done;
    if (!bytes) {
        ok = TRUE;
        goto done;
    }
    if (!declarations(session, tokens, blocks, (RuleFrame){rule->end + 1, rule->body_after}, TRUE, &list))
        goto done;
    for (size_t d = 0; d < list.count; d++) {
        void* slot = &list.first;
        if (d && !(slot = entry_at(&list.rest, d - 1)))
            goto done;
        const Declaration* decl = slot;
        SheetToken token;
        lxa2_span name;
        if (!g_size_checked_add(&session->source_order, session->source_order, 1))
            goto done;
        if (session->document_order)
            *session->document_order = session->source_order;
        value.text = value.short_text;
        value.length = 0;
        if (!sheet_token(tokens, decl->name, &token, &name) || name.size == 0 || name.size > RSVG_MAX_CSS_SIZE ||
            !append_property_text(session, tokens, source, decl, &value))
            goto done;
        g_autofree char* property = NULL;
        for (size_t at = 0; at < bytes;) {
            const char* key = rule->commas ? (const char*)packed.data + at : single;
            size_t key_length = rule->commas ? strlen(key) : bytes - 1;
            at += key_length + 1;
            /* Estimate retained hash/strings overhead before publishing. */
            size_t charge, next_retained;
            size_t current = session->document_sheet ? session->engine->doc_retained : session->new_user_retained;
            /* Worst case each term owns a fresh indexed atom, a pointer in
             * the plan, and backing hash capacity. Charge before insertion. */
            size_t index_charge = 0;
            if (!g_hash_table_contains(session->sheet->declarations, key)) {
                index_charge = (strchr(key, RSVG_ATTRIBUTE_SEPARATOR) ? 3 : 1) * key_length + (*key == '[' ? 512 : 128);
                for (size_t j = 0; j < key_length; j++)
                    if ((guchar)key[j] == RSVG_SELECTOR_SEPARATOR)
                        index_charge += key[j + 1] == '[' ? 512 : 128;
            }
            if (!g_size_checked_add(&charge, index_charge + key_length, name.size) ||
                !g_size_checked_add(&charge, charge, value.length) || !g_size_checked_add(&charge, charge, 512) ||
                !g_size_checked_add(&next_retained, current, charge) || !take(&session->memory_left, charge))
                goto done;
            if (session->document_sheet)
                session->engine->doc_retained = next_retained;
            else
                session->new_user_retained = next_retained;
            if (!property) {
                property = g_strndup((const char*)name.data, name.size);
                fold_property_name(property, name.size);
            }
            rsvg_css_define_style(session->sheet, key, property, value.text, decl->important, session->source_order);
        }
    }
    ok = TRUE;
done:
    drop(&packed);
    drop(&value.overflow);
    drop(&list.rest);
    return ok;
}

static gboolean walk(ParseSession* session, SheetTokens* tokens, Blocks* blocks, lxa2_span source, unsigned depth) {
    RuleFrame frames[RSVG_MAX_CSS_CONDITION_DEPTH] = {{0, blocks->end}};
    size_t level = 1;
    gboolean past_imports = FALSE;
    while (level) {
        RuleFrame* frame = &frames[level - 1];
        SheetRule rule;
        SheetToken token;
        lxa2_span text;
        gboolean applies;
        if (frame->at >= frame->after) {
            level--;
            continue;
        }
        if (!take(&session->work_left, 1) || !sheet_token(tokens, frame->at, &token, &text))
            return FALSE;
        if (token.kind == LXA2_CSS_SPACE || token.kind == LXA2_CSS_CDO || token.kind == LXA2_CSS_CDC) {
            frame->at++;
            continue;
        }
        if (!read_rule(session, tokens, blocks, frame, token, text, &rule))
            return FALSE;
        if (token.kind == LXA2_CSS_AT) {
            if (level == 1 && !past_imports && !rule.body_after && keyword(text, "import")) {
                if (!import_sheet(session, tokens, blocks, &rule, depth))
                    return FALSE;
            }
            else if (rule.body_after && (keyword(text, "media") || keyword(text, "supports"))) {
                past_imports = TRUE;
                if (keyword(text, "supports")) {
                    Condition result;
                    if (!supports_condition(session, tokens, blocks, rule.first, rule.end, 1, &result))
                        return FALSE;
                    applies = result == CONDITION_YES;
                }
                else if (!screen_media(session, tokens, blocks, rule.first, rule.end, &applies))
                    return FALSE;
                if (applies) {
                    if (level == RSVG_MAX_CSS_CONDITION_DEPTH)
                        return FALSE;
                    frames[level++] = (RuleFrame){rule.end + 1, rule.body_after};
                }
            }
            else
                past_imports = TRUE; /* Unknown at-rule stays opaque. */
        }
        else if (rule.body_after) {
            past_imports = TRUE;
            if (!emit_rule(session, tokens, blocks, &rule, source))
                return FALSE;
        }
    }
    return TRUE;
}

/* Stage NUL-separated names and values until the entire attribute fits. The
 * declaration offsets survive buffer growth. No rules or imports are run. */
static gboolean inline_declarations(ParseSession* session, SheetTokens* sheet, Blocks* blocks, RsvgState* state) {
    Declarations list = {.rest = {session, sizeof(Declaration)}};
    PropertyText packed = {.overflow = {session, 1}};
    packed.text = packed.short_text;
    gboolean ok = FALSE;
    if (!declarations(session, sheet, blocks, (RuleFrame){0, blocks->end}, FALSE, &list))
        goto done;
    for (size_t i = 0; i < list.count; i++) {
        Declaration* d = i ? entry_at(&list.rest, i - 1) : &list.first;
        SheetToken token;
        lxa2_span name;
        if (!sheet_token(sheet, d->name, &token, &name))
            goto done;
        d->name = packed.length;
        if (!value_piece(&packed, name.data, name.size) || !value_piece(&packed, "", 1))
            goto done;
        fold_property_name(packed.text + d->name, name.size);
        size_t value = packed.length;
        if (!append_property_text(session, sheet, sheet->source, d, &packed) || !value_piece(&packed, "", 1))
            goto done;
        d->first = value;
    }
    for (size_t i = 0; i < list.count; i++) {
        const Declaration* d = i ? entry_at(&list.rest, i - 1) : &list.first;
        rsvg_parse_style_pair(session->engine->ctx, state, packed.text + d->name, packed.text + d->first, d->important,
                              RSVG_STYLE_ORIGIN_AUTHOR);
    }
    ok = TRUE;
done:
    drop(&packed.overflow);
    drop(&list.rest);
    return ok;
}

static gboolean parse_css(ParseSession* session,
                          const char* source,
                          size_t length,
                          unsigned depth,
                          RsvgState* inline_state) {
    Blocks blocks = {.entries = {session, sizeof(Block)}};
    lxa2_span bytes = {(const uint8_t*)source, length};
    SheetTokens sheet = {.source = bytes, .entries = {session, sizeof(SheetToken)}, .decoded = {session, 1}};
    if (length > RSVG_MAX_CSS_SIZE || length > G_MAXSSIZE ||
        (length && (source == NULL || !g_utf8_validate(source, length, NULL))) || !take(&session->input_left, length))
        return FALSE;
    /* At most 16 MiB aggregate: 1M initial credit + 128 per byte fits 32 bits.
     * One unit per input byte pays for validation/scanning, including comments. */
    session->work_left += 127 * length;
    gboolean ok = lxa2_css_scan(bytes, RSVG_MAX_CSS_SIZE, collect_token, &sheet) == LXA2_OK &&
                  index_blocks(session, &sheet, &blocks);
    if (ok)
        ok = inline_state ? inline_declarations(session, &sheet, &blocks, inline_state)
                          : walk(session, &sheet, &blocks, bytes, depth);
    drop(&blocks.entries);
    drop(&sheet.entries);
    drop(&sheet.decoded);
    return ok;
}

static gboolean parse_sheet(ParseSession* session, const char* source, size_t length, unsigned depth) {
    return parse_css(session, source, length, depth, NULL);
}

gboolean rsvg_css_parse_inline(RsvgCssEngine* engine, RsvgState* state, const char* str) {
    if (!*str)
        return TRUE;
    ParseSession session = {.engine = engine,
                            .input_left = RSVG_MAX_CSS_SIZE,
                            .memory_left = CSS_MEMORY_LIMIT,
                            .work_left = 1000000,
                            .tokens_left = 2000000};
    if (!take(&session.memory_left, engine->doc_retained) || !take(&session.memory_left, engine->user_retained))
        return FALSE;
    return parse_css(&session, str, strlen(str), 0, state);
}

gboolean rsvg_css_engine_parse_into_props(RsvgCssEngine* engine,
                                          RsvgCssSheet* sheet,
                                          const char* data,
                                          size_t length,
                                          gboolean emit_warnings) {
    ParseSession session = {.input_left = RSVG_MAX_CSS_AGGREGATE,
                            .memory_left = CSS_MEMORY_LIMIT,
                            .work_left = 1000000,
                            .tokens_left = 2000000};
    gboolean ok;
    size_t carried;
    if (!length) {
        if (sheet != engine->doc_sheet)
            engine->user_retained = 0;
        return TRUE;
    }
    if (length > RSVG_MAX_CSS_SIZE) {
        if (emit_warnings)
            g_warning("CSS buffer too large (%lu bytes), ignoring", (unsigned long)length);
        return FALSE;
    }
    if (!g_size_checked_add(&carried, engine->doc_retained, engine->user_retained) ||
        !take(&session.memory_left, carried))
        return FALSE;
    session.engine = engine;
    session.document_sheet = sheet == engine->doc_sheet;
    session.document_order = session.document_sheet ? rsvg_css_engine_document_order(engine) : NULL;
    session.source_order = session.document_order ? *session.document_order : 0;
    session.sheet = sheet;
    session.imports = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    ok = parse_sheet(&session, data, length, 0);
    if (ok && !session.document_sheet)
        engine->user_retained = session.new_user_retained;
    g_hash_table_destroy(session.imports);
    if (!ok && emit_warnings)
        g_warning("CSS stylesheet could not be parsed within its limits");
    return ok;
}
