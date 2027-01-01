/* lexer.c - turns an SQL string into a list of tokens. */
#include "sql.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

static void seterr(char* err, size_t n, const char* msg) {
    snprintf(err, n, "%s", msg);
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
        } else if (isdigit((unsigned char)c) || (c == '-' && isdigit((unsigned char)s[i + 1]))) {
            char buf[32]; size_t n = 0;
            buf[n++] = s[i++];
            while (isdigit((unsigned char)s[i]) && n < sizeof buf - 1) buf[n++] = s[i++];
            buf[n] = '\0';
            errno = 0;
            t->ival = strtoll(buf, NULL, 10);
            if (errno) { seterr(err, errlen, "integer out of range"); return false; }
            t->type = TK_INT;
        } else if (c == '\'') {
            i++;
            size_t n = 0;
            for (;;) {
                if (s[i] == '\0') { seterr(err, errlen, "unterminated string literal"); return false; }
                if (s[i] == '\'') {
                    if (s[i + 1] == '\'') { if (n < MAX_TEXT_LEN) t->text[n++] = '\''; i += 2; continue; }
                    i++; break;                     /* closing quote */
                }
                if (n < MAX_TEXT_LEN) t->text[n++] = s[i];
                i++;
            }
            t->type = TK_STRING;
        } else {
            i++;
            switch (c) {
                case '(': t->type = TK_LPAREN; break;
                case ')': t->type = TK_RPAREN; break;
                case ',': t->type = TK_COMMA;  break;
                case ';': t->type = TK_SEMI;   break;
                case '*': t->type = TK_STAR;   break;
                case '.': t->type = TK_DOT;    break;
                case '=': t->type = TK_EQ;     break;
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
