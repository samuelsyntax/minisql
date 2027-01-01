#ifndef MINISQL_SQL_H
#define MINISQL_SQL_H

#include <stddef.h>
#include "common.h"

/* ================= Lexer ================= */
typedef enum {
    TK_EOF, TK_IDENT, TK_INT, TK_STRING,
    TK_LPAREN, TK_RPAREN, TK_COMMA, TK_SEMI, TK_STAR, TK_DOT,
    TK_EQ, TK_NE, TK_LT, TK_GT, TK_LE, TK_GE, TK_ERROR
} TokenType;

typedef struct {
    TokenType type;
    char      text[MAX_TEXT_LEN + 1];   /* identifier / string contents */
    int64_t   ival;
} Token;

#define MAX_TOKENS 256
typedef struct {
    Token tokens[MAX_TOKENS];
    int   count;
    int   pos;
} TokenList;

bool lex(const char* sql, TokenList* out, char* err, size_t errlen);

/* ================= AST / statements ================= */
typedef struct { bool is_int; int64_t i; char s[MAX_TEXT_LEN + 1]; } Value;

typedef struct {
    bool has_table;
    char table[MAX_NAME_LEN];
    char col[MAX_COL_NAME_LEN];
} ColRef;

typedef enum { OP_EQ, OP_NE, OP_LT, OP_GT, OP_LE, OP_GE } CmpOp;
typedef struct { ColRef left; CmpOp op; Value rhs; } Condition;

#define MAX_CONDS 8

typedef enum {
    ST_CREATE, ST_INSERT, ST_SELECT, ST_UPDATE, ST_DELETE,
    ST_BEGIN, ST_COMMIT, ST_ROLLBACK
} StmtType;

typedef struct {
    StmtType type;
    char     table[MAX_NAME_LEN];

    /* CREATE TABLE */
    ColumnDef  new_cols[MAX_COLUMNS];
    uint32_t   new_ncols;

    /* INSERT */
    Value      values[MAX_COLUMNS];
    uint32_t   nvalues;

    /* SELECT */
    bool       select_star;
    bool       select_count;          /* SELECT COUNT(*) */
    ColRef     select_cols[MAX_COLUMNS * 2];
    uint32_t   nselect;
    bool       has_join;
    char       join_table[MAX_NAME_LEN];
    ColRef     on_left, on_right;

    /* UPDATE */
    char       set_cols[MAX_COLUMNS][MAX_COL_NAME_LEN];
    Value      set_vals[MAX_COLUMNS];
    uint32_t   nsets;

    /* WHERE (conditions joined by AND) */
    Condition  conds[MAX_CONDS];
    uint32_t   nconds;
} Statement;

bool parse_statement(TokenList* tl, Statement* st, char* err, size_t errlen);

#endif
