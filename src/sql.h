#ifndef MINISQL_SQL_H
#define MINISQL_SQL_H

#include <stddef.h>
#include "common.h"

/* ================= Lexer ================= */
typedef enum {
    TK_EOF, TK_IDENT, TK_QUOTED_IDENT, TK_INT, TK_REAL, TK_STRING,
    TK_LPAREN, TK_RPAREN, TK_COMMA, TK_SEMI, TK_STAR, TK_DOT,
    TK_EQ, TK_NE, TK_LT, TK_GT, TK_LE, TK_GE, TK_ERROR
} TokenType;

typedef struct {
    TokenType type;
    char      text[MAX_TEXT_LEN + 1];   /* identifier / string contents */
    int64_t   ival;
    double    rval;
} Token;

#define MAX_TOKENS 256
typedef struct {
    Token tokens[MAX_TOKENS];
    int   count;
    int   pos;
} TokenList;

bool lex(const char* sql, TokenList* out, char* err, size_t errlen);

/* ================= AST / statements ================= */
typedef struct { bool is_int, is_null, is_real; int64_t i; double r; char s[MAX_TEXT_LEN + 1]; } Value;
typedef struct Statement Statement;

typedef struct {
    bool has_table;
    char table[MAX_NAME_LEN];
    char col[MAX_NAME_LEN];
} ColRef;

#define MAX_CONDS 32
#define MAX_FILTER_NODES (MAX_CONDS * 2 - 1)
#define MAX_RESULT_COLUMNS (MAX_COLUMNS * 2)
#define MAX_CTES 8

typedef enum { AGG_NONE, AGG_COUNT, AGG_SUM, AGG_AVG, AGG_MIN, AGG_MAX, AGG_TOTAL } Aggregate;

typedef struct {
    ColRef column;
    Aggregate aggregate;
    bool star;
    bool distinct;
    bool has_literal;
    bool exists;
    Value literal;
    Statement* scalar;
} QueryExpr;

typedef enum {
    OP_EQ, OP_NE, OP_LT, OP_GT, OP_LE, OP_GE, OP_IS_NULL, OP_NOT_NULL, OP_LIKE, OP_IN_QUERY, OP_EXISTS
} CmpOp;
typedef struct {
    QueryExpr left;
    CmpOp op;
    Value rhs;
    Statement* subquery;
    bool has_right_expr;
    QueryExpr right_expr;
} Condition;
typedef enum { FILTER_CMP, FILTER_AND, FILTER_OR } FilterOp;
typedef struct { FilterOp op; int left, right; bool negate; } FilterNode;

typedef struct {
    Condition conditions[MAX_CONDS];
    uint32_t nconditions;
    FilterNode nodes[MAX_FILTER_NODES];
    int nnodes, root;
} Filter;

typedef struct {
    QueryExpr expr;
    char alias[MAX_NAME_LEN];
} SelectItem;

typedef enum { NULLS_DEFAULT, NULLS_FIRST, NULLS_LAST } NullOrder;

typedef struct {
    QueryExpr expr;
    int64_t position;                   /* 1-based SELECT result position */
    bool descending;
    NullOrder nulls;
} OrderTerm;

typedef enum {
    ST_CREATE, ST_DROP, ST_ALTER_RENAME, ST_ALTER_ADD, ST_INSERT, ST_SELECT, ST_UPDATE, ST_DELETE,
    ST_BEGIN, ST_COMMIT, ST_ROLLBACK
} StmtType;

typedef enum { SET_NONE, SET_UNION, SET_UNION_ALL, SET_INTERSECT, SET_EXCEPT } SetOp;

typedef struct {
    char name[MAX_NAME_LEN];
    char columns[MAX_RESULT_COLUMNS][MAX_NAME_LEN];
    uint32_t ncolumns;
    Statement* query;
} CommonTable;

#define MAX_INSERT_ROWS ((MAX_TOKENS - 1) / 4)
typedef struct {
    Value values[MAX_COLUMNS];
    uint32_t size;
} InsertRow;

struct Statement {
    StmtType type;
    char     table[MAX_NAME_LEN];
    Statement* allocations;

    /* CREATE TABLE */
    ColumnDef  new_cols[MAX_COLUMNS];
    uint32_t   new_ncols;
    uint8_t    new_not_null;
    uint8_t    new_unique;
    Value      new_defaults[MAX_COLUMNS];
    bool       has_defaults;
    bool       if_not_exists;
    bool       if_exists;
    Statement* create_query;

    /* ALTER TABLE RENAME */
    char       rename_column[MAX_COL_NAME_LEN];
    char       rename_to[MAX_NAME_LEN];

    /* INSERT */
    char       insert_columns[MAX_COLUMNS][MAX_COL_NAME_LEN];
    uint32_t   ninsert_columns;
    InsertRow  insert_rows[MAX_INSERT_ROWS];
    uint32_t   ninsert;
    bool       default_values;
    Statement* insert_query;

    /* SELECT */
    bool       select_star;
    bool       select_distinct;
    SelectItem select_items[MAX_RESULT_COLUMNS];
    uint32_t   nselect;
    bool       has_join;
    bool       left_join;
    bool       right_join;
    Statement* from_query;
    Statement* join_query;
    char       table_alias[MAX_NAME_LEN];
    char       join_table[MAX_NAME_LEN];
    char       join_alias[MAX_NAME_LEN];
    Filter     on;
    OrderTerm  group[MAX_RESULT_COLUMNS];
    uint32_t   ngroup;
    Filter     having;
    OrderTerm  order[MAX_RESULT_COLUMNS];
    uint32_t   norder;
    bool       has_limit;
    int64_t    limit;
    uint64_t   offset;
    Statement* next_select;
    SetOp      set_op;
    CommonTable ctes[MAX_CTES];
    uint32_t   nctes;

    /* UPDATE */
    char       set_cols[MAX_COLUMNS][MAX_COL_NAME_LEN];
    Value      set_vals[MAX_COLUMNS];
    uint32_t   nsets;

    Filter     where;
};

bool parse_statement(TokenList* tl, Statement* st, char* err, size_t errlen);
void free_statement_queries(Statement* st);
const char* aggregate_name(Aggregate aggregate);

#endif
