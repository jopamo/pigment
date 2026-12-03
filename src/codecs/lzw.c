/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*- */
/*
 * Copyright (C) 2018 Canonical Ltd.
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

#include "lzw.h"

/* Maximum number of codes */
#define MAX_CODES (1 << LZW_CODE_MAX)
G_STATIC_ASSERT(MAX_CODES <= G_MAXUINT16);

typedef struct {
    /* Last index this code represents */
    guint8 index;

    /* First index, inherited from the prefix when extending a phrase */
    guint8 first;

    /* Codeword of previous index or the EOI code if doesn't extend */
    guint16 extends;
} LZWCode;
G_STATIC_ASSERT(sizeof(LZWCode) == 4);

struct _LZWDecoder {
    GObject parent_instance;

    /* Initial code size */
    int min_code_size;

    /* Current code size */
    int code_size;

    /* Code table and special codes */
    int clear_code;
    int eoi_code;
    LZWCode code_table[MAX_CODES];
    /* Kept separate so each link followed during expansion still occupies four bytes. */
    guint16 lengths[MAX_CODES];
    int code_table_size;

    /* Low bits of an incomplete codeword, saved between feeds */
    guint pending;
    int pending_bits;

    /* Last code processed */
    int last_code;
};

G_DEFINE_TYPE(LZWDecoder, lzw_decoder, G_TYPE_OBJECT)

static void add_code(LZWDecoder* self, int code) {
    LZWCode* entry = &self->code_table[self->code_table_size];
    entry->index = self->code_table[code].first;
    entry->first = self->code_table[self->last_code].first;
    entry->extends = self->last_code;
    /* A phrase extends an older slot by one index, so its length is at most MAX_CODES. */
    self->lengths[self->code_table_size] = self->lengths[self->last_code] + 1;
    self->code_table_size++;
}

static gsize write_indexes(LZWDecoder* self, int c, guint8* output, gsize output_length) {
    gsize length = self->lengths[c];
    gsize count = MIN(length, output_length);

    /* Discard any suffix that falls beyond the destination before writing the prefix. */
    while (length > count) {
        c = self->code_table[c].extends;
        length--;
    }
    while (length != 0) {
        output[--length] = self->code_table[c].index;
        c = self->code_table[c].extends;
    }
    return count;
}

void lzw_decoder_class_init(LZWDecoderClass* klass) {}

void lzw_decoder_init(LZWDecoder* self) {}

LZWDecoder* lzw_decoder_new(guint8 code_size) {
    LZWDecoder* self;
    int i;

    g_return_val_if_fail(code_size > 0 && code_size <= LZW_CODE_MAX, NULL);

    self = g_object_new(lzw_decoder_get_type(), NULL);

    self->min_code_size = code_size;
    self->code_size = code_size;

    /* Add special clear and end of information codes */
    self->clear_code = 1 << (code_size - 1);
    self->eoi_code = self->clear_code + 1;

    for (i = 0; i <= self->eoi_code; i++) {
        self->code_table[i].index = i;
        self->code_table[i].first = i;
        self->lengths[i] = 1;
        self->code_table[i].extends = self->eoi_code;
        self->code_table_size++;
    }

    /* Start with an empty codeword following an implicit clear codeword */
    self->last_code = self->clear_code;

    return self;
}

gsize lzw_decoder_feed(LZWDecoder* self, guint8* input, gsize input_length, guint8* output, gsize output_length) {
    gsize i = 0, n_written = 0;
    guint pending;
    int pending_bits;

    g_return_val_if_fail(LZW_IS_DECODER(self), 0);

    /* Ignore data after "end of information" codeword */
    if (self->last_code == self->eoi_code)
        return 0;

    pending = self->pending;
    pending_bits = self->pending_bits;
    while (TRUE) {
        int code;

        /* Read only enough bytes for this code. A refill shifts by at most 11 bits. */
        while (pending_bits < self->code_size) {
            if (i == input_length) {
                self->pending = pending;
                self->pending_bits = pending_bits;
                return n_written;
            }
            pending |= (guint)input[i++] << pending_bits;
            pending_bits += 8;
        }
        code = pending & ((1u << self->code_size) - 1);
        pending >>= self->code_size;
        pending_bits -= self->code_size;

        /* Stop on "end of information" codeword */
        if (code == self->eoi_code) {
            self->last_code = code;
            return n_written;
        }

        /* Reset the code table on "clear" */
        if (code == self->clear_code) {
            self->code_table_size = self->eoi_code + 1;
            self->code_size = self->min_code_size;
        }
        else {
            /* Add a new code word if space.
             * The first code after a clear is skipped */
            if (self->last_code != self->clear_code && self->code_table_size < MAX_CODES) {
                if (code < self->code_table_size)
                    add_code(self, code);
                else
                    add_code(self, self->last_code);

                /* When table is full increase code size */
                if (self->code_table_size == (1 << self->code_size) && self->code_size < LZW_CODE_MAX)
                    self->code_size++;
            }

            /* Invalid code received - just stop here */
            if (code >= self->code_table_size) {
                self->last_code = self->eoi_code;
                return n_written;
            }

            /* Convert codeword into indexes */
            n_written += write_indexes(self, code, output + n_written, output_length - n_written);
        }

        self->last_code = code;
        /* On output exhaustion the remainder of this feed is discarded. */
        if (n_written >= output_length) {
            self->pending = 0;
            self->pending_bits = 0;
            return output_length;
        }
    }
}
