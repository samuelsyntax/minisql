/*
 * parser.c - recursive-descent SQL parser. Produces a Statement struct.
 *
 * Grammar (keywords are case-insensitive):
 *   CREATE TABLE [IF NOT EXISTS] name (col type [NOT NULL] [UNIQUE] [DEFAULT literal], ...)
 *   DROP TABLE [IF EXISTS] name
 *   ALTER TABLE name RENAME [COLUMN col] TO name | ADD [COLUMN] col type
 *   INSERT INTO name [(col, ...)] VALUES (v, ...), ... | DEFAULT VALUES
 *   SELECT [DISTINCT] (* | result [AS alias], ...) FROM name [AS alias]
 *          [ [INNER | CROSS | LEFT | RIGHT | FULL] JOIN source [ ON expr ] ] [ WHERE expr ]
 *          [ GROUP BY term, ... ] [ HAVING expr ]
 *          [ ORDER BY term [ASC | DESC] [NULLS FIRST | NULLS LAST], ... ]
 *          [ LIMIT n [ OFFSET n ] ]
 *   UPDATE name SET col = v [, col = v]* [ WHERE ... ]
 *   DELETE FROM name [ WHERE ... ]
 *   BEGIN [TRANSACTION] | COMMIT | ROLLBACK
 *   colref := col | table.col      cond := colref (=|!=|<>|<|>|<=|>=) literal
 */
#include "sql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct { TokenList* tl; char* err; size_t errlen; Statement* owner; unsigned depth; } P;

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
    if (accept_kw(p, "NULL")) { v->is_null = true; return true; }
    if (t->type == TK_INT)    { v->is_int = true; v->i = t->ival; next(p); return true; }
    if (t->type == TK_REAL)   { v->is_real = true; v->r = t->rval; next(p); return true; }
    if (t->type == TK_STRING) { v->is_int = false; snprintf(v->s, sizeof v->s, "%s", t->text); next(p); return true; }
    return fail(p, "syntax error: expected a number, string, or NULL");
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
    snprintf(c->col, sizeof c->col, "%s", first);
    return true;
}

static int filter_node(Filter* filter, FilterOp op, int left, int right) {
    int index = filter->nnodes++;
    filter->nodes[index] = (FilterNode){ op, left, right, false };
    return index;
}

static bool parse_query_expr(P* p, QueryExpr* expr);
static bool parse_select(P* p, Statement* st);
static bool parse_select_entry(P* p, Statement* st);
static bool parse_or(P* p, Filter* filter, bool allow_aggregate, int* root);

static Statement* new_query(P* p) {
    Statement* query = calloc(1, sizeof *query);
    if (query) {
        query->allocations = p->owner->allocations;
        p->owner->allocations = query;
    }
    return query;
}

static bool parse_subquery(P* p, Statement** out, bool enclosed) {
    if (p->depth == 12) return fail(p, "subqueries are nested too deeply");
    *out = new_query(p);
    if (!*out) return fail(p, "not enough memory to parse subquery");
    p->depth++;
    bool ok = parse_select_entry(p, *out);
    p->depth--;
    return ok && (!enclosed || expect(p, TK_RPAREN, "')'"));
}

static bool starts_select(P* p) {
    return is_kw(p, "SELECT") || is_kw(p, "WITH");
}

static bool append_filter_condition(P* p, Filter* filter, QueryExpr expr, CmpOp op,
                                    bool has_literal, int* root) {
    if (filter->nconditions >= MAX_CONDS) return fail(p, "too many filter conditions");
    Condition* condition = &filter->conditions[filter->nconditions];
    condition->left = expr;
    condition->op = op;
    if (has_literal && !parse_value(p, &condition->rhs)) return false;
    *root = filter_node(filter, FILTER_CMP, (int)filter->nconditions++, 0);
    return true;
}

static bool parse_filter_term(P* p, Filter* filter, bool allow_aggregate, int* root) {
    bool negate = false;
    while (accept_kw(p, "NOT")) negate = !negate;
    if (accept_kw(p, "EXISTS")) {
        if (!expect(p, TK_LPAREN, "'('") ||
            !append_filter_condition(p, filter, (QueryExpr){0}, OP_EXISTS, false, root) ||
            !parse_subquery(p, &filter->conditions[filter->nconditions - 1].subquery, true)) return false;
    } else if (accept(p, TK_LPAREN)) {
        if (!parse_or(p, filter, allow_aggregate, root) || !expect(p, TK_RPAREN, "')'")) return false;
    } else {
        QueryExpr expr = {0};
        if (!parse_query_expr(p, &expr)) return false;
        if (!allow_aggregate && expr.aggregate) return fail(p, "aggregate is only allowed in HAVING");

        bool negated_operator = accept_kw(p, "NOT");
        if (accept_kw(p, "IS")) {
            if (negated_operator) return fail(p, "syntax error: expected LIKE, BETWEEN, or IN after NOT");
            CmpOp op = accept_kw(p, "NOT") ? OP_NOT_NULL : OP_IS_NULL;
            if (!expect_kw(p, "NULL") || !append_filter_condition(p, filter, expr, op, false, root)) return false;
        } else if (accept_kw(p, "LIKE")) {
            if (peek(p)->type != TK_STRING && !is_kw(p, "NULL")) return fail(p, "LIKE expects a text pattern");
            if (!append_filter_condition(p, filter, expr, OP_LIKE, true, root)) return false;
        } else if (accept_kw(p, "BETWEEN")) {
            int upper;
            if (!append_filter_condition(p, filter, expr, OP_GE, true, root) ||
                !expect_kw(p, "AND") ||
                !append_filter_condition(p, filter, expr, OP_LE, true, &upper)) return false;
            *root = filter_node(filter, FILTER_AND, *root, upper);
        } else if (accept_kw(p, "IN")) {
            if (!expect(p, TK_LPAREN, "'('")) return false;
            if (starts_select(p)) {
                if (!append_filter_condition(p, filter, expr, OP_IN_QUERY, false, root) ||
                    !parse_subquery(p, &filter->conditions[filter->nconditions - 1].subquery, true)) return false;
            } else {
                if (!append_filter_condition(p, filter, expr, OP_EQ, true, root)) return false;
                while (accept(p, TK_COMMA)) {
                    int term;
                    if (!append_filter_condition(p, filter, expr, OP_EQ, true, &term)) return false;
                    *root = filter_node(filter, FILTER_OR, *root, term);
                }
                if (!expect(p, TK_RPAREN, "')'")) return false;
            }
        } else {
            if (negated_operator) return fail(p, "syntax error: expected LIKE, BETWEEN, or IN after NOT");
            CmpOp op;
            switch (peek(p)->type) {
                case TK_EQ: op = OP_EQ; break;  case TK_NE: op = OP_NE; break;
                case TK_LT: op = OP_LT; break;  case TK_GT: op = OP_GT; break;
                case TK_LE: op = OP_LE; break;  case TK_GE: op = OP_GE; break;
                default: return fail(p, "syntax error: expected a comparison operator");
            }
            next(p);
            if (accept(p, TK_LPAREN)) {
                if (!append_filter_condition(p, filter, expr, op, false, root) ||
                    !parse_subquery(p, &filter->conditions[filter->nconditions - 1].subquery, true)) return false;
            } else if ((peek(p)->type == TK_IDENT || peek(p)->type == TK_QUOTED_IDENT) && !is_kw(p, "NULL")) {
                if (!append_filter_condition(p, filter, expr, op, false, root)) return false;
                Condition* comparison = &filter->conditions[filter->nconditions - 1];
                comparison->has_right_expr = true;
                if (!parse_query_expr(p, &comparison->right_expr)) return false;
                if (!allow_aggregate && comparison->right_expr.aggregate)
                    return fail(p, "aggregate is only allowed in HAVING");
            } else if (!append_filter_condition(p, filter, expr, op, true, root)) return false;
        }
        if (negated_operator) negate = !negate;
    }
    if (negate) filter->nodes[*root].negate = !filter->nodes[*root].negate;
    return true;
}

static bool parse_and(P* p, Filter* filter, bool allow_aggregate, int* root) {
    if (!parse_filter_term(p, filter, allow_aggregate, root)) return false;
    while (accept_kw(p, "AND")) {
        int right;
        if (!parse_filter_term(p, filter, allow_aggregate, &right)) return false;
        *root = filter_node(filter, FILTER_AND, *root, right);
    }
    return true;
}

static bool parse_or(P* p, Filter* filter, bool allow_aggregate, int* root) {
    if (!parse_and(p, filter, allow_aggregate, root)) return false;
    while (accept_kw(p, "OR")) {
        int right;
        if (!parse_and(p, filter, allow_aggregate, &right)) return false;
        *root = filter_node(filter, FILTER_OR, *root, right);
    }
    return true;
}

static bool parse_where(P* p, Statement* st) {
    return !accept_kw(p, "WHERE") || parse_or(p, &st->where, false, &st->where.root);
}

const char* aggregate_name(Aggregate aggregate) {
    const char* names[] = { "", "COUNT", "SUM", "AVG", "MIN", "MAX", "TOTAL" };
    return names[aggregate];
}

static bool parse_query_expr(P* p, QueryExpr* expr) {
    if (is_kw(p, "EXISTS") && p->tl->tokens[p->tl->pos + 1].type == TK_LPAREN) {
        next(p);
        next(p);
        expr->exists = true;
        return parse_subquery(p, &expr->scalar, true);
    }
    if (accept(p, TK_LPAREN)) return parse_subquery(p, &expr->scalar, true);
    if (peek(p)->type == TK_INT || peek(p)->type == TK_REAL || peek(p)->type == TK_STRING || is_kw(p, "NULL")) {
        expr->has_literal = true;
        return parse_value(p, &expr->literal);
    }
    if (peek(p)->type == TK_IDENT && p->tl->tokens[p->tl->pos + 1].type == TK_LPAREN) {
        for (Aggregate agg = AGG_COUNT; agg <= AGG_TOTAL; agg++) {
            if (is_kw(p, aggregate_name(agg))) { expr->aggregate = agg; break; }
        }
        if (!expr->aggregate) return fail(p, "unsupported SQL function");
        next(p);
        next(p);                        /* '(' */
        expr->distinct = accept_kw(p, "DISTINCT");
        if (!expr->distinct) accept_kw(p, "ALL");
        expr->star = !expr->distinct && expr->aggregate == AGG_COUNT && accept(p, TK_STAR);
        if (!expr->star) {
            if (peek(p)->type == TK_INT || peek(p)->type == TK_REAL || peek(p)->type == TK_STRING || is_kw(p, "NULL")) {
                expr->has_literal = true;
                if (!parse_value(p, &expr->literal)) return false;
            } else if (!parse_colref(p, &expr->column)) return false;
        }
        return expect(p, TK_RPAREN, "')'");
    }
    return parse_colref(p, &expr->column);
}

static bool parse_terms(P* p, OrderTerm* terms, uint32_t* count, bool ordering) {
    if (!expect_kw(p, "BY")) return false;
    do {
        if (*count == MAX_RESULT_COLUMNS) return fail(p, "too many BY terms");
        OrderTerm* term = &terms[(*count)++];
        if (peek(p)->type == TK_INT) {
            term->position = next(p)->ival;
            if (term->position < 1) return fail(p, "column position must be positive");
        } else if (!parse_query_expr(p, &term->expr)) return false;
        if (ordering) {
            term->descending = accept_kw(p, "DESC");
            if (!term->descending) accept_kw(p, "ASC");
            if (accept_kw(p, "NULLS")) {
                if (accept_kw(p, "FIRST")) term->nulls = NULLS_FIRST;
                else if (accept_kw(p, "LAST")) term->nulls = NULLS_LAST;
                else return fail(p, "syntax error: expected FIRST or LAST after NULLS");
            }
        }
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

static bool parse_column(P* p, Statement* st) {
    if (st->new_ncols >= MAX_COLUMNS) return fail(p, "too many columns (max 6)");
    ColumnDef* column = &st->new_cols[st->new_ncols];
    Value* default_value = &st->new_defaults[st->new_ncols];
    default_value->is_null = true;
    if (!parse_ident(p, column->name, sizeof column->name, "column name")) return false;
    if (accept_kw(p, "INT") || accept_kw(p, "INTEGER")) {
        column->type = COL_INT;
        column->size = 8;
    } else if (accept_kw(p, "REAL") || accept_kw(p, "FLOAT") || accept_kw(p, "DOUBLE")) {
        column->type = COL_REAL;
        column->size = sizeof(double);
    } else if (accept_kw(p, "TEXT")) {
        column->type = COL_TEXT;
        column->size = 32;
        if (accept(p, TK_LPAREN)) {
            if (peek(p)->type != TK_INT || peek(p)->ival < 1 || peek(p)->ival > MAX_TEXT_LEN)
                return fail(p, "TEXT size must be between 1 and 255");
            column->size = (uint32_t)next(p)->ival;
            if (!expect(p, TK_RPAREN, "')'")) return false;
        }
    } else return fail(p, "unknown column type (use INT, REAL, or TEXT(n))");

    uint8_t bit = (uint8_t)(1u << st->new_ncols);
    for (;;) {
        if (accept_kw(p, "NOT")) {
            if (!expect_kw(p, "NULL")) return false;
            st->new_not_null |= bit;
        } else if (accept_kw(p, "DEFAULT")) {
            bool parenthesized = accept(p, TK_LPAREN);
            if (!parse_value(p, default_value)) return false;
            if (parenthesized && !expect(p, TK_RPAREN, "')'")) return false;
        } else if (accept_kw(p, "UNIQUE")) {
            st->new_unique |= bit;
        } else if (!accept_kw(p, "NULL")) break;
    }
    for (uint32_t j = 0; j < st->new_ncols; j++)
        if (strcasecmp(st->new_cols[j].name, column->name) == 0) return fail(p, "duplicate column name");
    st->has_defaults |= !default_value->is_null;
    st->new_ncols++;
    return true;
}

static bool parse_create(P* p, Statement* st) {
    st->type = ST_CREATE;
    if (!expect_kw(p, "TABLE")) return false;
    if (is_kw(p, "IF") && p->tl->tokens[p->tl->pos + 1].type != TK_LPAREN) {
        next(p);
        if (!expect_kw(p, "NOT") || !expect_kw(p, "EXISTS")) return false;
        st->if_not_exists = true;
    }
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (accept_kw(p, "AS")) return parse_subquery(p, &st->create_query, false);
    if (!expect(p, TK_LPAREN, "'('")) return false;
    do { if (!parse_column(p, st)) return false; } while (accept(p, TK_COMMA));
    return expect(p, TK_RPAREN, "')'");
}

static bool parse_drop(P* p, Statement* st) {
    st->type = ST_DROP;
    if (!expect_kw(p, "TABLE")) return false;
    if (is_kw(p, "IF") && p->tl->tokens[p->tl->pos + 1].type == TK_IDENT) {
        next(p);
        if (!expect_kw(p, "EXISTS")) return false;
        st->if_exists = true;
    }
    return parse_ident(p, st->table, sizeof st->table, "table name");
}

static bool parse_alter(P* p, Statement* st) {
    if (!expect_kw(p, "TABLE") || !parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (accept_kw(p, "ADD")) {
        st->type = ST_ALTER_ADD;
        accept_kw(p, "COLUMN");
        if (!parse_column(p, st)) return false;
        return !st->new_unique || fail(p, "cannot add a UNIQUE column");
    }
    st->type = ST_ALTER_RENAME;
    if (!expect_kw(p, "RENAME")) return false;
    if (accept_kw(p, "TO")) return parse_ident(p, st->rename_to, sizeof st->rename_to, "new table name");
    accept_kw(p, "COLUMN");
    return parse_ident(p, st->rename_column, sizeof st->rename_column, "column name") &&
           expect_kw(p, "TO") && parse_ident(p, st->rename_to, MAX_COL_NAME_LEN, "new column name");
}

static bool parse_insert(P* p, Statement* st) {
    st->type = ST_INSERT;
    if (!expect_kw(p, "INTO")) return false;
    if (!parse_ident(p, st->table, sizeof st->table, "table name")) return false;
    if (accept_kw(p, "DEFAULT")) {
        st->default_values = true;
        st->ninsert = 1;
        return expect_kw(p, "VALUES");
    }
    if (accept(p, TK_LPAREN)) {
        do {
            if (st->ninsert_columns == MAX_COLUMNS) return fail(p, "too many INSERT columns");
            char* name = st->insert_columns[st->ninsert_columns++];
            if (!parse_ident(p, name, MAX_COL_NAME_LEN, "column name")) return false;
        } while (accept(p, TK_COMMA));
        if (!expect(p, TK_RPAREN, "')'")) return false;
    }
    if (starts_select(p)) return parse_subquery(p, &st->insert_query, false);
    if (!expect_kw(p, "VALUES")) return false;
    do {
        if (st->ninsert == MAX_INSERT_ROWS) return fail(p, "too many INSERT rows");
        if (!expect(p, TK_LPAREN, "'('")) return false;
        InsertRow* row = &st->insert_rows[st->ninsert++];
        do {
            if (row->size == MAX_COLUMNS) return fail(p, "too many values");
            if (!parse_value(p, &row->values[row->size++])) return false;
        } while (accept(p, TK_COMMA));
        if (!expect(p, TK_RPAREN, "')'")) return false;
    } while (accept(p, TK_COMMA));
    return true;
}

static bool parse_table_alias(P* p, char* alias) {
    if (accept_kw(p, "AS")) return parse_ident(p, alias, MAX_NAME_LEN, "table alias");
    if (peek(p)->type == TK_QUOTED_IDENT ||
        (peek(p)->type == TK_IDENT && !is_kw(p, "JOIN") && !is_kw(p, "INNER") &&
         !is_kw(p, "LEFT") && !is_kw(p, "RIGHT") && !is_kw(p, "FULL") && !is_kw(p, "CROSS") &&
         !is_kw(p, "ON") && !is_kw(p, "WHERE") &&
         !is_kw(p, "GROUP") && !is_kw(p, "HAVING") && !is_kw(p, "ORDER") && !is_kw(p, "LIMIT") &&
         !is_kw(p, "UNION") && !is_kw(p, "INTERSECT") && !is_kw(p, "EXCEPT")))
        return parse_ident(p, alias, MAX_NAME_LEN, "table alias");
    return true;
}

static bool parse_source(P* p, char* name, char* alias, Statement** subquery) {
    if (accept(p, TK_LPAREN)) {
        if (!parse_subquery(p, subquery, true)) return false;
    } else if (!parse_ident(p, name, MAX_NAME_LEN, "table name")) return false;
    return parse_table_alias(p, alias);
}

static bool parse_select_core(P* p, Statement* st) {
    st->type = ST_SELECT;
    st->select_distinct = accept_kw(p, "DISTINCT");
    if (!st->select_distinct) accept_kw(p, "ALL");
    if (accept(p, TK_STAR)) {
        st->select_star = true;
    } else {
        do {
            if (st->nselect >= MAX_RESULT_COLUMNS) return fail(p, "too many selected columns");
            SelectItem* item = &st->select_items[st->nselect++];
            if (!parse_query_expr(p, &item->expr)) return false;
            if (accept_kw(p, "AS") && !parse_ident(p, item->alias, sizeof item->alias, "result alias")) return false;
        } while (accept(p, TK_COMMA));
    }
    if (accept_kw(p, "FROM") && !parse_source(p, st->table, st->table_alias, &st->from_query)) return false;
    bool comma_join = accept(p, TK_COMMA);
    if (comma_join || is_kw(p, "INNER") || is_kw(p, "CROSS") || is_kw(p, "LEFT") ||
        is_kw(p, "RIGHT") || is_kw(p, "FULL") || is_kw(p, "JOIN")) {
        if (!comma_join) {
            bool full = accept_kw(p, "FULL");
            st->left_join = full || accept_kw(p, "LEFT");
            st->right_join = full || accept_kw(p, "RIGHT");
            if (st->left_join || st->right_join) accept_kw(p, "OUTER");
            else if (!accept_kw(p, "INNER")) accept_kw(p, "CROSS");
            if (!expect_kw(p, "JOIN")) return false;
        }
        st->has_join = true;
        if (!st->table[0] && !st->from_query) return fail(p, "JOIN requires FROM");
        if (!parse_source(p, st->join_table, st->join_alias, &st->join_query)) return false;
        if (accept_kw(p, "ON") && !parse_or(p, &st->on, false, &st->on.root)) return false;
    }
    if (!parse_where(p, st)) return false;
    if (accept_kw(p, "GROUP") && !parse_terms(p, st->group, &st->ngroup, false)) return false;
    if (accept_kw(p, "HAVING") && !parse_or(p, &st->having, true, &st->having.root)) return false;
    return true;
}

static bool parse_select(P* p, Statement* st) {
    if (!parse_select_core(p, st)) return false;
    Statement* tail = st;
    for (;;) {
        SetOp op;
        if (accept_kw(p, "UNION")) op = accept_kw(p, "ALL") ? SET_UNION_ALL : SET_UNION;
        else if (accept_kw(p, "INTERSECT")) op = SET_INTERSECT;
        else if (accept_kw(p, "EXCEPT")) op = SET_EXCEPT;
        else break;
        if (!expect_kw(p, "SELECT")) return false;
        tail->next_select = new_query(p);
        if (!tail->next_select) return fail(p, "not enough memory to parse compound SELECT");
        tail = tail->next_select;
        tail->set_op = op;
        if (!parse_select_core(p, tail)) return false;
    }
    if (accept_kw(p, "ORDER") && !parse_terms(p, st->order, &st->norder, true)) return false;
    return parse_limit(p, st);
}

static bool parse_common_tables(P* p, Statement* st) {
    if (accept_kw(p, "WITH")) {
        if (accept_kw(p, "RECURSIVE")) return fail(p, "recursive common table expressions are not supported");
        do {
            if (st->nctes == MAX_CTES) return fail(p, "too many common table expressions");
            CommonTable* cte = &st->ctes[st->nctes];
            if (!parse_ident(p, cte->name, sizeof cte->name, "common table name")) return false;
            for (uint32_t i = 0; i < st->nctes; i++)
                if (!strcasecmp(st->ctes[i].name, cte->name)) return fail(p, "duplicate common table name");
            st->nctes++;
            if (accept(p, TK_LPAREN)) {
                do {
                    if (cte->ncolumns == MAX_RESULT_COLUMNS) return fail(p, "too many common table columns");
                    char* name = cte->columns[cte->ncolumns++];
                    if (!parse_ident(p, name, MAX_NAME_LEN, "column name")) return false;
                } while (accept(p, TK_COMMA));
                if (!expect(p, TK_RPAREN, "')'")) return false;
            }
            if (!expect_kw(p, "AS") || !expect(p, TK_LPAREN, "'('") ||
                !parse_subquery(p, &cte->query, true)) return false;
        } while (accept(p, TK_COMMA));
    }
    return true;
}

static bool parse_select_entry(P* p, Statement* st) {
    return parse_common_tables(p, st) && expect_kw(p, "SELECT") && parse_select(p, st);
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
    P p = { .tl = tl, .err = err, .errlen = errlen, .owner = st };
    memset(st, 0, sizeof *st);
    tl->pos = 0;
    bool ok;
    if (is_kw(&p, "WITH")) {
        if (!parse_common_tables(&p, st)) return false;
        if      (accept_kw(&p, "SELECT")) ok = parse_select(&p, st);
        else if (accept_kw(&p, "INSERT")) ok = parse_insert(&p, st);
        else if (accept_kw(&p, "UPDATE")) ok = parse_update(&p, st);
        else if (accept_kw(&p, "DELETE")) ok = parse_delete(&p, st);
        else ok = fail(&p, "WITH must precede SELECT, INSERT, UPDATE, or DELETE");
    }
    else if (accept_kw(&p, "CREATE"))   ok = parse_create(&p, st);
    else if (accept_kw(&p, "DROP"))     ok = parse_drop(&p, st);
    else if (accept_kw(&p, "ALTER"))    ok = parse_alter(&p, st);
    else if (accept_kw(&p, "INSERT"))   ok = parse_insert(&p, st);
    else if (starts_select(&p))         ok = parse_select_entry(&p, st);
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

void free_statement_queries(Statement* st) {
    while (st->allocations) {
        Statement* child = st->allocations;
        st->allocations = child->allocations;
        free(child);
    }
}
