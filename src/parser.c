/*
 * parser.c - recursive-descent SQL parser. Produces a Statement struct.
 *
 * Grammar (keywords are case-insensitive):
 *   CREATE TABLE name ( col INT | col TEXT(n) , ... )
 *   INSERT INTO name VALUES ( v, ... )
 *   SELECT [DISTINCT] (* | COUNT(*) | colref, ...) FROM name
 *          [ [INNER] JOIN name ON colref = colref ] [ WHERE expr ]
 *          [ ORDER BY term [ASC | DESC], ... ] [ LIMIT n [ OFFSET n ] ]
 *   UPDATE name SET col = v [, col = v]* [ WHERE ... ]
 *   DELETE FROM name [ WHERE ... ]
 *   BEGIN [TRANSACTION] | COMMIT | ROLLBACK
 *   colref := col | table.col      cond := colref (=|!=|<>|<|>|<=|>=) literal
 */
#include "sql.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef struct { TokenList* tl; char* err; size_t errlen; } P;

static Token* peek(P* p) { return &p->tl->tokens[p->tl->pos]; }
static Token* next(P* p) { Token* t = peek(p); if (t->type != TK_EOF) p->tl->pos++; return t; }
static bool fail(P* p, const char* msg) { snprintf(p->err, p->errlen, "%s", msg); return false; }

static bool is_kw(P* p, const char* kw) { return peek(p)->type == TK_IDENT && strcasecmp(peek(p)->text, kw) == 0; }
static bool accept_kw(P* p, const char* kw) { if (is_kw(p, kw)) { next(p); return true; } return false; }
static bool expect_kw(P* p, const char* kw) {
    if (accept_kw(p, kw)) return true;
    char m[96]; snprintf(m, sizeof m, "syntax error: expected %s", kw); return fail(p, m);
}
static bool accept(P* p, TokenType t) { if (peek(p)->type == t) { next(p); return true; } return false; }
static bool expect(P* p, TokenType t, const char* what) {
    if (accept(p, t)) return true;
    char m[96]; snprintf(m, sizeof m, "syntax error: expected %s", what); return fail(p, m);
}

static bool parse_ident(P* p, char* dst, size_t cap, const char* what) {
    if (peek(p)->type != TK_IDENT && peek(p)->type != TK_QUOTED_IDENT) {
        char m[96]; snprintf(m, sizeof m, "syntax error: expected %s", what); return fail(p, m);
    }
    if (!peek(p)->text[0]) return fail(p, "identifier cannot be empty");
    if (strlen(peek(p)->text) >= cap) return fail(p, "identifier too long");
    snprintf(dst, cap, "%s", next(p)->text);
    return true;
}

static bool parse_value(P* p, Value* v) {
    Token* t = peek(p);
    memset(v, 0, sizeof *v);
    if (t->type == TK_INT)    { v->is_int = true; v->i = t->ival; next(p); return true; }
    if (t->type == TK_STRING) { v->is_int = false; snprintf(v->s, sizeof v->s, "%s", t->text); next(p); return true; }
    return fail(p, "syntax error: expected a number or 'string' value");
}

static bool parse_colref(P* p, ColRef* c) {
    memset(c, 0, sizeof *c);
    char first[MAX_NAME_LEN];
    if (!parse_ident(p, first, sizeof first, "column name")) return false;
    if (accept(p, TK_DOT)) {
        c->has_table = true;
        snprintf(c->table, sizeof c->table, "%s", first);
        return parse_ident(p, c->col, sizeof c->col, "column name");
    }
    if (strlen(first) >= MAX_COL_NAME_LEN) return fail(p, "column name too long");
    snprintf(c->col, sizeof c->col, "%s", first);
    return true;
}

static int where_node(Statement* st, WhereOp op, int left, int right) {
    int index = st->nwhere++;
    st->where_nodes[index] = (WhereNode){ op, left, right };
    return index;
}

static bool parse_or(P* p, Statement* st, int* root);

static bool parse_where_term(P* p, Statement* st, int* root) {
    if (accept(p, TK_LPAREN))
        return parse_or(p, st, root) && expect(p, TK_RPAREN, "')'");

    if (st->nconds >= MAX_CONDS) return fail(p, "too many WHERE conditions");
    Condition* c = &st->conds[st->nconds];
    if (!parse_colref(p, &c->left)) return false;
    switch (peek(p)->type) {
        case TK_EQ: c->op = OP_EQ; break;  case TK_NE: c->op = OP_NE; break;
        case TK_LT: c->op = OP_LT; break;  case TK_GT: c->op = OP_GT; break;
        case TK_LE: c->op = OP_LE; break;  case TK_GE: c->op = OP_GE; break;
        default: return fail(p, "syntax error: expected a comparison operator");
    }
    next(p);
    if (!parse_value(p, &c->rhs)) return false;
    *root = where_node(st, WHERE_CMP, (int)st->nconds++, 0);
    return true;
}

static bool parse_and(P* p, Statement* st, int* root) {
    if (!parse_where_term(p, st, root)) return false;
    while (accept_kw(p, "AND")) {
        int right;
        if (!parse_where_term(p, st, &right)) return false;
        *root = where_node(st, WHERE_AND, *root, right);
    }
    return true;
}

static bool parse_or(P* p, Statement* st, int* root) {
    if (!parse_and(p, st, root)) return false;
    while (accept_kw(p, "OR")) {
        int right;
        if (!parse_and(p, st, &right)) return false;
        *root = where_node(st, WHERE_OR, *root, right);
    }
    return true;
}

static bool parse_where(P* p, Statement* st) {
    return !accept_kw(p, "WHERE") || parse_or(p, st, &st->where_root);
}

static bool parse_order(P* p, Statement* st) {
    if (!accept_kw(p, "ORDER")) return true;
    if (!expect_kw(p, "BY")) return false;
    do {
        if (st->norder == MAX_RESULT_COLUMNS) return fail(p, "too many ORDER BY terms");
        OrderTerm* term = &st->order[st->norder++];
        if (peek(p)->type == TK_INT) {
            term->position = next(p)->ival;
            if (term->position < 1) return fail(p, "ORDER BY position must be positive");
        } else if (!parse_colref(p, &term->column)) return false;
        term->descending = accept_kw(p, "DESC");
        if (!term->descending) accept_kw(p, "ASC");
    } while (accept(p, TK_COMMA));
    return true;
}

static bool parse_limit(P* p, Statement* st) {
    if (!accept_kw(p, "LIMIT")) return true;
    st->has_limit = true;
    if (peek(p)->type != TK_INT) return fail(p, "LIMIT expects an integer");
    st->limit = next(p)->ival;
    if (accept(p, TK_COMMA)) {
        if (peek(p)->type != TK_INT) return fail(p, "LIMIT expects an integer after ','");
        if (st->limit > 0) st->offset = (uint64_t)st->limit;
        st->limit = next(p)->ival;
    } else if (accept_kw(p, "OFFSET")) {
        if (peek(p)->type != TK_INT) return fail(p, "OFFSET expects an integer");
        int64_t offset = next(p)->ival;
        if (offset > 0) st->offset = (uint64_t)offset;
    }
    return true;
}

static bool parse_create(P* p, Statement* st) {
    st->type = ST_CREATE;
    if (!expect_kw(p, "TABLE")) return false;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (!expect(p, TK_LPAREN, "'('")) return false;
    uint32_t off = 0;
    do {
        if (st->new_ncols >= MAX_COLUMNS) return fail(p, "too many columns (max 6)");
        ColumnDef* c = &st->new_cols[st->new_ncols];
        memset(c, 0, sizeof *c);
        if (!parse_ident(p, c->name, sizeof c->name, "column name")) return false;
        if (accept_kw(p, "INT") || accept_kw(p, "INTEGER")) {
            c->type = COL_INT; c->size = 8;
        } else if (accept_kw(p, "TEXT")) {
            c->type = COL_TEXT; c->size = 32;                 /* default width */
            if (accept(p, TK_LPAREN)) {
                if (peek(p)->type != TK_INT || peek(p)->ival < 1 || peek(p)->ival > MAX_TEXT_LEN)
                    return fail(p, "TEXT size must be between 1 and 255");
                c->size = (uint32_t)next(p)->ival;
                if (!expect(p, TK_RPAREN, "')'")) return false;
            }
        } else return fail(p, "unknown column type (use INT or TEXT(n))");
        c->offset = off; off += c->size;
        for (uint32_t j = 0; j < st->new_ncols; j++)
            if (strcasecmp(st->new_cols[j].name, c->name) == 0) return fail(p, "duplicate column name");
        st->new_ncols++;
    } while (accept(p, TK_COMMA));
    return expect(p, TK_RPAREN, "')'");
}

static bool parse_insert(P* p, Statement* st) {
    st->type = ST_INSERT;
    if (!expect_kw(p, "INTO")) return false;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (!expect_kw(p, "VALUES")) return false;
    if (!expect(p, TK_LPAREN, "'('")) return false;
    do {
        if (st->nvalues >= MAX_COLUMNS) return fail(p, "too many values");
        if (!parse_value(p, &st->values[st->nvalues++])) return false;
    } while (accept(p, TK_COMMA));
    return expect(p, TK_RPAREN, "')'");
}

static bool parse_select(P* p, Statement* st) {
    st->type = ST_SELECT;
    st->select_distinct = accept_kw(p, "DISTINCT");
    if (!st->select_distinct) accept_kw(p, "ALL");
    if (accept(p, TK_STAR)) {
        st->select_star = true;
    } else if (is_kw(p, "COUNT")) {
        next(p);
        if (!expect(p, TK_LPAREN, "'('") || !expect(p, TK_STAR, "'*'") || !expect(p, TK_RPAREN, "')'")) return false;
        st->select_count = true;
    } else {
        do {
            if (st->nselect >= MAX_RESULT_COLUMNS) return fail(p, "too many selected columns");
            if (!parse_colref(p, &st->select_cols[st->nselect++])) return false;
        } while (accept(p, TK_COMMA));
    }
    if (!expect_kw(p, "FROM")) return false;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (is_kw(p, "INNER") || is_kw(p, "JOIN")) {
        accept_kw(p, "INNER");
        if (!expect_kw(p, "JOIN")) return false;
        st->has_join = true;
        if (!parse_ident(p, st->join_table, sizeof st->join_table, "table name")) return false;
        if (!expect_kw(p, "ON")) return false;
        if (!parse_colref(p, &st->on_left)) return false;
        if (!expect(p, TK_EQ, "'='")) return false;
        if (!parse_colref(p, &st->on_right)) return false;
    }
    return parse_where(p, st) && parse_order(p, st) && parse_limit(p, st);
}

static bool parse_update(P* p, Statement* st) {
    st->type = ST_UPDATE;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (!expect_kw(p, "SET")) return false;
    do {
        if (st->nsets >= MAX_COLUMNS) return fail(p, "too many SET assignments");
        if (!parse_ident(p, st->set_cols[st->nsets], MAX_COL_NAME_LEN, "column name")) return false;
        if (!expect(p, TK_EQ, "'='")) return false;
        if (!parse_value(p, &st->set_vals[st->nsets])) return false;
        st->nsets++;
    } while (accept(p, TK_COMMA));
    return parse_where(p, st);
}

static bool parse_delete(P* p, Statement* st) {
    st->type = ST_DELETE;
    if (!expect_kw(p, "FROM")) return false;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    return parse_where(p, st);
}

bool parse_statement(TokenList* tl, Statement* st, char* err, size_t errlen) {
    P p = { tl, err, errlen };
    memset(st, 0, sizeof *st);
    tl->pos = 0;
    bool ok;
    if      (accept_kw(&p, "CREATE"))   ok = parse_create(&p, st);
    else if (accept_kw(&p, "INSERT"))   ok = parse_insert(&p, st);
    else if (accept_kw(&p, "SELECT"))   ok = parse_select(&p, st);
    else if (accept_kw(&p, "UPDATE"))   ok = parse_update(&p, st);
    else if (accept_kw(&p, "DELETE"))   ok = parse_delete(&p, st);
    else if (accept_kw(&p, "BEGIN"))    { accept_kw(&p, "TRANSACTION"); st->type = ST_BEGIN;    ok = true; }
    else if (accept_kw(&p, "COMMIT"))   { st->type = ST_COMMIT;   ok = true; }
    else if (accept_kw(&p, "ROLLBACK")) { st->type = ST_ROLLBACK; ok = true; }
    else ok = fail(&p, "syntax error: unrecognised statement");
    if (!ok) return false;
    accept(&p, TK_SEMI);
    if (peek(&p)->type != TK_EOF) return fail(&p, "syntax error: unexpected text after end of statement");
    return true;
}
