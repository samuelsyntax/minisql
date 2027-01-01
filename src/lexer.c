/* lexer.c - turns an SQL string into a list of tokens. */
#include "sql.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>

static void seterr(char* err, size_t n, const char* msg) {
    snprintf(err, n, "%s", msg);
}

static bool starts_number(const char* text) {
    if (*text == '+' || *text == '-') text++;
    return isdigit((unsigned char)*text) || (*text == '.' && isdigit((unsigned char)text[1]));
}

static bool read_number(const char* text, const char** end, Token* token) {
    const char* after = text;
    if (*after == '+' || *after == '-') after++;
    while (isdigit((unsigned char)*after)) after++;
    bool real = *after == '.';
    if (real) {
        after++;
        while (isdigit((unsigned char)*after)) after++;
    }
    if (*after == 'e' || *after == 'E') {
        const char* exponent = after + 1;
        if (*exponent == '+' || *exponent == '-') exponent++;
        if (!isdigit((unsigned char)*exponent)) return false;
        do { exponent++; } while (isdigit((unsigned char)*exponent));
        after = exponent;
        real = true;
    }
    char* parsed;
    errno = 0;
    if (real) {
        token->rval = strtod(text, &parsed);
        if (!isfinite(token->rval)) return false;
        token->type = TK_REAL;
    } else {
        token->ival = strtoll(text, &parsed, 10);
        if (errno) return false;
        token->type = TK_INT;
    }
    if (parsed != after) return false;
    *end = after;
    return true;
}

bool lex(const char* s, TokenList* out, char* err, size_t errlen) {
    out->count = 0; out->pos = 0;
    size_t i = 0;
    while (1) {
        while (isspace((unsigned char)s[i])) i++;
        if (out->count >= MAX_TOKENS - 1) { seterr(err, errlen, "statement too long"); return false; }
        Token* t = &out->tokens[out->count];
        memset(t, 0, sizeof *t);
        char c = s[i];

        if (c == '\0') { t->type = TK_EOF; out->count++; return true; }

        if (isalpha((unsigned char)c) || c == '_') {
            size_t n = 0;
            while ((isalnum((unsigned char)s[i]) || s[i] == '_') && n < MAX_TEXT_LEN) t->text[n++] = s[i++];
            t->type = TK_IDENT;
        } else if (starts_number(s + i)) {
            const char* end;
            if (!read_number(s + i, &end, t)) { seterr(err, errlen, "invalid or out-of-range numeric literal"); return false; }
            i = (size_t)(end - s);
        } else if (c == '\'' || c == '"' || c == '[') {
            char close = c == '[' ? ']' : c;
            i++;
            size_t n = 0;
            for (;;) {
                if (s[i] == '\0') {
                    seterr(err, errlen, c == '\'' ? "unterminated string literal" : "unterminated identifier");
                    return false;
                }
                if (s[i] == close) {
                    if (c == '[' || s[i + 1] != close) { i++; break; }
                    i++;                            /* keep one of the doubled delimiters */
                }
                if (n == MAX_TEXT_LEN) { seterr(err, errlen, "quoted value too long"); return false; }
                t->text[n++] = s[i];
                i++;
            }
            t->type = c == '\'' ? TK_STRING : TK_QUOTED_IDENT;
        } else {
            i++;
            switch (c) {
                case '(': t->type = TK_LPAREN; break;
                case ')': t->type = TK_RPAREN; break;
                case ',': t->type = TK_COMMA;  break;
                case ';': t->type = TK_SEMI;   break;
                case '*': t->type = TK_STAR;   break;
                case '.': t->type = TK_DOT;    break;
                case '=': if (s[i] == '=') i++; t->type = TK_EQ; break;
                case '!': if (s[i] == '=') { i++; t->type = TK_NE; break; }
                          seterr(err, errlen, "unexpected character '!'"); return false;
                case '<': if (s[i] == '=') { i++; t->type = TK_LE; }
                          else if (s[i] == '>') { i++; t->type = TK_NE; }
                          else t->type = TK_LT;
                          break;
                case '>': if (s[i] == '=') { i++; t->type = TK_GE; } else t->type = TK_GT; break;
                default: {
                    char m[48]; snprintf(m, sizeof m, "unexpected character '%c'", c);
                    seterr(err, errlen, m); return false;
                }
            }
        }
        out->count++;
    }
}
