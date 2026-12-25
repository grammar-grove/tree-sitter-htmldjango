#include "tree_sitter/parser.h"

#include <stdlib.h>
#include <string.h>
#include <wctype.h>

enum TokenType {
    PAIRED_COMMENT_CONTENT,
    VERBATIM_CONTENT,
    VERBATIM_LABEL,
};

// Django compares the whole stripped tag ("endverbatim" plus the label, inner whitespace kept) with the string
// stored when the block opened (django/template/base.py, Lexer.create_token). Code points keep that exact.
#define LABEL_CAPACITY (TREE_SITTER_SERIALIZATION_BUFFER_SIZE / sizeof(int32_t))

typedef struct {
    uint32_t label_len;
    int32_t label[LABEL_CAPACITY];
} Scanner;

static void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

// Django's tag pattern cannot span lines.
static bool is_inline_space(int32_t c) { return c != '\n' && iswspace(c); }

static void skip_inline_space(TSLexer *lexer) {
    while (is_inline_space(lexer->lookahead)) {
        advance(lexer);
    }
}

static bool scan_str(TSLexer *lexer, const char *str) {
    for (; *str != '\0'; str++) {
        if (lexer->lookahead != *str) {
            return false;
        }
        advance(lexer);
    }
    return true;
}

// The label is everything between "verbatim" and "%}" without its trailing whitespace.
static bool scan_verbatim_label(Scanner *scanner, TSLexer *lexer) {
    // Django enters verbatim mode only when a literal space follows the tag name.
    if (lexer->lookahead != ' ') {
        return false;
    }

    uint32_t len = 0;
    uint32_t stripped_len = 0;

    while (is_inline_space(lexer->lookahead)) {
        if (len >= LABEL_CAPACITY) {
            return false;
        }
        scanner->label[len++] = lexer->lookahead;
        skip(lexer);
    }

    while (!lexer->eof(lexer) && lexer->lookahead != '\n') {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '%' && lexer->lookahead == '}') {
            if (stripped_len == 0) {
                return false;
            }
            scanner->label_len = stripped_len;
            lexer->result_symbol = VERBATIM_LABEL;
            return true;
        }
        if (len >= LABEL_CAPACITY) {
            return false;
        }
        scanner->label[len++] = c;
        if (!is_inline_space(c)) {
            stripped_len = len;
            lexer->mark_end(lexer);
        }
    }

    return false;
}

// Called after "{%": whether the rest of the tag closes the open verbatim block.
static bool scan_end_verbatim(const Scanner *scanner, TSLexer *lexer) {
    skip_inline_space(lexer);
    if (!scan_str(lexer, "endverbatim")) {
        return false;
    }
    for (uint32_t i = 0; i < scanner->label_len; i++) {
        if (lexer->lookahead != scanner->label[i]) {
            return false;
        }
        advance(lexer);
    }
    skip_inline_space(lexer);
    return scan_str(lexer, "%}");
}

// Called after "{%": Django ends a comment at the first tag that reads exactly "endcomment"; comments do not nest.
static bool scan_end_comment(TSLexer *lexer) {
    skip_inline_space(lexer);
    if (!scan_str(lexer, "endcomment")) {
        return false;
    }
    skip_inline_space(lexer);
    return scan_str(lexer, "%}");
}

// Consumes raw text up to the closing tag, leaving the token end before its "{%". Returns false at end of file.
static bool scan_raw_content(const Scanner *scanner, TSLexer *lexer, enum TokenType type) {
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead != '{') {
            advance(lexer);
            continue;
        }
        lexer->mark_end(lexer);
        advance(lexer);
        // Anything else, including a second "{", is looked at again by the next iteration.
        if (lexer->lookahead != '%') {
            continue;
        }
        advance(lexer);
        if (type == VERBATIM_CONTENT ? scan_end_verbatim(scanner, lexer) : scan_end_comment(lexer)) {
            return true;
        }
    }
    return false;
}

void *tree_sitter_htmldjango_external_scanner_create(void) { return calloc(1, sizeof(Scanner)); }

void tree_sitter_htmldjango_external_scanner_destroy(void *payload) { free(payload); }

unsigned tree_sitter_htmldjango_external_scanner_serialize(void *payload, char *buffer) {
    const Scanner *scanner = payload;
    unsigned size = scanner->label_len * sizeof(int32_t);
    if (size > 0) {
        memcpy(buffer, scanner->label, size);
    }
    return size;
}

void tree_sitter_htmldjango_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = payload;
    scanner->label_len = length / sizeof(int32_t);
    if (length > 0) {
        memcpy(scanner->label, buffer, length);
    }
}

bool tree_sitter_htmldjango_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = payload;

    // Both are valid only during error recovery, where scanning could swallow arbitrary source.
    if (valid_symbols[VERBATIM_LABEL] && valid_symbols[VERBATIM_CONTENT]) {
        return false;
    }

    if (valid_symbols[PAIRED_COMMENT_CONTENT]) {
        lexer->result_symbol = PAIRED_COMMENT_CONTENT;
        return scan_raw_content(scanner, lexer, PAIRED_COMMENT_CONTENT);
    }

    if (valid_symbols[VERBATIM_LABEL]) {
        return scan_verbatim_label(scanner, lexer);
    }

    if (valid_symbols[VERBATIM_CONTENT]) {
        // Django stays in verbatim mode to the end of the file when the block is never closed.
        if (scan_raw_content(scanner, lexer, VERBATIM_CONTENT)) {
            scanner->label_len = 0;
        } else {
            lexer->mark_end(lexer);
        }
        lexer->result_symbol = VERBATIM_CONTENT;
        return true;
    }

    return false;
}
