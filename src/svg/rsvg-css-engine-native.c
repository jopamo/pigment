/* Native, consumer-scoped stylesheet adapter. No libcroco objects. */
#include "config.h"
#include "rsvg-css-engine.h"

#include <string.h>
#include "liblexa2/css.h"
#include "liblexa/base.h"

#define RSVG_MAX_CSS_AGGREGATE (16u * RSVG_MAX_CSS_SIZE)
#define RSVG_MAX_CSS_IMPORT_DEPTH 8
#define RSVG_MAX_CSS_MEDIA_DEPTH 32

typedef struct {
    RsvgCssEngine* engine;
    GHashTable* props;
    GHashTable* imports; /* active URI keys, not a resource cache */
    lxa_budget_t budget;
    size_t rules, declarations;
    size_t new_user_retained;
    size_t source_order;
    size_t* document_order;
    gboolean document_sheet;
} ParseSession;

typedef struct {
    size_t at, after;
} RuleFrame;

typedef struct {
    size_t first, end; /* Prelude, excluding the at-keyword. */
    size_t body_after; /* Zero for a statement or an ignored qualified rule. */
    gboolean list;
} SheetRule;

static gboolean parse_sheet(ParseSession* session, const char* source, size_t length, unsigned depth);

static gboolean keyword(lxa_span_t text, const char* word) {
    size_t length = strlen(word);
    if (text.length != length)
        return FALSE;
    for (size_t i = 0; i < length; i++) {
        uint8_t c = text.data[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != word[i])
            return FALSE;
    }
    return TRUE;
}

/* Sheet-local records borrow the immutable input, except for cooked spellings
 * in the decoded buffer. Offsets survive growth; walk starts after scanning. */
typedef struct {
    uint32_t offset, length, value, bytes, detail; /* delimiter or dimension prefix */
    uint8_t kind, flags;
} SheetToken;

typedef struct {
    lxa_span_t source;
    lxa_vector_t entries;
    lxa_buffer_t decoded;
} SheetTokens;

static lxa2_status collect_token(void* context, const lxa2_css_token* token) {
    SheetTokens* sheet = context;
    lxa_budget_t* budget = sheet->decoded.budget;
    size_t offset = token->spelling.size ? (size_t)(token->spelling.data - sheet->source.data) : 0;
    size_t bytes = token->spelling.size, length = token->end - token->begin;
    size_t detail = token->kind == LXA2_CSS_DIMENSION ? offset - token->begin : token->delimiter;
    if ((token->flags & LXA2_CSS_DECODE) && lxa2_css_decode(token->spelling, NULL, 0, &bytes) != LXA2_OK)
        return LXA2_LIMIT;
    if (lxa_budget_charge(budget, LXA_BUDGET_TOKENS, 1, NULL) != LXA_OK ||
        lxa_budget_charge(budget, LXA_BUDGET_WORK, 1 + length + bytes, NULL) != LXA_OK ||
        lxa_budget_check_item(budget, LXA_BUDGET_TOKEN_BYTES, length, NULL) != LXA_OK ||
        lxa_budget_check_item(budget, LXA_BUDGET_TOKEN_BYTES, bytes, NULL) != LXA_OK)
        return LXA2_LIMIT;
    if ((token->kind == LXA2_CSS_IDENT || token->kind == LXA2_CSS_FUNCTION || token->kind == LXA2_CSS_AT ||
         token->kind == LXA2_CSS_HASH || token->kind == LXA2_CSS_DIMENSION) &&
        lxa_budget_check_item(budget, LXA_BUDGET_NAME_BYTES, bytes, NULL) != LXA_OK)
        return LXA2_LIMIT;
    if ((token->flags & LXA2_CSS_DECODE) && bytes) {
        offset = sheet->decoded.length;
        if (bytes > UINT32_MAX - offset)
            return LXA2_LIMIT;
        if (lxa_buffer_reserve(&sheet->decoded, offset + bytes) != LXA_OK)
            return LXA2_CANCELLED;
        size_t written;
        if (lxa2_css_decode(token->spelling, sheet->decoded.data + offset, bytes, &written) != LXA2_OK ||
            written != bytes)
            return LXA2_STATE;
        sheet->decoded.length += bytes;
    }
    /* Raw extents fit the checked sheet limit; decoded extents fit the checked arena. */
    SheetToken entry = {token->begin, length, offset, bytes, detail, token->kind, token->flags};
    return lxa_vector_push(&sheet->entries, &entry) == LXA_OK ? LXA2_OK : LXA2_CANCELLED;
}

static lxa_status_t sheet_token(SheetTokens* sheet, size_t index, SheetToken* token, lxa_span_t* text) {
    void* slot;
    if (lxa_vector_at(&sheet->entries, index, &slot) != LXA_OK)
        return LXA_ERROR_ARGUMENT;
    *token = *(const SheetToken*)slot;
    const uint8_t* base = token->flags & LXA2_CSS_DECODE ? sheet->decoded.data : sheet->source.data;
    *text = (lxa_span_t){token->bytes ? base + token->value : NULL, token->bytes};
    return LXA_OK;
}

/* Only block openers need an index entry. During construction close links
 * to the previous opener (one-based); once popped, it holds the closing
 * token offset, or the EOF offset for an unfinished component. */
typedef struct {
    uint32_t open, close;
    lxa2_css_kind expected;
} Block;

typedef struct {
    lxa_vector_t entries;
    size_t end;
} Blocks;

typedef struct {
    size_t after;
    gboolean closed;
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
    size_t count = lxa_vector_length(&tokens->entries), depth = 0;
    uint32_t top = 0;
    if (!count || count > UINT32_MAX || lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, count, NULL) != LXA_OK)
        return FALSE;
    blocks->end = count - 1;
    for (size_t i = 0; i < count; i++) {
        SheetToken t;
        lxa_span_t text;
        if (sheet_token(tokens, i, &t, &text) != LXA_OK || (t.kind == LXA2_CSS_EOF) != (i == blocks->end))
            return FALSE;
        lxa2_css_kind expected = closer(t.kind);
        if (expected != LXA2_CSS_EOF) {
            Block entry = {(uint32_t)i, top, expected};
            /* No nested parse runs while this sheet's index is being built. */
            if (lxa_budget_check(&session->budget, LXA_BUDGET_CSS_NESTING, ++depth, NULL) != LXA_OK ||
                lxa_vector_push(&blocks->entries, &entry) != LXA_OK)
                return FALSE;
            top = (uint32_t)lxa_vector_length(&blocks->entries);
        }
        else if (t.kind == LXA2_CSS_EOF || t.kind == LXA2_CSS_RIGHT_BRACE || t.kind == LXA2_CSS_RIGHT_PAREN ||
                 t.kind == LXA2_CSS_RIGHT_SQUARE) {
            if (t.kind == LXA2_CSS_EOF && lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, depth, NULL) != LXA_OK)
                return FALSE;
            while (top) {
                void* slot;
                if (lxa_vector_at(&blocks->entries, top - 1, &slot) != LXA_OK)
                    return FALSE;
                Block* b = slot;
                if (t.kind != LXA2_CSS_EOF && t.kind != b->expected)
                    break;
                top = b->close;
                b->close = (uint32_t)i;
                depth--;
                if (t.kind != LXA2_CSS_EOF)
                    break;
            }
        }
    }
    return TRUE;
}

static gboolean component(ParseSession* session,
                          Blocks* blocks,
                          size_t at,
                          size_t limit,
                          lxa2_css_kind kind,
                          Component* part) {
    if (at >= limit || limit > blocks->end || lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK)
        return FALSE;
    if (closer(kind) == LXA2_CSS_EOF) {
        *part = (Component){at + 1, FALSE};
        return TRUE;
    }
    size_t lo = 0, hi = lxa_vector_length(&blocks->entries);
    while (lo < hi) {
        void* slot;
        size_t mid = lo + (hi - lo) / 2;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            lxa_vector_at(&blocks->entries, mid, &slot) != LXA_OK)
            return FALSE;
        const Block* b = slot;
        if (b->open == at) {
            part->closed = b->close < blocks->end;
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
        lxa_span_t text;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, at, &token, &text) != LXA_OK)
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
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK)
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
                         lxa_span_t* text) {
    for (; *at < after; (*at)++) {
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, *at, token, text) != LXA_OK)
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
    lxa_span_t text, target;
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
    if (!target.length)
        return TRUE;
    if (!nonspace(session, tokens, &at, after, &token, &text) ||
        !screen_media(session, tokens, blocks, at, after, &applies))
        return FALSE;
    if (!applies)
        return TRUE;
    if (depth >= RSVG_MAX_CSS_IMPORT_DEPTH)
        return FALSE;
    uri = g_strndup((const char*)target.data, target.length);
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

/* Pigment stores one optional tag, class and id in that order, regardless
 * of CSS spelling order. A skipped selector has length zero; a resource
 * failure rejects the sheet. All token spans stay borrowed until the copy. */
static gboolean selector_key(ParseSession* session,
                             SheetTokens* tokens,
                             size_t first,
                             size_t after,
                             char key[RSVG_MAX_CSS_SELECTOR_LENGTH + 1],
                             size_t* length) {
    lxa_span_t parts[3] = {0}; /* tag, class, id */
    gboolean dot = FALSE, started = FALSE, trailing = FALSE, universal = FALSE;
    *length = 0;
    for (size_t at = first; at < after; at++) {
        SheetToken t;
        lxa_span_t text;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, at, &t, &text) != LXA_OK)
            return FALSE;
        if (t.kind == LXA2_CSS_SPACE) {
            if (dot)
                return TRUE;
            trailing = started;
            continue;
        }
        if (trailing || (dot && t.kind != LXA2_CSS_IDENT))
            return TRUE;
        if (t.kind == LXA2_CSS_IDENT && (dot ? !parts[1].length : !started)) {
            parts[dot ? 1 : 0] = text;
            dot = FALSE;
        }
        else if (t.kind == LXA2_CSS_HASH && (t.flags & LXA2_CSS_ID_HASH) && !parts[2].length) {
            parts[2] = text;
        }
        else if (t.kind == LXA2_CSS_DELIM && t.detail == '.') {
            dot = TRUE;
        }
        else if (t.kind == LXA2_CSS_DELIM && t.detail == '*' && !started) {
            universal = TRUE;
        }
        else {
            return TRUE;
        }
        started = TRUE;
    }
    if (!started || dot || (universal && (parts[1].length || parts[2].length)))
        return TRUE;
    if (universal) {
        memcpy(key, "*", 2);
        *length = 1;
        return TRUE;
    }
    /* Reject ambiguous cooked names before the size limit: invalid selectors
     * are ignored, whereas an otherwise usable overlong key fails the sheet. */
    for (size_t part = 0; part < 2; part++) {
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, parts[part].length, NULL) != LXA_OK)
            return FALSE;
        for (size_t i = 0; i < parts[part].length; i++) {
            char c = parts[part].data[i];
            if (c == '#' || (!part && (c == '.' || c == '*')))
                return TRUE;
        }
    }
    size_t used = 0;
    for (size_t part = 0; part < G_N_ELEMENTS(parts); part++) {
        if (!parts[part].length)
            continue;
        if (part) {
            if (used == RSVG_MAX_CSS_SELECTOR_LENGTH)
                return FALSE;
            key[used++] = part == 1 ? '.' : '#';
        }
        if (parts[part].length > RSVG_MAX_CSS_SELECTOR_LENGTH - used)
            return FALSE;
        memcpy(key + used, parts[part].data, parts[part].length);
        used += parts[part].length;
    }
    key[used] = 0;
    *length = used;
    return TRUE;
}

/* Record only top-level comma positions. A single selector borrows the rule
 * bounds without allocating. An empty segment invalidates the whole prelude,
 * including selectors before it; validate before publishing declarations. */
static gboolean split_selectors(ParseSession* session,
                                SheetTokens* tokens,
                                Blocks* blocks,
                                const SheetRule* rule,
                                lxa_vector_t* commas,
                                size_t* count) {
    gboolean nonempty = FALSE;
    *count = 0;
    for (size_t at = rule->first; at < rule->end;) {
        SheetToken t;
        lxa_span_t text;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, at, &t, &text) != LXA_OK)
            return FALSE;
        if (t.kind == LXA2_CSS_COMMA) {
            if (!nonempty)
                return TRUE;
            if (lxa_vector_length(commas) >= RSVG_MAX_CSS_RULES || lxa_vector_push(commas, &at) != LXA_OK)
                return FALSE;
            nonempty = FALSE;
            at++;
        }
        else {
            Component part;
            if (!component(session, blocks, at, rule->end, t.kind, &part))
                return FALSE;
            nonempty |= t.kind != LXA2_CSS_SPACE;
            at = part.after;
        }
    }
    if (nonempty) {
        *count = lxa_vector_length(commas) + 1;
        if (*count > RSVG_MAX_CSS_RULES)
            return FALSE;
    }
    return TRUE;
}

/* Only top-level braces and at-rule semicolons terminate the prelude. A
 * declaration-shaped --name: prelude is not a qualified rule and must not
 * end the import prefix. Do not allocate selector offsets for opaque rules. */
static gboolean read_rule(ParseSession* session,
                          SheetTokens* tokens,
                          Blocks* blocks,
                          RuleFrame* frame,
                          SheetToken token,
                          lxa_span_t text,
                          SheetRule* rule) {
    gboolean at_rule = token.kind == LXA2_CSS_AT;
    gboolean custom = token.kind == LXA2_CSS_IDENT && text.length >= 2 && text.data[0] == '-' && text.data[1] == '-';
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
        rule->list |= token.kind == LXA2_CSS_COMMA;
        if (frame->at == frame->after)
            return TRUE;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, frame->at, &token, &text) != LXA_OK)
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
    lxa_vector_t rest;
    size_t count;
} Declarations;

/* Validate the rule before publishing its first property. Scan values as
 * components: a nested semicolon or !important is part of the value. */
static gboolean declarations(ParseSession* session,
                             SheetTokens* tokens,
                             Blocks* blocks,
                             RuleFrame frame,
                             Declarations* list) {
    gboolean no_more_blocks = FALSE;
    while (frame.at < frame.after) {
        SheetToken t;
        lxa_span_t text;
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
        gboolean custom = t.kind == LXA2_CSS_IDENT && text.length >= 2 && !memcmp(text.data, "--", 2);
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
            if (brace_after && (!value || (!custom && components > 3))) {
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
            else if (lxa_vector_push(&list->rest, &decl) != LXA_OK)
                return FALSE;
            list->count++;
        }
        else if (brace_after)
            frame.at = brace_after;
        else if (!no_more_blocks && frame.at < frame.after) {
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
    lxa_buffer_t overflow;
} PropertyText;

static gboolean value_piece(PropertyText* value, const void* bytes, size_t length) {
    if (length > RSVG_MAX_CSS_SIZE - value->length)
        return FALSE;
    size_t end = value->length + length;
    if (end >= sizeof(value->short_text)) {
        if (end >= value->overflow.capacity && lxa_buffer_reserve(&value->overflow, end + 1) != LXA_OK)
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

static gboolean property_text(ParseSession* session,
                              SheetTokens* tokens,
                              lxa_span_t source,
                              const Declaration* decl,
                              PropertyText* value) {
    value->text = value->short_text;
    value->length = 0;
    size_t end = 0;
    for (size_t i = decl->first; i < decl->after; i++) {
        SheetToken token;
        lxa_span_t cooked;
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, i, &token, &cooked) != LXA_OK || token.offset < end || token.offset > source.length ||
            token.length > source.length - token.offset)
            return FALSE;
        if (i != decl->first && end != token.offset && !value_piece(value, " ", 1))
            return FALSE; /* Don't join tokens separated by a discarded comment. */
        end = token.offset + token.length;
        lxa_span_t raw = {source.data + token.offset, token.length};
        switch (token.kind) {
            case LXA2_CSS_HASH:
                if (!value_piece(value, "#", 1))
                    return FALSE;
                break;
            case LXA2_CSS_IDENT:
                break;
            case LXA2_CSS_FUNCTION:
                if (keyword(cooked, "url"))
                    cooked = (lxa_span_t){(const uint8_t*)"url", 3};
                if (!value_piece(value, cooked.data, cooked.length))
                    return FALSE;
                cooked = (lxa_span_t){(const uint8_t*)"(", 1};
                break;
            case LXA2_CSS_DIMENSION: {
                if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, raw.length, NULL) != LXA_OK)
                    return FALSE;
                size_t n = token.detail;
                if (!n || n >= raw.length || !value_piece(value, raw.data, n))
                    return FALSE;
                break;
            }
            case LXA2_CSS_URL: {
                if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, cooked.length, NULL) != LXA_OK)
                    return FALSE;
                size_t j = 0;
                while (j < cooked.length && cooked.data[j] > ' ' && !strchr("()'\"\\", cooked.data[j]))
                    j++;
                if (!j || j != cooked.length) {
                    cooked = raw;
                    break;
                }
                if (!value_piece(value, "url(", 4) || !value_piece(value, cooked.data, j))
                    return FALSE;
                cooked = (lxa_span_t){(const uint8_t*)")", 1};
                break;
            }
            case LXA2_CSS_SPACE:
                cooked = (lxa_span_t){(const uint8_t*)" ", 1};
                break;
            default:
                cooked = raw;
        }
        if (!value_piece(value, cooked.data, cooked.length))
            return FALSE;
    }
    value->text[value->length] = '\0';
    return TRUE;
}

static gboolean emit_rule(ParseSession* session,
                          SheetTokens* tokens,
                          Blocks* blocks,
                          const SheetRule* rule,
                          lxa_span_t source,
                          const lxa_allocator_t* allocator) {
    Declarations list = {0};
    lxa_vector_t commas;
    size_t selector_count = rule->first < rule->end;
    PropertyText value;
    char key[RSVG_MAX_CSS_SELECTOR_LENGTH + 1];
    gboolean ok = FALSE;
    if (++session->rules > RSVG_MAX_CSS_RULES)
        return FALSE;
    if (lxa_vector_init(&commas, allocator, sizeof(size_t)) != LXA_OK)
        return FALSE;
    if (lxa_vector_bind_budget(&commas, &session->budget) != LXA_OK ||
        (rule->list && !split_selectors(session, tokens, blocks, rule, &commas, &selector_count)))
        goto selectors_done;
    if (!selector_count) {
        ok = TRUE;
        goto selectors_done;
    }
    if (lxa_vector_init(&list.rest, allocator, sizeof(Declaration)) != LXA_OK)
        goto selectors_done;
    if (lxa_vector_bind_budget(&list.rest, &session->budget) != LXA_OK ||
        lxa_buffer_init(&value.overflow, allocator) != LXA_OK)
        goto declarations_done;
    if (lxa_buffer_bind_budget(&value.overflow, &session->budget) != LXA_OK)
        goto value_done;
    if (!declarations(session, tokens, blocks, (RuleFrame){rule->end + 1, rule->body_after}, &list))
        goto value_done;
    for (size_t d = 0; d < list.count; d++) {
        void* slot = &list.first;
        if (d && lxa_vector_at(&list.rest, d - 1, &slot) != LXA_OK)
            goto value_done;
        const Declaration* decl = slot;
        SheetToken token;
        lxa_span_t name;
        if (lxa_size_add(session->source_order, 1, &session->source_order) != LXA_OK)
            goto value_done;
        if (session->document_order)
            *session->document_order = session->source_order;
        if (sheet_token(tokens, decl->name, &token, &name) != LXA_OK || name.length == 0 ||
            name.length > RSVG_MAX_CSS_SIZE || !property_text(session, tokens, source, decl, &value))
            goto value_done;
        size_t first = rule->first;
        for (size_t s = 0; s < selector_count; s++) {
            size_t key_length, after = rule->end;
            if (s + 1 < selector_count) {
                void* position;
                if (lxa_vector_at(&commas, s, &position) != LXA_OK)
                    goto value_done;
                after = *(const size_t*)position;
            }
            if (!selector_key(session, tokens, first, after, key, &key_length))
                goto value_done;
            first = after + 1;
            if (!key_length)
                continue;
            /* Estimate retained hash/strings overhead before publishing. */
            size_t charge, next_retained;
            size_t current = session->document_sheet ? session->engine->doc_retained : session->new_user_retained;
            if (lxa_size_add(key_length, name.length, &charge) != LXA_OK ||
                lxa_size_add(charge, value.length, &charge) != LXA_OK || lxa_size_add(charge, 512, &charge) != LXA_OK ||
                lxa_size_add(current, charge, &next_retained) != LXA_OK ||
                lxa_budget_charge(&session->budget, LXA_BUDGET_MEMORY, charge, NULL) != LXA_OK)
                goto value_done;
            if (session->document_sheet)
                session->engine->doc_retained = next_retained;
            else
                session->new_user_retained = next_retained;
            char* property = g_strndup((const char*)name.data, name.length);
            rsvg_css_define_style(session->props, key, property, value.text, decl->important, session->source_order);
            g_free(property);
        }
    }
    ok = TRUE;
value_done:
    lxa_buffer_destroy(&value.overflow);
declarations_done:
    lxa_vector_destroy(&list.rest);
selectors_done:
    lxa_vector_destroy(&commas);
    return ok;
}

static gboolean walk(ParseSession* session,
                     SheetTokens* tokens,
                     Blocks* blocks,
                     lxa_span_t source,
                     unsigned depth,
                     const lxa_allocator_t* allocator) {
    RuleFrame frames[RSVG_MAX_CSS_MEDIA_DEPTH] = {{0, blocks->end}};
    size_t level = 1;
    gboolean past_imports = FALSE;
    while (level) {
        RuleFrame* frame = &frames[level - 1];
        SheetRule rule;
        SheetToken token;
        lxa_span_t text;
        gboolean applies;
        if (frame->at >= frame->after) {
            level--;
            continue;
        }
        if (lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, 1, NULL) != LXA_OK ||
            sheet_token(tokens, frame->at, &token, &text) != LXA_OK)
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
            else if (rule.body_after && keyword(text, "media")) {
                past_imports = TRUE;
                if (!screen_media(session, tokens, blocks, rule.first, rule.end, &applies))
                    return FALSE;
                if (applies) {
                    if (level == RSVG_MAX_CSS_MEDIA_DEPTH)
                        return FALSE;
                    frames[level++] = (RuleFrame){rule.end + 1, rule.body_after};
                }
            }
            else
                past_imports = TRUE; /* Unknown at-rule stays opaque. */
        }
        else if (rule.body_after) {
            past_imports = TRUE;
            if (!emit_rule(session, tokens, blocks, &rule, source, allocator))
                return FALSE;
        }
    }
    return TRUE;
}

static gboolean parse_sheet(ParseSession* session, const char* source, size_t length, unsigned depth) {
    lxa_allocator_t allocator = session->engine->allocator;
    Blocks blocks;
    lxa_span_t bytes = {(const uint8_t*)source, length};
    SheetTokens sheet = {.source = bytes};
    gboolean ok = FALSE;
    if (length > RSVG_MAX_CSS_SIZE || length > G_MAXSSIZE ||
        (length && (source == NULL || !g_utf8_validate(source, length, NULL))) ||
        lxa_budget_accept_input(&session->budget, length, NULL) != LXA_OK ||
        lxa_budget_charge(&session->budget, LXA_BUDGET_WORK, length, NULL) != LXA_OK)
        return FALSE;
    if (lxa_vector_init(&sheet.entries, &allocator, sizeof(SheetToken)) != LXA_OK ||
        lxa_buffer_init(&sheet.decoded, &allocator) != LXA_OK ||
        lxa_vector_init(&blocks.entries, &allocator, sizeof(Block)) != LXA_OK)
        return FALSE; /* Initialization does not allocate. */
    if (lxa_vector_bind_budget(&sheet.entries, &session->budget) == LXA_OK &&
        lxa_buffer_bind_budget(&sheet.decoded, &session->budget) == LXA_OK &&
        lxa_vector_bind_budget(&blocks.entries, &session->budget) == LXA_OK &&
        lxa2_css_scan((lxa2_span){bytes.data, length}, RSVG_MAX_CSS_SIZE, collect_token, &sheet) == LXA2_OK &&
        index_blocks(session, &sheet, &blocks))
        ok = walk(session, &sheet, &blocks, bytes, depth, &allocator);
    lxa_vector_destroy(&blocks.entries);
    lxa_vector_destroy(&sheet.entries);
    lxa_buffer_destroy(&sheet.decoded);
    return ok;
}

gboolean rsvg_css_engine_parse_into_props(RsvgCssEngine* engine,
                                          GHashTable* props,
                                          const char* data,
                                          size_t length,
                                          gboolean emit_warnings) {
    ParseSession session = {0};
    lxa_limits_t limits = lxa_limits_default();
    gboolean ok;
    size_t carried;
    if (!length) {
        if (props != engine->doc_css_props)
            engine->user_retained = 0;
        return TRUE;
    }
    if (length > RSVG_MAX_CSS_SIZE) {
        if (emit_warnings)
            g_warning("CSS buffer too large (%lu bytes), ignoring", (unsigned long)length);
        return FALSE;
    }
    limits.max_input_bytes = RSVG_MAX_CSS_AGGREGATE;
    limits.max_memory_bytes = 64u * 1024u * 1024u;
    if (lxa_budget_init(&session.budget, &limits) != LXA_OK ||
        lxa_size_add(engine->doc_retained, engine->user_retained, &carried) != LXA_OK ||
        lxa_budget_charge(&session.budget, LXA_BUDGET_MEMORY, carried, NULL) != LXA_OK)
        return FALSE;
    session.engine = engine;
    session.document_sheet = props == engine->doc_css_props;
    session.document_order = session.document_sheet ? rsvg_css_engine_document_order(engine) : NULL;
    session.source_order = session.document_order ? *session.document_order : 0;
    session.props = props;
    session.imports = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    ok = parse_sheet(&session, data, length, 0);
    if (ok && !session.document_sheet)
        engine->user_retained = session.new_user_retained;
    g_hash_table_destroy(session.imports);
    if (!ok && emit_warnings)
        g_warning("CSS stylesheet could not be parsed within its limits");
    return ok;
}
