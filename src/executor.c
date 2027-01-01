/*
 * executor.c - runs parsed statements against the storage engine.
 *
 *  - SELECT does a full B+Tree leaf scan (nested-loop for JOIN).
 *  - UPDATE rewrites row bytes in place; DELETE collects row ids first, then
 *    removes them (so the scan is never invalidated by node changes).
 *  - Outside a transaction every mutating statement is flushed to disk
 *    immediately ("autocommit"); inside BEGIN..COMMIT it stays in memory.
 */
#include "executor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------- column resolution ---------- */
typedef struct { int t; int c; } Resolved;     /* t = which table (0/1), c = column index */

typedef enum { CELL_NULL, CELL_INT, CELL_REAL, CELL_TEXT } CellType;
typedef struct {
    CellType type;
    union {
        int64_t integer;
        double real;
        struct { const char* data; size_t size; } text;
    };
} Cell;

#define RESULT_NAME_CAPACITY (MAX_TEXT_LEN + MAX_NAME_LEN + 20)
typedef struct {
    int ncols;
    char names[MAX_RESULT_COLUMNS][RESULT_NAME_CAPACITY];
    CellType types[MAX_RESULT_COLUMNS];
    Cell* cells;
    size_t nrows, capacity;
    uint64_t row_limit;                /* zero means the caller wants the full result */
} QueryResult;

typedef struct {
    const char* name;
    TableCatalogEntry* table;
    const QueryResult* result;
} QuerySource;

typedef struct CommonScope {
    const struct CommonScope* parent;
    const CommonTable* definitions;
    QueryResult* results;
    uint32_t count;
    const QuerySource* outer_sources;
    const char* const* outer_rows;
    int nouter;
    bool* row_probe;
} CommonScope;

static bool run_select(Database* db, const Statement* st, QueryResult* output);
static bool run_select_scoped(Database* db, const Statement* st, QueryResult* output, const CommonScope* scope);

static bool collect_row(QueryResult* result, const Cell* cells) {
    if (result->nrows == result->capacity) {
        if (result->capacity > SIZE_MAX / sizeof(Cell) / (size_t)result->ncols / 2) return false;
        size_t capacity = result->capacity ? result->capacity * 2 : 32;
        Cell* grown = realloc(result->cells, capacity * (size_t)result->ncols * sizeof *grown);
        if (!grown) return false;
        result->cells = grown;
        result->capacity = capacity;
    }
    memcpy(result->cells + result->nrows * (size_t)result->ncols, cells, (size_t)result->ncols * sizeof *cells);
    result->nrows++;
    return true;
}

static int source_ncols(const QuerySource* source) {
    return source->table ? (int)source->table->num_columns : source->result ? source->result->ncols : 0;
}

static const char* source_column_name(const QuerySource* source, int index) {
    return source->table ? source->table->columns[index].name : source->result->names[index];
}

typedef enum { COLUMN_MISSING, COLUMN_FOUND, COLUMN_AMBIGUOUS } ColumnMatch;

static ColumnMatch find_column(const ColRef* r, const QuerySource* sources, int ntabs, Resolved* out) {
    bool found = false;
    for (int t = 0; t < ntabs; t++) {
        const QuerySource* source = &sources[t];
        if (r->has_table && strcasecmp(r->table, source->name) != 0) continue;
        int ncols = source_ncols(source);
        for (int c = 0; c < ncols; c++) {
            if (strcasecmp(r->col, source_column_name(source, c)) != 0) continue;
            if (found) return COLUMN_AMBIGUOUS;
            *out = (Resolved){ t, c };
            found = true;
        }
    }
    return found ? COLUMN_FOUND : COLUMN_MISSING;
}

static bool shadows_qualifier(const ColRef* col, const QuerySource* sources, int count) {
    if (col->has_table)
        for (int t = 0; t < count; t++) if (!strcasecmp(col->table, sources[t].name)) return true;
    return false;
}

static int64_t get_int(const TableCatalogEntry* e, const char* row, int c) {
    int64_t v; memcpy(&v, row + e->columns[c].offset, sizeof v); return v;
}

static void write_column_payload(const ColumnDef* col, char* bytes, const Value* value) {
    if (value->is_null) memset(bytes, 0, col->size);
    else if (col->type == COL_INT) memcpy(bytes, &value->i, sizeof value->i);
    else if (col->type == COL_REAL) {
        double real = value->is_int ? (double)value->i : value->r;
        memcpy(bytes, &real, sizeof real);
    }
    else { memset(bytes, 0, col->size); memcpy(bytes, value->s, strlen(value->s)); }
}

static void put_value(const TableCatalogEntry* e, char* row, int c, const Value* v) {
    const ColumnDef* col = &e->columns[c];
    if (table_has_null_bitmap(e)) {
        uint8_t* bitmap = (uint8_t*)row + e->row_size - 1;
        uint8_t bit = (uint8_t)(1u << c);
        if (v->is_null) *bitmap |= bit;
        else *bitmap &= (uint8_t)~bit;
    }
    write_column_payload(col, row + col->offset, v);
}

static bool check_column_type(const ColumnDef* col, const Value* v, char* err, size_t el) {
    if (col->type == COL_INT && !v->is_int) { snprintf(err, el, "column '%s' expects an INT value", col->name); return false; }
    if (col->type == COL_REAL && !v->is_int && !v->is_real) {
        snprintf(err, el, "column '%s' expects a numeric value", col->name); return false;
    }
    if (col->type == COL_TEXT && (v->is_int || v->is_real)) {
        snprintf(err, el, "column '%s' expects a 'text' value", col->name); return false;
    }
    if (col->type == COL_TEXT && strlen(v->s) > col->size) {
        snprintf(err, el, "value too long for column '%s' (max %u characters)", col->name, col->size); return false;
    }
    return true;
}

static bool check_value(const TableCatalogEntry* e, int c, const Value* v, char* err, size_t el) {
    const ColumnDef* col = &e->columns[c];
    if (!v->is_null) return check_column_type(col, v, err, el);
    if (!(e->not_null & (1u << c))) return true;
    snprintf(err, el, "NOT NULL constraint failed: %s.%s", e->name, col->name);
    return false;
}

static Cell table_cell(const TableCatalogEntry* table, const char* row, int c) {
    if (table_column_is_null(table, row, (uint32_t)c)) return (Cell){0};
    const ColumnDef* column = &table->columns[c];
    if (column->type == COL_INT)
        return (Cell){ .type = CELL_INT, .integer = get_int(table, row, c) };
    if (column->type == COL_REAL) {
        double real;
        memcpy(&real, row + column->offset, sizeof real);
        return (Cell){ .type = CELL_REAL, .real = real };
    }
    const char* data = row + column->offset;
    const char* end = memchr(data, '\0', column->size);
    return (Cell){ .type = CELL_TEXT, .text = { data, end ? (size_t)(end - data) : column->size } };
}

static Cell read_cell(const QuerySource* sources, const char* const* rows, Resolved r) {
    if (!rows[r.t]) return (Cell){0};
    if (sources[r.t].table) return table_cell(sources[r.t].table, rows[r.t], r.c);
    return ((const Cell*)rows[r.t])[r.c];
}

static bool bind_column(const ColRef* name, const QuerySource* sources, int ntabs, const CommonScope* scope,
                        Resolved* column, bool* constant, Cell* value, char* err, size_t errlen) {
    ColumnMatch match = find_column(name, sources, ntabs, column);
    if (match == COLUMN_FOUND) return true;
    if (match == COLUMN_MISSING && !shadows_qualifier(name, sources, ntabs)) {
        for (const CommonScope* outer = scope; outer; outer = outer->parent) {
            match = find_column(name, outer->outer_sources, outer->nouter, column);
            if (match == COLUMN_FOUND) {
                *constant = true;
                if (outer->row_probe) *outer->row_probe = true;
                *value = outer->outer_rows ? read_cell(outer->outer_sources, outer->outer_rows, *column) : (Cell){0};
                return true;
            }
            if (match == COLUMN_AMBIGUOUS ||
                shadows_qualifier(name, outer->outer_sources, outer->nouter)) break;
        }
    }
    if (match == COLUMN_AMBIGUOUS) snprintf(err, errlen, "ambiguous column: %s", name->col);
    else if (name->has_table) snprintf(err, errlen, "no such column: %s.%s", name->table, name->col);
    else snprintf(err, errlen, "no such column: %s", name->col);
    return false;
}

static Cell literal_cell(const Value* value) {
    Cell cell = {0};
    if (value->is_null) return cell;
    if (value->is_int) {
        cell.type = CELL_INT;
        cell.integer = value->i;
    } else if (value->is_real) {
        cell.type = CELL_REAL;
        cell.real = value->r;
    } else {
        cell.type = CELL_TEXT;
        cell.text.data = value->s;
        cell.text.size = strlen(value->s);
    }
    return cell;
}

static int compare_values(Cell a, Cell b) {
    if ((a.type == CELL_INT && b.type == CELL_REAL) || (a.type == CELL_REAL && b.type == CELL_INT)) {
        long double left = a.type == CELL_INT ? (long double)a.integer : a.real;
        long double right = b.type == CELL_INT ? (long double)b.integer : b.real;
        return (left > right) - (left < right);
    }
    if (a.type != b.type) return (a.type > b.type) - (a.type < b.type);
    if (a.type == CELL_INT) return (a.integer > b.integer) - (a.integer < b.integer);
    if (a.type == CELL_REAL) return (a.real > b.real) - (a.real < b.real);
    if (a.type == CELL_TEXT) {
        size_t size = a.text.size < b.text.size ? a.text.size : b.text.size;
        int cmp = memcmp(a.text.data, b.text.data, size);
        return cmp ? cmp : (a.text.size > b.text.size) - (a.text.size < b.text.size);
    }
    return 0;
}

static int compare_single_cells(const void* left, const void* right) {
    return compare_values(*(const Cell*)left, *(const Cell*)right);
}

static void print_value(Cell value) {
    switch (value.type) {
        case CELL_NULL: printf("NULL"); break;
        case CELL_INT: printf("%lld", (long long)value.integer); break;
        case CELL_REAL: {
            char text[48];
            snprintf(text, sizeof text, "%.15g", value.real);
            printf("%s%s", text, strpbrk(text, ".eE") ? "" : ".0");
            break;
        }
        case CELL_TEXT: printf("%.*s", (int)value.text.size, value.text.data); break;
    }
}

/* ---------- WHERE evaluation ---------- */
typedef struct {
    Resolved columns[MAX_CONDS];
    Resolved right_columns[MAX_CONDS];
    bool constants[MAX_CONDS];
    Cell values[MAX_CONDS];
    bool right_constants[MAX_CONDS];
    Cell right_values[MAX_CONDS];
    QueryResult* subqueries[MAX_CONDS];
    bool correlated[MAX_CONDS];
    Database* db;
    const CommonScope* scope;
    int nsource;
    bool failed;
} ResolvedConds;

static void free_conditions(ResolvedConds* conditions, uint32_t nconditions) {
    for (uint32_t i = 0; i < nconditions; i++) {
        QueryResult* result = conditions->subqueries[i];
        if (result) { free(result->cells); free(result); }
    }
}

static bool scalar_result(Database* db, const CommonScope* scope, const Statement* select,
                          bool exists, Cell* out, char* err, size_t errlen) {
    QueryResult result = { .row_limit = 1 };
    bool ok = run_select_scoped(db, select, &result, scope);
    if (ok && !exists && result.ncols != 1) {
        snprintf(err, errlen, "scalar subquery must return one column");
        ok = false;
    }
    if (ok) {
        if (exists) *out = (Cell){ .type = CELL_INT, .integer = result.nrows != 0 };
        else *out = result.nrows ? result.cells[0] : (Cell){0};
    }
    free(result.cells);
    return ok;
}

static bool resolve_condition_query(Database* db, const CommonScope* scope, const QuerySource* sources, int nsource,
                                    const Condition* condition, QueryResult** out, bool* correlated,
                                    char* err, size_t errlen) {
    if (!condition->subquery) return true;
    *out = calloc(1, sizeof **out);
    if (!*out) {
        snprintf(err, errlen, "not enough memory for subquery");
        return false;
    }
    if (condition->op != OP_IN_QUERY) (*out)->row_limit = 1;
    CommonScope probe = { .parent = scope, .outer_sources = sources, .nouter = nsource, .row_probe = correlated };
    if (!run_select_scoped(db, condition->subquery, *out, &probe)) return false;
    if (condition->op != OP_EXISTS && (*out)->ncols != 1) {
        snprintf(err, errlen, "subquery comparison requires one column");
        return false;
    }
    if (condition->op == OP_IN_QUERY && (*out)->nrows > 1)
        qsort((*out)->cells, (*out)->nrows, sizeof(Cell), compare_single_cells);
    return true;
}

static bool resolve_conds(Database* db, const CommonScope* scope, const Filter* filter,
                          const QuerySource* sources, int ntabs,
                          ResolvedConds* rc, char* err, size_t el) {
    rc->db = db;
    rc->scope = scope;
    rc->nsource = ntabs;
    for (uint32_t i = 0; i < filter->nconditions; i++) {
        const Condition* condition = &filter->conditions[i];
        if (!resolve_condition_query(db, scope, sources, ntabs, condition, &rc->subqueries[i],
                                     &rc->correlated[i], err, el)) return false;
        if (condition->op == OP_EXISTS) continue;
        if (condition->has_right_expr &&
            !bind_column(&condition->right_expr.column, sources, ntabs, scope, &rc->right_columns[i],
                         &rc->right_constants[i], &rc->right_values[i], err, el)) return false;
        const QueryExpr* expr = &condition->left;
        if (expr->has_literal || expr->scalar) {
            rc->constants[i] = true;
            if (expr->has_literal) rc->values[i] = literal_cell(&expr->literal);
            else if (!scalar_result(db, scope, expr->scalar, expr->exists, &rc->values[i], err, el)) return false;
            continue;
        }
        Resolved* column = &rc->columns[i];
        if (!bind_column(&expr->column, sources, ntabs, scope, column, &rc->constants[i], &rc->values[i], err, el))
            return false;
        if (rc->constants[i]) continue;
        const TableCatalogEntry* table = sources[column->t].table;
        if (condition->op == OP_IS_NULL || condition->op == OP_NOT_NULL ||
            condition->op == OP_LIKE || condition->rhs.is_null || condition->subquery ||
            condition->has_right_expr || !table) continue;
        if (!check_value(table, column->c, &condition->rhs, err, el)) {
            /* a literal longer than the column is legal in a comparison; only type matters */
            const ColumnDef* col = &table->columns[column->c];
            bool type_ok = (col->type != COL_TEXT) == (condition->rhs.is_int || condition->rhs.is_real);
            if (!type_ok) return false;
            if (el) err[0] = '\0';
        }
    }
    return true;
}

typedef enum { FALSE_VALUE, UNKNOWN_VALUE, TRUE_VALUE } Truth;

static Truth compare_truth(CmpOp op, int cmp) {
    bool match;
    switch (op) {
        case OP_EQ: match = cmp == 0; break;
        case OP_NE: match = cmp != 0; break;
        case OP_LT: match = cmp < 0; break;
        case OP_GT: match = cmp > 0; break;
        case OP_LE: match = cmp <= 0; break;
        case OP_GE: match = cmp >= 0; break;
        default:    match = false; break;
    }
    return match ? TRUE_VALUE : FALSE_VALUE;
}

static const char* next_character(const char* text, const char* end) {
    if (text == end) return end;
    text++;
    while (text < end && ((unsigned char)*text & 0xC0) == 0x80) text++;
    return text;
}

static unsigned char ascii_lower(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool like_pattern(const char* text, size_t size, const char* pattern) {
    const char* end = text + size;
    const char* after_percent = NULL;
    const char* retry = NULL;
    while (text < end) {
        if (*pattern == '%') {
            after_percent = ++pattern;
            retry = text;
        } else if (*pattern == '_') {
            text = next_character(text, end);
            pattern++;
        } else if (*pattern && ascii_lower((unsigned char)*pattern) == ascii_lower((unsigned char)*text)) {
            text++;
            pattern++;
        } else if (after_percent) {
            retry = next_character(retry, end);
            text = retry;
            pattern = after_percent;
        } else return false;
    }
    while (*pattern == '%') pattern++;
    return !*pattern;
}

static Truth test_condition(const Condition* condition, Cell left, const Cell* right, const QueryResult* query) {
    if (condition->op == OP_EXISTS) return query->nrows ? TRUE_VALUE : FALSE_VALUE;
    if (condition->op == OP_IN_QUERY) {
        if (!query->nrows) return FALSE_VALUE;
        if (!left.type) return UNKNOWN_VALUE;
        if (bsearch(&left, query->cells, query->nrows, sizeof(Cell), compare_single_cells)) return TRUE_VALUE;
        return query->cells[0].type == CELL_NULL ? UNKNOWN_VALUE : FALSE_VALUE;
    }
    if (condition->op == OP_IS_NULL) return left.type ? FALSE_VALUE : TRUE_VALUE;
    if (condition->op == OP_NOT_NULL) return left.type ? TRUE_VALUE : FALSE_VALUE;
    if (!left.type) return UNKNOWN_VALUE;
    if (right) return right->type ? compare_truth(condition->op, compare_values(left, *right)) : UNKNOWN_VALUE;
    if (query) {
        if (!query->nrows || !query->cells[0].type) return UNKNOWN_VALUE;
        return compare_truth(condition->op, compare_values(left, query->cells[0]));
    }

    const Value* rhs = &condition->rhs;
    if (rhs->is_null) return UNKNOWN_VALUE;
    if (condition->op == OP_LIKE) {
        char number[48];
        if (left.type != CELL_TEXT) {
            if (left.type == CELL_INT) snprintf(number, sizeof number, "%lld", (long long)left.integer);
            else snprintf(number, sizeof number, "%.15g", left.real);
            left = (Cell){ .type = CELL_TEXT, .text = { number, strlen(number) } };
        }
        return like_pattern(left.text.data, left.text.size, rhs->s) ? TRUE_VALUE : FALSE_VALUE;
    }
    return compare_truth(condition->op, compare_values(left, literal_cell(rhs)));
}

static Truth compare_condition(const Condition* condition, uint32_t i, ResolvedConds* resolved,
                               const QuerySource* sources, const char* const* rows, Cell left, const Cell* right) {
    if (!resolved->correlated[i]) return test_condition(condition, left, right, resolved->subqueries[i]);
    CommonScope bindings = { .parent = resolved->scope, .outer_sources = sources, .outer_rows = rows,
                             .nouter = resolved->nsource };
    QueryResult result = { .row_limit = condition->op == OP_IN_QUERY ? 0 : 1 };
    Truth value = FALSE_VALUE;
    if (run_select_scoped(resolved->db, condition->subquery, &result, &bindings)) {
        if (condition->op == OP_IN_QUERY && result.nrows > 1)
            qsort(result.cells, result.nrows, sizeof(Cell), compare_single_cells);
        value = test_condition(condition, left, right, &result);
    } else resolved->failed = true;
    free(result.cells);
    return value;
}

static Truth eval_filter(const Filter* filter, const Truth* comparisons, int index) {
    FilterNode node = filter->nodes[index];
    Truth value;
    if (node.op == FILTER_CMP) value = comparisons[node.left];
    else {
        Truth left = eval_filter(filter, comparisons, node.left);
        Truth right = eval_filter(filter, comparisons, node.right);
        if (node.op == FILTER_AND) value = left < right ? left : right;
        else value = left > right ? left : right;
    }
    return node.negate ? (Truth)(TRUE_VALUE - value) : value;
}

static bool filter_matches(const Filter* filter, ResolvedConds* rc, const QuerySource* sources,
                           const char** rows) {
    if (!filter->nnodes) return true;
    Truth comparisons[MAX_CONDS];
    for (uint32_t i = 0; i < filter->nconditions; i++) {
        const Condition* condition = &filter->conditions[i];
        Cell left = {0};
        if (condition->op != OP_EXISTS)
            left = rc->constants[i] ? rc->values[i] : read_cell(sources, rows, rc->columns[i]);
        Cell right;
        if (condition->has_right_expr)
            right = rc->right_constants[i] ? rc->right_values[i] : read_cell(sources, rows, rc->right_columns[i]);
        comparisons[i] = compare_condition(condition, i, rc, sources, rows, left,
                                           condition->has_right_expr ? &right : NULL);
        if (rc->failed) return false;
    }
    return eval_filter(filter, comparisons, filter->root) == TRUE_VALUE;
}

/* ---------- printing ---------- */
static void print_row(const Cell* cells, int ncols) {
    for (int i = 0; i < ncols; i++) {
        if (i) printf(" | ");
        print_value(cells[i]);
    }
    printf("\n");
}

typedef struct { Resolved column; bool descending; int computed; NullOrder nulls; bool constant; } SortKey;

typedef struct {
    const QuerySource* sources;
    const SortKey* keys;
    uint32_t nkeys;
} ResultOrder;

typedef struct {
    const char* rows[2];
    const ResultOrder* order;
    size_t sequence;
    Cell* values;
} ResultRow;

typedef struct {
    ResultRow* rows;
    size_t size, capacity;
} ResultBuffer;

static bool append_result(ResultBuffer* buffer, const char** rows, const ResultOrder* order) {
    if (buffer->size == buffer->capacity) {
        if (buffer->capacity > SIZE_MAX / sizeof *buffer->rows / 2) return false;
        size_t capacity = buffer->capacity ? buffer->capacity * 2 : 64;
        ResultRow* grown = realloc(buffer->rows, capacity * sizeof *grown);
        if (!grown) return false;
        buffer->rows = grown;
        buffer->capacity = capacity;
    }
    // Read-only scans keep their row bytes in the page cache for the whole statement.
    buffer->rows[buffer->size] = (ResultRow){ { rows[0], rows[1] }, order, buffer->size, NULL };
    buffer->size++;
    return true;
}

static int compare_keys(const ResultRow* a, const ResultRow* b) {
    const ResultOrder* order = a->order;
    for (uint32_t i = 0; i < order->nkeys; i++) {
        SortKey key = order->keys[i];
        if (key.constant) continue;
        Resolved col = key.column;
        Cell left = key.computed ? a->values[key.computed - 1] : read_cell(order->sources, a->rows, col);
        Cell right = key.computed ? b->values[key.computed - 1] : read_cell(order->sources, b->rows, col);
        bool left_null = left.type == CELL_NULL, right_null = right.type == CELL_NULL;
        if (key.nulls && left_null != right_null) {
            bool left_first = left_null == (key.nulls == NULLS_FIRST);
            return left_first ? -1 : 1;
        }
        int cmp = compare_values(left, right);
        if (cmp) return key.descending ? (cmp < 0 ? 1 : -1) : cmp;
    }
    return 0;
}

static int compare_results(const void* left, const void* right) {
    const ResultRow* a = left;
    const ResultRow* b = right;
    int cmp = compare_keys(a, b);
    if (cmp) return cmp;
    return (a->sequence > b->sequence) - (a->sequence < b->sequence);
}

static void sort_results(ResultBuffer* buffer) {
    if (buffer->size > 1)
        qsort(buffer->rows, buffer->size, sizeof *buffer->rows, compare_results);
}

static void deduplicate_results(ResultBuffer* buffer, ResultOrder* order, const SortKey* keys, int ncols) {
    ResultOrder saved = *order;
    order->keys = keys;
    order->nkeys = (uint32_t)ncols;
    sort_results(buffer);

    size_t unique = 0;
    for (size_t i = 0; i < buffer->size; i++) {
        if (!unique || compare_keys(&buffer->rows[unique - 1], &buffer->rows[i]) != 0)
            buffer->rows[unique++] = buffer->rows[i];
        else free(buffer->rows[i].values);
    }
    buffer->size = unique;
    *order = saved;
}

static void free_results(ResultBuffer* buffer) {
    for (size_t i = 0; i < buffer->size; i++) free(buffer->rows[i].values);
    free(buffer->rows);
}

/* ---------- statements ---------- */
static void exec_create_as(Database* db, const Statement* st);

static void exec_create(Database* db, Statement* st) {
    char err[128];
    if (st->if_not_exists && db_find_table(db, st->table)) return;
    if (st->create_query) { exec_create_as(db, st); return; }
    for (uint32_t i = 0; i < st->new_ncols; i++) {
        if (!st->new_defaults[i].is_null &&
            !check_column_type(&st->new_cols[i], &st->new_defaults[i], err, sizeof err)) {
            printf("Error: invalid default: %s\n", err);
            return;
        }
    }
    TableCatalogEntry* table = db_create_table(db, st->table, st->new_cols, st->new_ncols,
                                              st->new_not_null, st->new_unique, st->has_defaults, err, sizeof err);
    if (!table) { printf("Error: %s\n", err); return; }
    if (table->defaults_page) {
        char* defaults = pager_get_page(db->pager, table->defaults_page);
        for (uint32_t i = 0; i < table->num_columns; i++)
            put_value(table, defaults, (int)i, &st->new_defaults[i]);
    }
    db_autocommit(db);
    printf("Table '%s' created.\n", st->table);
}

static void exec_drop(Database* db, const Statement* st) {
    TableCatalogEntry* table = db_find_table(db, st->table);
    if (!table) {
        if (!st->if_exists) printf("Error: no such table: %s\n", st->table);
        return;
    }
    db_drop_table(db, table);
    db_autocommit(db);
    printf("Table '%s' dropped.\n", st->table);
}

static void exec_rename(Database* db, const Statement* st) {
    TableCatalogEntry* table = db_find_table(db, st->table);
    if (!table) { printf("Error: no such table: %s\n", st->table); return; }
    if (!st->rename_column[0]) {
        TableCatalogEntry* existing = db_find_table(db, st->rename_to);
        if (existing && existing != table) { printf("Error: table already exists: %s\n", st->rename_to); return; }
        snprintf(table->name, sizeof table->name, "%s", st->rename_to);
        db_autocommit(db);
        printf("Table renamed to '%s'.\n", table->name);
        return;
    }
    int column = db_column_index(table, st->rename_column);
    if (column < 0) { printf("Error: no such column: %s\n", st->rename_column); return; }
    int existing = db_column_index(table, st->rename_to);
    if (existing >= 0 && existing != column) { printf("Error: duplicate column name: %s\n", st->rename_to); return; }
    char* name = table->columns[column].name;
    memcpy(name, st->rename_to, strlen(st->rename_to) + 1);
    db_autocommit(db);
    printf("Column renamed to '%s'.\n", name);
}

static bool finish_write(Database* db, bool implicit_transaction) {
    if (implicit_transaction) {
        char err[128];
        if (!db_commit(db, err, sizeof err)) { printf("Error: %s\n", err); return false; }
    } else db_autocommit(db);
    return true;
}

static void exec_add_column(Database* db, const Statement* st) {
    TableCatalogEntry* table = db_find_table(db, st->table);
    if (!table) { printf("Error: no such table: %s\n", st->table); return; }
    const ColumnDef* column = &st->new_cols[0];
    const Value* value = &st->new_defaults[0];
    char err[128], bytes[MAX_TEXT_LEN];
    const char* default_bytes = NULL;
    if (!value->is_null) {
        if (!check_column_type(column, value, err, sizeof err)) {
            printf("Error: invalid default: %s\n", err);
            return;
        }
        write_column_payload(column, bytes, value);
        default_bytes = bytes;
    }
    bool implicit_transaction;
    if (!db_add_column(db, table, *column, st->new_not_null != 0, default_bytes,
                       &implicit_transaction, err, sizeof err)) {
        printf("Error: %s\n", err);
        return;
    }
    if (finish_write(db, implicit_transaction))
        printf("Column '%s' added to '%s'.\n", column->name, table->name);
}

static int unique_conflict(TableCatalogEntry* table, uint8_t mask, const char* existing,
                           const Cell* values) {
    for (uint32_t col = 0; col < table->num_columns; col++) {
        if (!(mask & (1u << col)) || !values[col].type) continue;
        Cell other = table_cell(table, existing, (int)col);
        if (other.type && compare_values(values[col], other) == 0) return (int)col;
    }
    return -1;
}

static int insert_unique_conflict(Table* tree, TableCatalogEntry* table, uint8_t mask,
                                  const char* batch, uint32_t size) {
    if (!mask) return -1;
    for (uint32_t i = 0; i < size; i++) {
        const char* row = batch + i * table->row_size;
        Cell values[MAX_COLUMNS];
        for (uint32_t c = 0; c < table->num_columns; c++)
            values[c] = table_cell(table, row, (int)c);
        for (uint32_t j = 0; j < i; j++) {
            int conflict = unique_conflict(table, mask, batch + j * table->row_size, values);
            if (conflict >= 0) return conflict;
        }
        Cursor* cursor = table_start(tree);
        int conflict = -1;
        while (!cursor->end_of_table && conflict < 0) {
            conflict = unique_conflict(table, mask, cursor_value(cursor), values);
            cursor_advance(cursor);
        }
        free(cursor);
        if (conflict >= 0) return conflict;
    }
    return -1;
}

static void print_unique_error(const TableCatalogEntry* table, int col) {
    printf("Error: UNIQUE constraint failed: %s.%s\n", table->name, table->columns[col].name);
}

static bool insert_value(const Statement* st, const QueryResult* result, size_t row, uint32_t column,
                         const ColumnDef* definition, Value* value, char* err, size_t errlen) {
    if (!result) {
        *value = st->insert_rows[row].values[column];
        return true;
    }
    Cell cell = result->cells[row * (size_t)result->ncols + column];
    *value = (Value){0};
    switch (cell.type) {
        case CELL_NULL: value->is_null = true; return true;
        case CELL_INT: value->is_int = true; value->i = cell.integer; return true;
        case CELL_TEXT:
            if (cell.text.size > MAX_TEXT_LEN) break;
            memcpy(value->s, cell.text.data, cell.text.size);
            return true;
        case CELL_REAL:
            if (definition->type == COL_REAL) { value->is_real = true; value->r = cell.real; return true; }
            if (definition->type == COL_INT && cell.real >= -0x1p63 && cell.real < 0x1p63 &&
                (double)(int64_t)cell.real == cell.real) {
                value->is_int = true;
                value->i = (int64_t)cell.real;
                return true;
            }
            break;
    }
    snprintf(err, errlen, "query value cannot be stored in column '%s'", definition->name);
    return false;
}

static void insert_rows(Database* db, const Statement* st, TableCatalogEntry* e, const QueryResult* result) {
    char err[128];
    int columns[MAX_COLUMNS];
    bool used[MAX_COLUMNS] = {0};
    uint32_t ninputs = st->ninsert_columns ? st->ninsert_columns : e->num_columns;
    if (st->default_values) ninputs = 0;
    for (uint32_t i = 0; i < ninputs; i++) {
        int column = st->ninsert_columns ? db_column_index(e, st->insert_columns[i]) : (int)i;
        if (column < 0) { printf("Error: no such column: %s\n", st->insert_columns[i]); return; }
        if (used[column]) { printf("Error: duplicate INSERT column: %s\n", st->insert_columns[i]); return; }
        used[column] = true;
        columns[i] = column;
    }
    if (result && result->ncols != (int)ninputs) {
        printf("Error: INSERT into '%s' expects %u columns, query returned %d\n", e->name, ninputs, result->ncols);
        return;
    }

    size_t count = result ? result->nrows : st->ninsert;
    if (!count) { printf("0 rows inserted.\n"); return; }
    if (count > TABLE_MAX_PAGES * (PAGE_SIZE / (sizeof(int64_t) + e->row_size))) {
        printf("Error: INSERT result exceeds the database page limit\n");
        return;
    }
    if (e->next_rowid > (uint64_t)INT64_MAX - (count - 1)) {
        printf("Error: table has exhausted its row IDs\n");
        return;
    }

    bool uses_null = false;
    const char* defaults = e->defaults_page ? pager_get_page(db->pager, e->defaults_page) : NULL;
    const Value null_value = { .is_null = true };
    for (uint32_t i = 0; i < e->num_columns; i++) {
        if (used[i] || !table_column_is_null(e, defaults, i)) continue;
        uses_null = true;
        if (!check_value(e, (int)i, &null_value, err, sizeof err)) {
            printf("Error: %s\n", err);
            return;
        }
    }

    TableCatalogEntry layout = *e;
    if (!table_has_null_bitmap(e)) layout.row_size++;
    char* batch = malloc(layout.row_size * count);
    if (!batch) { printf("Error: not enough memory to prepare INSERT\n"); return; }
    for (size_t n = 0; n < count; n++) {
        if (!result && st->insert_rows[n].size != ninputs) {
            printf("Error: INSERT into '%s' expects %u values, got %u\n", e->name, ninputs, st->insert_rows[n].size);
            free(batch);
            return;
        }
        char* bytes = batch + n * layout.row_size;
        if (defaults) memcpy(bytes, defaults, layout.row_size);
        else {
            memset(bytes, 0, layout.row_size);
            bytes[layout.row_size - 1] = (char)((1u << layout.num_columns) - 1);
        }
        for (uint32_t i = 0; i < ninputs; i++) {
            int col = columns[i];
            Value value;
            if (!insert_value(st, result, n, i, &e->columns[col], &value, err, sizeof err) ||
                !check_value(e, col, &value, err, sizeof err)) {
                printf("Error: %s\n", err);
                free(batch);
                return;
            }
            uses_null |= value.is_null;
            put_value(&layout, bytes, col, &value);
        }
    }

    bool implicit_transaction = false;
    if (uses_null && !db_enable_null_storage(db, e, &implicit_transaction, err, sizeof err)) {
        free(batch);
        printf("Error: %s\n", err);
        return;
    }
    Table table;
    db_table_handle(db, e, &table);
    int conflict = insert_unique_conflict(&table, e, db_unique_columns(db, e), batch, (uint32_t)count);
    if (conflict >= 0) {
        print_unique_error(e, conflict);
        if (implicit_transaction && !db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
        free(batch);
        return;
    }
    for (size_t n = 0; n < count; n++) {
        if (!table_insert(&table, (int64_t)(e->next_rowid + n), batch + n * layout.row_size)) {
            if (implicit_transaction) {
                if (!db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
            } else while (n) { n--; table_delete(&table, (int64_t)(e->next_rowid + n)); }
            printf("Error: duplicate row id\n");
            free(batch);
            return;
        }
    }
    free(batch);
    e->next_rowid += count;
    if (finish_write(db, implicit_transaction))
        printf("%zu row%s inserted.\n", count, count == 1 ? "" : "s");
}

static void exec_insert(Database* db, const Statement* st, const CommonScope* scope) {
    TableCatalogEntry* table = db_find_table(db, st->table);
    if (!table) { printf("Error: no such table: %s\n", st->table); return; }
    if (!st->insert_query) insert_rows(db, st, table, NULL);
    else {
        QueryResult result = {0};
        if (run_select_scoped(db, st->insert_query, &result, scope)) insert_rows(db, st, table, &result);
        free(result.cells);
    }
}

#define MAX_QUERY_FIELDS (MAX_RESULT_COLUMNS * 2 + MAX_CONDS * 2)

typedef struct {
    Resolved column;
    Aggregate aggregate;
    bool star, distinct, constant;
    Cell value;
    const Statement* correlated_scalar;
    bool scalar_exists;
} QueryField;
typedef struct {
    Cell* entries;
    size_t size, capacity;
} DistinctSet;

typedef struct {
    Database* db;
    const CommonScope* scope;
    QuerySource sources[2];
    int ntabs;
    QueryField fields[MAX_QUERY_FIELDS];
    int nfields, nout;
    int representative;
    const Filter* having;
    int having_fields[MAX_CONDS];
    int having_right_fields[MAX_CONDS];
    ResolvedConds having_queries;
    char field_error[128];
} QueryPlan;

typedef struct {
    uint64_t count;
    int64_t integer;
    long double real;
    bool has_real;
    Cell extreme;
    const char* extreme_rows[2];
    DistinctSet distinct;
} Accumulator;

static bool resolve_expression(const QueryExpr* expr, const QueryPlan* plan, QueryField* field,
                               char* err, size_t errlen) {
    *field = (QueryField){ .aggregate = expr->aggregate, .star = expr->star, .distinct = expr->distinct };
    if (expr->star) return true;
    if (expr->has_literal || expr->scalar) {
        field->constant = true;
        if (expr->has_literal) field->value = literal_cell(&expr->literal);
        else {
            bool correlated = false;
            CommonScope probe = { .parent = plan->scope, .outer_sources = plan->sources, .nouter = plan->ntabs,
                                  .row_probe = &correlated };
            if (!scalar_result(plan->db, &probe, expr->scalar, expr->exists, &field->value, err, errlen)) return false;
            if (correlated) {
                field->correlated_scalar = expr->scalar;
                field->scalar_exists = expr->exists;
            }
        }
    } else if (!bind_column(&expr->column, plan->sources, plan->ntabs, plan->scope,
                            &field->column, &field->constant, &field->value, err, errlen)) return false;
    Resolved col = field->column;
    const TableCatalogEntry* table = field->constant ? NULL : plan->sources[col.t].table;
    if ((expr->aggregate == AGG_SUM || expr->aggregate == AGG_AVG || expr->aggregate == AGG_TOTAL) &&
        table && table->columns[col.c].type == COL_TEXT) {
        snprintf(err, errlen, "%s requires a numeric column", aggregate_name(expr->aggregate));
        return false;
    }
    return true;
}

static bool same_column(Resolved a, Resolved b) {
    return a.t == b.t && a.c == b.c;
}

static int alias_field(const Statement* st, const QueryExpr* expr) {
    if (expr->aggregate || expr->column.has_table || expr->has_literal || expr->scalar) return -1;
    for (uint32_t j = 0; j < st->nselect; j++)
        if (!strcasecmp(expr->column.col, st->select_items[j].alias)) return (int)j;
    return -1;
}

static bool projected_terms(const Statement* st, QueryPlan* plan, const OrderTerm* terms, uint32_t nterms,
                            bool grouping, SortKey* keys, char* err, size_t errlen) {
    for (uint32_t i = 0; i < nterms; i++) {
        const OrderTerm* term = &terms[i];
        int projection = -1;
        if (term->position) {
            if (term->position > plan->nout) {
                snprintf(err, errlen, "%s BY position is outside the result columns", grouping ? "GROUP" : "ORDER");
                return false;
            }
            projection = (int)term->position - 1;
        } else projection = alias_field(st, &term->expr);

        QueryField field;
        if (projection >= 0) field = plan->fields[projection];
        else if (!resolve_expression(&term->expr, plan, &field, err, errlen)) return false;
        if (grouping && (field.aggregate || field.correlated_scalar)) {
            snprintf(err, errlen, "GROUP BY cannot contain an aggregate or correlated subquery");
            return false;
        }
        if ((field.aggregate || field.correlated_scalar) && projection < 0) {
            projection = plan->nfields;
            plan->fields[plan->nfields++] = field;
        }
        bool computed = field.aggregate || field.correlated_scalar;
        keys[i] = (SortKey){ field.column, term->descending, computed ? projection + 1 : 0,
                             term->nulls, field.constant && !computed };
    }
    return true;
}

static uint64_t hash_cell(Cell value) {
    uint64_t hash;
    if (value.type == CELL_TEXT) {
        hash = UINT64_C(14695981039346656037);
        for (size_t i = 0; i < value.text.size; i++) {
            hash ^= (unsigned char)value.text.data[i];
            hash *= UINT64_C(1099511628211);
        }
    } else if (value.type == CELL_INT) hash = (uint64_t)value.integer;
    else if (value.real >= -0x1p63 && value.real < 0x1p63 &&
             (double)(int64_t)value.real == value.real) hash = (uint64_t)(int64_t)value.real;
    else memcpy(&hash, &value.real, sizeof hash);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    return hash ^ (hash >> 33);
}

static Cell* find_distinct_slot(Cell* entries, size_t capacity, Cell value) {
    size_t index = (size_t)hash_cell(value) & (capacity - 1);
    while (entries[index].type && compare_values(entries[index], value) != 0)
        index = (index + 1) & (capacity - 1);
    return &entries[index];
}

static bool add_distinct(DistinctSet* set, Cell value, bool* added) {
    if (set->size >= set->capacity / 2) {
        if (set->capacity > SIZE_MAX / sizeof *set->entries / 2) return false;
        size_t capacity = set->capacity ? set->capacity * 2 : 16;
        Cell* entries = calloc(capacity, sizeof *entries);
        if (!entries) return false;
        for (size_t i = 0; i < set->capacity; i++)
            if (set->entries[i].type) *find_distinct_slot(entries, capacity, set->entries[i]) = set->entries[i];
        free(set->entries);
        set->entries = entries;
        set->capacity = capacity;
    }
    Cell* entry = find_distinct_slot(set->entries, set->capacity, value);
    *added = !entry->type;
    if (*added) { *entry = value; set->size++; }
    return true;
}

static void free_accumulators(Accumulator* states, int size) {
    for (int i = 0; i < size; i++) free(states[i].distinct.entries);
}

static const char* accumulate(const QueryPlan* plan, Accumulator* states, const char* const* rows) {
    for (int i = 0; i < plan->nfields; i++) {
        const QueryField* field = &plan->fields[i];
        if (!field->aggregate) continue;
        Accumulator* state = &states[i];
        Cell value = field->star ? (Cell){ .type = CELL_INT } :
                     field->constant ? field->value : read_cell(plan->sources, rows, field->column);
        if (!value.type) continue;
        if (field->distinct) {
            bool added;
            if (!add_distinct(&state->distinct, value, &added)) return "not enough memory for DISTINCT aggregate";
            if (!added) continue;
        }
        switch (field->aggregate) {
            case AGG_COUNT: break;
            case AGG_SUM:
            case AGG_AVG:
            case AGG_TOTAL: {
                if (value.type != CELL_INT && value.type != CELL_REAL) return "numeric aggregate expects a number";
                state->has_real |= value.type == CELL_REAL;
                if (field->aggregate == AGG_SUM && !state->has_real &&
                    __builtin_add_overflow(state->integer, value.integer, &state->integer))
                    return "integer overflow in SUM";
                state->real += value.type == CELL_INT ? (long double)value.integer : value.real;
                break;
            }
            case AGG_MIN:
            case AGG_MAX: {
                int compared = compare_values(value, state->extreme);
                if (!state->count || (field->aggregate == AGG_MIN ? compared < 0 : compared > 0)) {
                    state->extreme = value;
                    state->extreme_rows[0] = rows[0];
                    state->extreme_rows[1] = rows[1];
                }
                break;
            }
            case AGG_NONE: break;
        }
        state->count++;
    }
    return NULL;
}

static Cell finish_value(QueryField field, Accumulator state, const QueryPlan* plan, const char* const* rows) {
    switch (field.aggregate) {
        case AGG_NONE: return field.constant ? field.value : read_cell(plan->sources, rows, field.column);
        case AGG_COUNT: return (Cell){ .type = CELL_INT, .integer = (int64_t)state.count };
        case AGG_TOTAL: return (Cell){ .type = CELL_REAL, .real = (double)state.real };
        default: break;
    }
    if (!state.count) return (Cell){0};
    if (field.aggregate == AGG_SUM)
        return state.has_real ? (Cell){ .type = CELL_REAL, .real = (double)state.real } :
                               (Cell){ .type = CELL_INT, .integer = state.integer };
    if (field.aggregate == AGG_AVG) return (Cell){ .type = CELL_REAL, .real = (double)(state.real / state.count) };
    return state.extreme;
}

static bool evaluate_query_field(QueryPlan* plan, const QueryField* field, const char* const* rows, Cell* value) {
    if (!field->correlated_scalar) {
        *value = field->constant ? field->value : read_cell(plan->sources, rows, field->column);
        return true;
    }
    CommonScope bindings = { .parent = plan->scope, .outer_sources = plan->sources, .outer_rows = rows,
                             .nouter = plan->ntabs };
    return scalar_result(plan->db, &bindings, field->correlated_scalar, field->scalar_exists,
                         value, plan->field_error, sizeof plan->field_error);
}

static bool having_matches(QueryPlan* plan, const Cell* values, const char* const* rows) {
    const Filter* filter = plan->having;
    if (!filter->nnodes) return true;
    Truth comparisons[MAX_CONDS];
    for (uint32_t i = 0; i < filter->nconditions; i++) {
        const Condition* condition = &filter->conditions[i];
        Cell left = condition->op == OP_EXISTS ? (Cell){0} : values[plan->having_fields[i]];
        const Cell* right = condition->has_right_expr ? &values[plan->having_right_fields[i]] : NULL;
        comparisons[i] = compare_condition(condition, i, &plan->having_queries, plan->sources, rows, left, right);
        if (plan->having_queries.failed) return false;
    }
    return eval_filter(filter, comparisons, filter->root) == TRUE_VALUE;
}

static bool finish_group(QueryPlan* plan, const Accumulator* states, const char** first,
                         ResultBuffer* results, const ResultOrder* order) {
    const char* rows[2] = { first[0], first[1] };
    if (plan->representative >= 0) {
        const Accumulator* state = &states[plan->representative];
        if (state->count) {
            rows[0] = state->extreme_rows[0];
            rows[1] = state->extreme_rows[1];
        }
    }
    Cell computed[MAX_QUERY_FIELDS];
    for (int i = 0; i < plan->nfields; i++) {
        const QueryField* field = &plan->fields[i];
        if (field->aggregate) computed[i] = finish_value(*field, states[i], plan, rows);
        else if (!evaluate_query_field(plan, field, rows, &computed[i])) return false;
    }
    if (!having_matches(plan, computed, rows)) return true;
    Cell* values = malloc((size_t)plan->nfields * sizeof *values);
    if (!values) return false;
    if (!append_result(results, rows, order)) { free(values); return false; }
    memcpy(values, computed, (size_t)plan->nfields * sizeof *values);
    results->rows[results->size - 1].values = values;
    return true;
}

static const char* group_results(QueryPlan* plan, ResultBuffer* inputs, ResultBuffer* groups,
                                 const ResultOrder* output_order) {
    sort_results(inputs);
    for (size_t start = 0; start < inputs->size;) {
        Accumulator states[MAX_QUERY_FIELDS] = {0};
        const ResultRow* first = &inputs->rows[start];
        size_t end = start;
        const char* error;
        do {
            error = accumulate(plan, states, inputs->rows[end].rows);
            if (error) { free_accumulators(states, plan->nfields); return error; }
            end++;
        } while (end < inputs->size && compare_keys(first, &inputs->rows[end]) == 0);
        const char* rows[2] = { first->rows[0], first->rows[1] };
        bool finished = finish_group(plan, states, rows, groups, output_order);
        free_accumulators(states, plan->nfields);
        if (plan->having_queries.failed) return NULL;
        if (!finished) return *plan->field_error ? plan->field_error : "could not buffer a grouped result";
        start = end;
    }
    return NULL;
}

typedef struct {
    QueryPlan* plan;
    ResultBuffer* inputs;
    const ResultOrder* input_order;
    QueryResult* collector;
    bool aggregate, buffered, materialize;
    uint64_t skip, count;
    Accumulator states[MAX_QUERY_FIELDS];
    const char* first[2];
} QueryOutput;

static bool emit_cells(QueryResult* collector, const Cell* cells, int ncols) {
    if (collector) return collect_row(collector, cells);
    print_row(cells, ncols);
    return true;
}

static bool emit_source_row(QueryPlan* plan, QueryResult* collector, const char* const* rows) {
    Cell cells[MAX_RESULT_COLUMNS];
    for (int i = 0; i < plan->nout; i++) {
        if (!evaluate_query_field(plan, &plan->fields[i], rows, &cells[i])) return false;
    }
    return emit_cells(collector, cells, plan->nout);
}

static const char* accept_result(QueryOutput* output, const char** rows) {
    if (output->buffered) {
        if (!append_result(output->inputs, rows, output->input_order)) return "not enough memory to buffer query results";
        if (output->materialize) {
            QueryPlan* plan = output->plan;
            ResultRow* row = &output->inputs->rows[output->inputs->size - 1];
            row->values = malloc((size_t)plan->nfields * sizeof *row->values);
            if (!row->values) return "not enough memory to buffer projected values";
            for (int i = 0; i < plan->nfields; i++) {
                if (!evaluate_query_field(plan, &plan->fields[i], rows, &row->values[i]))
                    return *plan->field_error ? plan->field_error : "could not evaluate scalar projection";
            }
        }
    } else if (output->aggregate) {
        if (!output->count) { output->first[0] = rows[0]; output->first[1] = rows[1]; }
        output->count++;
        return accumulate(output->plan, output->states, rows);
    } else if (output->skip) output->skip--;
    else {
        if (!emit_source_row(output->plan, output->collector, rows))
            return *output->plan->field_error ? output->plan->field_error : "could not emit query row";
        output->count++;
    }
    return NULL;
}

static void format_projection_name(const Statement* st, const QueryPlan* plan, int i, bool qualified,
                                   char* label, size_t capacity) {
    const QueryField* field = &plan->fields[i];
    const SelectItem* item = st->select_star ? NULL : &st->select_items[i];
    if (item && *item->alias) {
        snprintf(label, capacity, "%s", item->alias);
        return;
    }
    char argument[RESULT_NAME_CAPACITY];
    Resolved col = field->column;
    if (field->star) snprintf(argument, sizeof argument, "*");
    else if (item && item->expr.scalar) snprintf(argument, sizeof argument, "%s", item->expr.exists ? "EXISTS" : "subquery");
    else if (item && item->expr.has_literal) {
        const Value* val = &item->expr.literal;
        if (val->is_null) snprintf(argument, sizeof argument, "NULL");
        else if (val->is_int) snprintf(argument, sizeof argument, "%lld", (long long)val->i);
        else if (val->is_real) snprintf(argument, sizeof argument, "%.15g", val->r);
        else snprintf(argument, sizeof argument, "'%s'", val->s);
    } else snprintf(argument, sizeof argument, "%s", source_column_name(&plan->sources[col.t], col.c));
    if (field->aggregate)
        snprintf(label, capacity, "%.5s(%s%.*s)", aggregate_name(field->aggregate), field->distinct ? "DISTINCT " : "",
                 MAX_TEXT_LEN + 2, argument);
    else if (qualified && st->select_star && plan->ntabs == 2 && *plan->sources[col.t].name)
        snprintf(label, capacity, "%.*s.%.*s", MAX_NAME_LEN - 1, plan->sources[col.t].name,
                 MAX_TEXT_LEN + 2, argument);
    else snprintf(label, capacity, "%s", argument);
}

static CellType projected_type(const QueryPlan* plan, QueryField field) {
    if (field.aggregate == AGG_COUNT) return CELL_INT;
    if (field.aggregate == AGG_AVG || field.aggregate == AGG_TOTAL) return CELL_REAL;
    if (field.constant) return field.value.type;
    const QuerySource* source = &plan->sources[field.column.t];
    if (source->result) return source->result->types[field.column.c];
    ColumnType type = source->table->columns[field.column.c].type;
    return type == COL_INT ? CELL_INT : type == COL_REAL ? CELL_REAL : CELL_TEXT;
}

static void print_header(const QueryResult* schema) {
    for (int i = 0; i < schema->ncols; i++) printf("%s%s", i ? " | " : "", schema->names[i]);
    printf("\n");
    for (int i = 0; i < schema->ncols; i++) printf("%s--------", i ? "-+-" : "");
    printf("\n");
}

static void print_result_count(uint64_t count) {
    printf("(%llu row%s)\n", (unsigned long long)count, count == 1 ? "" : "s");
}

static void name_derived_columns(QueryResult* result) {
    for (int i = 0; i < result->ncols; i++) {
        if (strlen(result->names[i]) >= MAX_NAME_LEN) continue;
        char original[MAX_NAME_LEN];
        snprintf(original, sizeof original, "%s", result->names[i]);
        for (unsigned suffix = 1;; suffix++) {
            bool repeated = false;
            for (int earlier = 0; earlier < i; earlier++)
                repeated |= !strcasecmp(result->names[i], result->names[earlier]);
            if (!repeated) break;
            snprintf(result->names[i], sizeof result->names[i], "%.*s:%u", MAX_NAME_LEN - 5, original, suffix);
        }
    }
}

static bool prepare_source(Database* db, const CommonScope* scope, const char* name, const char* alias, const Statement* child,
                           QuerySource* source, QueryResult* materialized, char* err, size_t errlen) {
    source->name = *alias ? alias : name;
    if (child) {
        if (!run_select_scoped(db, child, materialized, scope)) return false;
        name_derived_columns(materialized);
        source->result = materialized;
        return true;
    }
    for (const CommonScope* level = scope; level; level = level->parent) {
        for (uint32_t i = 0; i < level->count; i++) {
            if (!strcasecmp(name, level->definitions[i].name)) {
                source->result = &level->results[i];
                return true;
            }
        }
    }
    source->table = db_find_table(db, name);
    if (source->table) return true;
    snprintf(err, errlen, "no such table: %s", name);
    return false;
}

typedef struct {
    const QuerySource* source;
    Table table;
    Cursor* stored;
    size_t position;
} QueryScan;

static void start_scan(Database* db, const QuerySource* source, QueryScan* scan) {
    *scan = (QueryScan){ .source = source };
    if (source && source->table) {
        db_table_handle(db, source->table, &scan->table);
        scan->stored = table_start(&scan->table);
    }
}

static bool scan_done(const QueryScan* scan) {
    if (scan->stored) return scan->stored->end_of_table;
    const QueryResult* result = scan->source ? scan->source->result : NULL;
    return scan->position >= (result ? result->nrows : 1);
}

static void advance_scan(QueryScan* scan) {
    if (scan->stored) cursor_advance(scan->stored);
    scan->position++;
}

static const char* scan_row(const QueryScan* scan) {
    if (scan->stored) return cursor_value(scan->stored);
    const QueryResult* result = scan->source ? scan->source->result : NULL;
    return result ? (const char*)(result->cells + scan->position * (size_t)result->ncols) : NULL;
}

static bool probe_bound_to_outer_row(const CommonScope* scope) {
    for (; scope; scope = scope->parent) if (scope->row_probe && *scope->row_probe) return true;
    return false;
}

static bool run_select_core(Database* db, const Statement* st, QueryResult* collector, bool defer_tail,
                            const CommonScope* scope) {
    char err[128] = "";
    bool ok = false;
    QueryResult derived[2] = {0}, schema = {0};
    ResultBuffer inputs = {0}, groups = {0};
    QueryOutput output = {0};
    ResolvedConds where = {0};
    ResolvedConds on = {0};
    bool* right_matches = NULL;
    QueryPlan plan = { .db = db, .scope = scope, .representative = -1, .having = &st->having };
    bool from = *st->table || st->from_query;
    plan.ntabs = st->has_join ? 2 : from;
    if ((from && !prepare_source(db, scope, st->table, st->table_alias, st->from_query,
                                 &plan.sources[0], &derived[0], err, sizeof err)) ||
        (st->has_join && !prepare_source(db, scope, st->join_table, st->join_alias, st->join_query,
                                        &plan.sources[1], &derived[1], err, sizeof err))) goto cleanup;

    if (st->select_star) {
        for (int t = 0; t < plan.ntabs; t++) {
            int ncols = source_ncols(&plan.sources[t]);
            if (ncols > MAX_RESULT_COLUMNS - plan.nout) {
                snprintf(err, sizeof err, "too many result columns");
                goto cleanup;
            }
            for (int c = 0; c < ncols; c++) plan.fields[plan.nout++].column = (Resolved){ t, c };
        }
        if (!plan.nout) { snprintf(err, sizeof err, "SELECT * requires FROM"); goto cleanup; }
    } else {
        for (uint32_t i = 0; i < st->nselect; i++)
            if (!resolve_expression(&st->select_items[i].expr, &plan, &plan.fields[plan.nout++], err, sizeof err))
                goto cleanup;
    }
    plan.nfields = plan.nout;
    plan.having_queries.db = db;
    plan.having_queries.scope = scope;
    plan.having_queries.nsource = plan.ntabs;

    uint32_t norder = defer_tail ? 0 : st->norder;
    SortKey group_keys[MAX_RESULT_COLUMNS], order_keys[MAX_RESULT_COLUMNS];
    if (!projected_terms(st, &plan, st->group, st->ngroup, true, group_keys, err, sizeof err) ||
        !projected_terms(st, &plan, st->order, norder, false, order_keys, err, sizeof err)) goto cleanup;
    for (uint32_t i = 0; i < st->having.nconditions; i++) {
        const Condition* condition = &st->having.conditions[i];
        if (!resolve_condition_query(db, scope, plan.sources, plan.ntabs, condition,
                                     &plan.having_queries.subqueries[i], &plan.having_queries.correlated[i],
                                     err, sizeof err))
            goto cleanup;
        if (condition->op == OP_EXISTS) continue;
        const QueryExpr* expr = &condition->left;
        int field = alias_field(st, expr);
        if (field < 0) {
            field = plan.nfields++;
            if (!resolve_expression(expr, &plan, &plan.fields[field], err, sizeof err)) goto cleanup;
        }
        plan.having_fields[i] = field;
        if (condition->has_right_expr) {
            int right = alias_field(st, &condition->right_expr);
            if (right < 0) {
                right = plan.nfields++;
                if (!resolve_expression(&condition->right_expr, &plan, &plan.fields[right], err, sizeof err))
                    goto cleanup;
            }
            plan.having_right_fields[i] = right;
        }
    }
    bool aggregate = false, multiple_extrema = false;
    for (int i = 0; i < plan.nfields; i++) {
        const QueryField* field = &plan.fields[i];
        aggregate |= field->aggregate != AGG_NONE;
        if (field->aggregate != AGG_MIN && field->aggregate != AGG_MAX) continue;
        if (plan.representative < 0) plan.representative = i;
        else {
            const QueryField* prior = &plan.fields[plan.representative];
            if (prior->aggregate != field->aggregate || !same_column(prior->column, field->column) ||
                prior->constant != field->constant ||
                (field->constant && compare_values(prior->value, field->value) != 0)) multiple_extrema = true;
        }
    }
    // A single MIN or MAX supplies the row used for any bare result columns.
    if (multiple_extrema) plan.representative = -1;
    bool computed = st->ngroup || aggregate;
    if (st->having.nnodes && !computed) {
        snprintf(err, sizeof err, "HAVING requires grouping or an aggregate");
        goto cleanup;
    }

    if (!resolve_conds(db, scope, &st->on, plan.sources, plan.ntabs, &on, err, sizeof err) ||
        !resolve_conds(db, scope, &st->where, plan.sources, plan.ntabs, &where, err, sizeof err)) goto cleanup;

    uint64_t limit = !defer_tail && st->has_limit && st->limit >= 0 ? (uint64_t)st->limit : UINT64_MAX;
    if (collector && collector->row_limit && collector->row_limit < limit) limit = collector->row_limit;
    uint64_t skip = defer_tail ? 0 : st->offset;
    bool legacy_count = !collector && !st->ngroup && !st->having.nnodes && plan.nout == 1 &&
                        plan.fields[0].aggregate == AGG_COUNT && plan.fields[0].star && !st->select_items[0].alias[0];
    if (legacy_count && (!limit || skip)) { ok = true; goto cleanup; }
    bool buffered = st->ngroup || (!computed && (norder || st->select_distinct));
    QueryResult* header = collector ? collector : &schema;
    header->ncols = plan.nout;
    for (int i = 0; i < plan.nout; i++) {
        format_projection_name(st, &plan, i, !collector, header->names[i], sizeof header->names[i]);
        header->types[i] = projected_type(&plan, plan.fields[i]);
    }
    if (probe_bound_to_outer_row(scope)) { ok = true; goto cleanup; }
    if (!collector && !computed) print_header(header);

    ResultOrder group_order = { plan.sources, group_keys, st->ngroup };
    ResultOrder output_order = { plan.sources, order_keys, norder };
    output.plan = &plan;
    output.inputs = &inputs;
    output.input_order = st->ngroup ? &group_order : &output_order;
    output.collector = collector;
    output.aggregate = aggregate;
    output.buffered = buffered;
    output.skip = skip;
    if (!computed && buffered)
        for (int i = 0; i < plan.nfields; i++) output.materialize |= plan.fields[i].correlated_scalar != NULL;

    const char* failure = NULL;
    if (st->right_join && limit) {
        size_t right_count = 0;
        QueryScan right;
        start_scan(db, &plan.sources[1], &right);
        while (!scan_done(&right)) { right_count++; advance_scan(&right); }
        free(right.stored);
        if (right_count) {
            right_matches = calloc(right_count, sizeof *right_matches);
            if (!right_matches) {
                snprintf(err, sizeof err, "not enough memory for outer join");
                goto cleanup;
            }
        }
    }
    QueryScan outer;
    start_scan(db, from ? &plan.sources[0] : NULL, &outer);
    while (!failure && !where.failed && !on.failed && limit && !scan_done(&outer) &&
           (buffered || computed || output.count < limit)) {
        const char* rows[2] = { scan_row(&outer), NULL };
        QueryScan inner;
        start_scan(db, st->has_join ? &plan.sources[1] : NULL, &inner);
        bool has_match = false;
        while (!scan_done(&inner)) {
            bool matched = true;
            if (st->has_join) {
                rows[1] = scan_row(&inner);
                matched = filter_matches(&st->on, &on, plan.sources, rows);
                if (matched && right_matches) right_matches[inner.position] = true;
            }
            has_match |= matched;
            if (matched && filter_matches(&st->where, &where, plan.sources, rows))
                failure = accept_result(&output, rows);
            if (failure || where.failed || on.failed || (!buffered && !computed && output.count == limit)) break;
            advance_scan(&inner);
        }
        free(inner.stored);
        if (st->left_join && !has_match && !where.failed && !on.failed) {
            rows[1] = NULL;
            if (filter_matches(&st->where, &where, plan.sources, rows)) failure = accept_result(&output, rows);
        }
        advance_scan(&outer);
    }
    free(outer.stored);
    if (where.failed || on.failed) goto cleanup;
    if (right_matches && !failure) {
        QueryScan inner;
        start_scan(db, &plan.sources[1], &inner);
        while (!failure && !where.failed && !scan_done(&inner) && (buffered || computed || output.count < limit)) {
            if (!right_matches[inner.position]) {
                const char* rows[2] = { NULL, scan_row(&inner) };
                if (filter_matches(&st->where, &where, plan.sources, rows)) failure = accept_result(&output, rows);
            }
            advance_scan(&inner);
        }
        free(inner.stored);
    }
    if (where.failed) goto cleanup;

    if (!failure && limit && st->ngroup) failure = group_results(&plan, &inputs, &groups, &output_order);
    else if (!failure && limit && aggregate) {
        if (!finish_group(&plan, output.states, output.first, &groups, &output_order))
            failure = *plan.field_error ? plan.field_error : "could not buffer an aggregate result";
    }
    if (failure) { snprintf(err, sizeof err, "%s", failure); goto cleanup; }
    if (plan.having_queries.failed) goto cleanup;

    if (computed) {
        output.count = 0;
        if (!collector) print_header(header);
    }
    if (buffered || computed) {
        ResultBuffer* results = computed ? &groups : &inputs;
        if (st->select_distinct) {
            SortKey distinct[MAX_RESULT_COLUMNS];
            for (int i = 0; i < plan.nout; i++) {
                QueryField field = plan.fields[i];
                bool use_values = computed || output.materialize;
                distinct[i] = (SortKey){ .column = field.column, .computed = use_values ? i + 1 : 0,
                                         .constant = field.constant && !use_values };
            }
            deduplicate_results(results, &output_order, distinct, plan.nout);
        }
        sort_results(results);
        for (uint64_t i = skip; i < results->size && output.count < limit; i++, output.count++) {
            ResultRow* row = &results->rows[i];
            bool emitted = row->values ? emit_cells(collector, row->values, plan.nout) :
                                      emit_source_row(&plan, collector, row->rows);
            if (!emitted) {
                snprintf(err, sizeof err, "not enough memory to collect query rows");
                goto cleanup;
            }
        }
    }
    if (!collector && !legacy_count) print_result_count(output.count);
    ok = true;

cleanup:
    if (*err) printf("Error: %s\n", err);
    free_results(&inputs);
    free_results(&groups);
    free_accumulators(output.states, plan.nfields);
    free_conditions(&where, st->where.nconditions);
    free_conditions(&on, st->on.nconditions);
    free_conditions(&plan.having_queries, st->having.nconditions);
    free(derived[0].cells);
    free(derived[1].cells);
    free(right_matches);
    return ok;
}

static ResultRow* row_references(const QueryResult* left, const QueryResult* right, size_t total,
                                const ResultOrder* order) {
    if (!total) return NULL;
    if (total > SIZE_MAX / sizeof(ResultRow)) return NULL;
    ResultRow* refs = malloc(total * sizeof *refs);
    if (!refs) return NULL;
    for (size_t i = 0; i < total; i++) {
        const QueryResult* result = i < left->nrows ? left : right;
        size_t row = i < left->nrows ? i : i - left->nrows;
        refs[i] = (ResultRow){ .order = order, .sequence = i,
                              .values = result->cells + row * (size_t)result->ncols };
    }
    return refs;
}

static bool combine_results(QueryResult* left, const QueryResult* right, SetOp op) {
    if (op == SET_UNION_ALL) {
        for (size_t i = 0; i < right->nrows; i++)
            if (!collect_row(left, right->cells + i * (size_t)right->ncols)) return false;
        return true;
    }
    if (right->nrows > SIZE_MAX - left->nrows) return false;
    size_t total = left->nrows + right->nrows;
    if (!total) return true;
    SortKey keys[MAX_RESULT_COLUMNS];
    for (int i = 0; i < left->ncols; i++) keys[i] = (SortKey){ .computed = i + 1 };
    ResultOrder order = { .keys = keys, .nkeys = (uint32_t)left->ncols };
    ResultRow* sorted = row_references(left, right, total, &order);
    if (!sorted) return false;
    qsort(sorted, total, sizeof *sorted, compare_results);

    QueryResult merged = { .ncols = left->ncols };
    for (size_t start = 0; start < total;) {
        size_t end = start;
        bool in_left = false, in_right = false;
        do {
            in_left |= sorted[end].sequence < left->nrows;
            in_right |= sorted[end].sequence >= left->nrows;
            end++;
        } while (end < total && compare_keys(&sorted[start], &sorted[end]) == 0);
        if (op == SET_UNION || (in_left && (op == SET_INTERSECT ? in_right : !in_right))) {
            if (!collect_row(&merged, sorted[start].values)) {
                free(merged.cells);
                free(sorted);
                return false;
            }
        }
        start = end;
    }
    free(sorted);
    free(left->cells);
    left->cells = merged.cells;
    left->nrows = merged.nrows;
    left->capacity = merged.capacity;
    return true;
}

static bool emit_compound(const Statement* st, const QueryResult* result, QueryResult* collector) {
    SortKey keys[MAX_RESULT_COLUMNS];
    for (uint32_t i = 0; i < st->norder; i++) {
        const OrderTerm* term = &st->order[i];
        int col = -1;
        if (term->position && term->position <= result->ncols) col = (int)term->position - 1;
        else if (!term->position && !term->expr.aggregate && !term->expr.has_literal && !term->expr.scalar &&
                 !term->expr.column.has_table) {
            for (int c = 0; c < result->ncols; c++) {
                if (!strcasecmp(result->names[c], term->expr.column.col)) { col = c; break; }
            }
        }
        if (col < 0) {
            printf("Error: compound ORDER BY term must name a result column or its position\n");
            return false;
        }
        keys[i] = (SortKey){ .computed = col + 1, .descending = term->descending, .nulls = term->nulls };
    }
    ResultRow* sorted = NULL;
    ResultOrder order = { .keys = keys, .nkeys = st->norder };
    if (st->norder && result->nrows) {
        sorted = row_references(result, NULL, result->nrows, &order);
        if (!sorted) { printf("Error: not enough memory to sort compound result\n"); return false; }
        qsort(sorted, result->nrows, sizeof *sorted, compare_results);
    }
    if (collector) {
        collector->ncols = result->ncols;
        memcpy(collector->names, result->names, sizeof collector->names);
        memcpy(collector->types, result->types, sizeof collector->types);
    } else print_header(result);

    uint64_t count = 0;
    uint64_t limit = st->has_limit && st->limit >= 0 ? (uint64_t)st->limit : UINT64_MAX;
    if (collector && collector->row_limit && collector->row_limit < limit) limit = collector->row_limit;
    bool ok = true;
    for (uint64_t row = st->offset; row < result->nrows && count < limit; row++, count++) {
        const Cell* values = sorted ? sorted[row].values : result->cells + row * (size_t)result->ncols;
        if (!emit_cells(collector, values, result->ncols)) {
            printf("Error: not enough memory to collect compound query\n");
            ok = false;
            break;
        }
    }
    free(sorted);
    if (ok && !collector) print_result_count(count);
    return ok;
}

static bool run_select_parts(Database* db, const Statement* st, QueryResult* output, const CommonScope* scope) {
    if (!st->next_select) return run_select_core(db, st, output, false, scope);
    QueryResult combined = {0};
    bool ok = run_select_core(db, st, &combined, true, scope);
    for (const Statement* child = st->next_select; ok && child; child = child->next_select) {
        QueryResult right = {0};
        ok = run_select_core(db, child, &right, false, scope);
        if (ok && right.ncols != combined.ncols) {
            printf("Error: compound SELECT terms have different column counts\n");
            ok = false;
        } else if (ok && !combine_results(&combined, &right, child->set_op)) {
            printf("Error: not enough memory to combine query results\n");
            ok = false;
        }
        free(right.cells);
    }
    if (ok) ok = emit_compound(st, &combined, output);
    free(combined.cells);
    return ok;
}

static bool load_common_scope(Database* db, const Statement* st, const CommonScope* parent, CommonScope* scope) {
    *scope = (CommonScope){ .parent = parent, .definitions = st->ctes };
    if (!st->nctes) return true;
    QueryResult* results = calloc(st->nctes, sizeof *results);
    if (!results) { printf("Error: not enough memory for common table expressions\n"); return false; }
    scope->results = results;
    for (uint32_t i = 0; i < st->nctes; i++) {
        const CommonTable* cte = &st->ctes[i];
        QueryResult* result = &results[i];
        if (!run_select_scoped(db, cte->query, result, scope)) return false;
        if (cte->ncolumns && cte->ncolumns != (uint32_t)result->ncols) {
            printf("Error: common table '%s' has the wrong number of columns\n", cte->name);
            return false;
        }
        for (uint32_t j = 0; j < cte->ncolumns; j++)
            snprintf(result->names[j], sizeof result->names[j], "%s", cte->columns[j]);
        name_derived_columns(result);
        scope->count++;
    }
    return true;
}

static void free_common_scope(CommonScope* scope, uint32_t nctes) {
    if (!scope->results) return;
    for (uint32_t i = 0; i < nctes; i++) free(scope->results[i].cells);
    free(scope->results);
}

static bool run_select_scoped(Database* db, const Statement* st, QueryResult* output, const CommonScope* parent) {
    if (!st->nctes) return run_select_parts(db, st, output, parent);
    CommonScope scope;
    bool ok = load_common_scope(db, st, parent, &scope) && run_select_parts(db, st, output, &scope);
    free_common_scope(&scope, st->nctes);
    return ok;
}

static bool run_select(Database* db, const Statement* st, QueryResult* output) {
    return run_select_scoped(db, st, output, NULL);
}

static bool create_query_columns(QueryResult* result, ColumnDef* cols, char* err, size_t errlen) {
    if (result->ncols > MAX_COLUMNS) {
        snprintf(err, errlen, "CREATE TABLE AS SELECT supports at most %d columns", MAX_COLUMNS);
        return false;
    }
    name_derived_columns(result);
    for (int c = 0; c < result->ncols; c++) {
        size_t length = strlen(result->names[c]);
        if (length >= sizeof cols[c].name) {
            snprintf(err, errlen, "result column name is too long for a table; use a shorter alias");
            return false;
        }
        memcpy(cols[c].name, result->names[c], length + 1);
        CellType type = CELL_NULL;
        for (size_t row = 0; row < result->nrows; row++) {
            CellType next = result->cells[row * (size_t)result->ncols + c].type;
            if (next == CELL_NULL) continue;
            if (type != CELL_NULL && (type == CELL_TEXT) != (next == CELL_TEXT)) {
                snprintf(err, errlen, "cannot store mixed text and numeric values in column '%s'", cols[c].name);
                return false;
            }
            if (type < next) type = next;
        }
        if (type == CELL_NULL) type = result->types[c];
        if (type == CELL_INT && result->types[c] == CELL_REAL) type = CELL_REAL;
        if (type == CELL_INT) { cols[c].type = COL_INT; cols[c].size = sizeof(int64_t); }
        else if (type == CELL_REAL) { cols[c].type = COL_REAL; cols[c].size = sizeof(double); }
        else { cols[c].type = COL_TEXT; cols[c].size = MAX_TEXT_LEN; }
    }
    return true;
}

static void exec_create_as(Database* db, const Statement* st) {
    if (db_find_table(db, st->table)) { printf("Error: table already exists\n"); return; }
    QueryResult result = {0};
    if (!run_select(db, st->create_query, &result)) { free(result.cells); return; }

    char err[128];
    ColumnDef cols[MAX_COLUMNS] = {0};
    if (!create_query_columns(&result, cols, err, sizeof err)) {
        printf("Error: %s\n", err);
        free(result.cells);
        return;
    }
    uint32_t row_size = 1;
    for (int c = 0; c < result.ncols; c++) row_size += cols[c].size;
    if (result.nrows > UINT32_MAX ||
        btree_sorted_page_budget(row_size, (uint32_t)result.nrows) > pager_available_pages(db->pager)) {
        printf("Error: not enough free pages to create the table from query results\n");
        free(result.cells);
        return;
    }

    bool implicit = !db->in_transaction;
    if (implicit && !db_begin(db, err, sizeof err)) {
        printf("Error: %s\n", err);
        free(result.cells);
        return;
    }
    TableCatalogEntry* entry = db_create_table(db, st->table, cols, (uint32_t)result.ncols, 0, 0, false, err, sizeof err);
    if (!entry) {
        printf("Error: %s\n", err);
        if (implicit && !db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
        free(result.cells);
        return;
    }

    Table table;
    db_table_handle(db, entry, &table);
    char bytes[MAX_ROW_SIZE];
    bool ok = true;
    for (size_t row = 0; row < result.nrows && ok; row++) {
        memset(bytes, 0, entry->row_size);
        for (int col = 0; col < result.ncols && ok; col++) {
            Value value;
            ok = insert_value(st, &result, row, (uint32_t)col, &cols[col], &value, err, sizeof err);
            if (ok) put_value(entry, bytes, col, &value);
        }
        if (ok && !table_insert(&table, (int64_t)row + 1, bytes)) {
            snprintf(err, sizeof err, "duplicate row ID while creating the table");
            ok = false;
        }
    }
    if (ok) {
        entry->next_rowid += result.nrows;
        if (finish_write(db, implicit)) printf("Table '%s' created.\n", st->table);
    } else {
        printf("Error: %s\n", err);
        if (implicit) {
            if (!db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
        } else db_drop_table(db, entry);
    }
    free(result.cells);
}

static int update_unique_conflict(Table* tree, const QuerySource* source, const Statement* st,
                                  ResolvedConds* where, uint8_t mask, const Cell* values,
                                  int first_unique) {
    Cursor* cursor = table_start(tree);
    int conflict = -1;
    bool matched = false;
    while (!cursor->end_of_table && !where->failed) {
        const char* rows[1] = { cursor_value(cursor) };
        if (filter_matches(&st->where, where, source, rows)) {
            if (matched) { conflict = first_unique; break; }
            matched = true;
        } else if (conflict < 0) conflict = unique_conflict(source->table, mask, rows[0], values);
        if (matched && conflict >= 0) break;
        cursor_advance(cursor);
    }
    free(cursor);
    return matched ? conflict : -1;
}

static bool matching_keys(Table* tree, const QuerySource* source, const Statement* st,
                          ResolvedConds* where, int64_t** keys, size_t* count) {
    size_t capacity = 0;
    Cursor* cursor = table_start(tree);
    while (!cursor->end_of_table && !where->failed) {
        const char* rows[1] = { cursor_value(cursor) };
        if (filter_matches(&st->where, where, source, rows)) {
            if (*count == capacity) {
                capacity = capacity ? capacity * 2 : 64;
                int64_t* grown = realloc(*keys, capacity * sizeof *grown);
                if (!grown) {
                    free(cursor);
                    printf("Error: not enough memory to collect matching rows\n");
                    return false;
                }
                *keys = grown;
            }
            (*keys)[(*count)++] = cursor_key(cursor);
        }
        cursor_advance(cursor);
    }
    free(cursor);
    return !where->failed;
}

static void exec_update(Database* db, Statement* st, const CommonScope* scope) {
    char err[128] = "";
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    QuerySource source = { .name = e->name, .table = e };

    int idx[MAX_COLUMNS];
    for (uint32_t i = 0; i < st->nsets; i++) {
        idx[i] = db_column_index(e, st->set_cols[i]);
        if (idx[i] < 0) { printf("Error: no such column: %s\n", st->set_cols[i]); return; }
        for (uint32_t j = 0; j < i; j++)
            if (idx[j] == idx[i]) idx[j] = -1;         /* the last assignment to a column wins */
    }

    bool uses_null = false;
    uint8_t unique = db_unique_columns(db, e), updated_unique = 0;
    Cell values[MAX_COLUMNS] = {0};
    int first_unique = -1;
    for (uint32_t i = 0; i < st->nsets; i++) {
        if (idx[i] < 0) continue;
        if (!check_value(e, idx[i], &st->set_vals[i], err, sizeof err)) { printf("Error: %s\n", err); return; }
        uses_null |= st->set_vals[i].is_null;
        if (!st->set_vals[i].is_null && (unique & (1u << idx[i]))) {
            values[idx[i]] = literal_cell(&st->set_vals[i]);
            updated_unique |= (uint8_t)(1u << idx[i]);
            first_unique = idx[i];
        }
    }
    ResolvedConds rc = {0};
    if (!resolve_conds(db, scope, &st->where, &source, 1, &rc, err, sizeof err)) {
        if (*err) printf("Error: %s\n", err);
        free_conditions(&rc, st->where.nconditions);
        return;
    }

    Table t; db_table_handle(db, e, &t);
    if (updated_unique) {
        int conflict = update_unique_conflict(&t, &source, st, &rc, updated_unique, values, first_unique);
        if (conflict >= 0) {
            print_unique_error(e, conflict);
            free_conditions(&rc, st->where.nconditions);
            return;
        }
        if (rc.failed) { free_conditions(&rc, st->where.nconditions); return; }
    }
    int64_t* keys = NULL;
    size_t n = 0;
    bool matched = matching_keys(&t, &source, st, &rc, &keys, &n);
    free_conditions(&rc, st->where.nconditions);
    if (!matched) { free(keys); return; }
    bool implicit_transaction = false;
    if (uses_null && n && !table_has_null_bitmap(e)) {
        if (!db_enable_null_storage(db, e, &implicit_transaction, err, sizeof err)) {
            free(keys);
            printf("Error: %s\n", err);
            return;
        }
        db_table_handle(db, e, &t);
    }
    for (size_t k = 0; k < n; k++) {
        Cursor* cursor = table_find(&t, keys[k]);
        char* row = cursor_value(cursor);
        for (uint32_t i = 0; i < st->nsets; i++)
            if (idx[i] >= 0) put_value(e, row, idx[i], &st->set_vals[i]);
        free(cursor);
    }
    free(keys);
    if (finish_write(db, implicit_transaction))
        printf("%zu row%s updated.\n", n, n == 1 ? "" : "s");
}

static void exec_delete(Database* db, Statement* st, const CommonScope* scope) {
    char err[128] = "";
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    QuerySource source = { .name = e->name, .table = e };
    ResolvedConds rc = {0};
    if (!resolve_conds(db, scope, &st->where, &source, 1, &rc, err, sizeof err)) {
        if (*err) printf("Error: %s\n", err);
        free_conditions(&rc, st->where.nconditions);
        return;
    }
    size_t n = 0;
    int64_t* keys = NULL;
    Table t; db_table_handle(db, e, &t);
    bool matched = matching_keys(&t, &source, st, &rc, &keys, &n);
    free_conditions(&rc, st->where.nconditions);
    if (!matched) { free(keys); return; }
    for (size_t i = 0; i < n; i++) table_delete(&t, keys[i]);
    free(keys);
    db_autocommit(db);
    printf("%zu row%s deleted.\n", n, n == 1 ? "" : "s");
}

void execute_statement(Database* db, Statement* st) {
    char err[128];
    if (st->type == ST_SELECT) { run_select(db, st, NULL); return; }
    CommonScope scope;
    if (!load_common_scope(db, st, NULL, &scope)) { free_common_scope(&scope, st->nctes); return; }
    switch (st->type) {
        case ST_CREATE: exec_create(db, st); break;
        case ST_DROP: exec_drop(db, st); break;
        case ST_ALTER_RENAME: exec_rename(db, st); break;
        case ST_ALTER_ADD: exec_add_column(db, st); break;
        case ST_INSERT: exec_insert(db, st, &scope); break;
        case ST_SELECT: break;
        case ST_UPDATE: exec_update(db, st, &scope); break;
        case ST_DELETE: exec_delete(db, st, &scope); break;
        case ST_BEGIN:    if (db_begin(db, err, sizeof err))    printf("Transaction started.\n");   else printf("Error: %s\n", err); break;
        case ST_COMMIT:   if (db_commit(db, err, sizeof err))   printf("Transaction committed.\n"); else printf("Error: %s\n", err); break;
        case ST_ROLLBACK: if (db_rollback(db, err, sizeof err)) printf("Transaction rolled back.\n"); else printf("Error: %s\n", err); break;
    }
    free_common_scope(&scope, st->nctes);
}
