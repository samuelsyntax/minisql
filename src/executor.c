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

static bool resolve(const ColRef* r, TableCatalogEntry* const* tabs, const char* const* names, int ntabs,
                    Resolved* out, char* err, size_t el) {
    bool found = false;
    for (int t = 0; t < ntabs; t++) {
        const char* name = names ? names[t] : tabs[t]->name;
        if (r->has_table && strcasecmp(r->table, name) != 0) continue;
        int idx = db_column_index(tabs[t], r->col);
        if (idx < 0) continue;
        if (found) {
            snprintf(err, el, "ambiguous column: %s", r->col);
            return false;
        }
        *out = (Resolved){ t, idx };
        found = true;
    }
    if (found) return true;
    if (r->has_table) snprintf(err, el, "no such column: %s.%s", r->table, r->col);
    else              snprintf(err, el, "no such column: %s", r->col);
    return false;
}

static int64_t get_int(const TableCatalogEntry* e, const char* row, int c) {
    int64_t v; memcpy(&v, row + e->columns[c].offset, sizeof v); return v;
}

static void write_column_payload(const ColumnDef* col, char* bytes, const Value* value) {
    if (value->is_null) memset(bytes, 0, col->size);
    else if (col->type == COL_INT) memcpy(bytes, &value->i, sizeof value->i);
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
    if (col->type == COL_TEXT && v->is_int) { snprintf(err, el, "column '%s' expects a 'text' value", col->name); return false; }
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

typedef enum { CELL_NULL, CELL_INT, CELL_REAL, CELL_TEXT } CellType;
typedef struct {
    CellType type;
    union {
        int64_t integer;
        double real;
        struct { const char* data; size_t size; } text;
    };
} Cell;

static Cell read_cell(TableCatalogEntry* const* tabs, const char* const* rows, Resolved r) {
    const TableCatalogEntry* table = tabs[r.t];
    if (table_column_is_null(table, rows[r.t], (uint32_t)r.c)) return (Cell){0};
    const ColumnDef* column = &table->columns[r.c];
    if (column->type == COL_INT)
        return (Cell){ .type = CELL_INT, .integer = get_int(tabs[r.t], rows[r.t], r.c) };
    const char* data = rows[r.t] + column->offset;
    const char* end = memchr(data, '\0', column->size);
    return (Cell){ .type = CELL_TEXT, .text = { data, end ? (size_t)(end - data) : column->size } };
}

static Cell literal_cell(const Value* value) {
    Cell cell = {0};
    if (value->is_null) return cell;
    if (value->is_int) {
        cell.type = CELL_INT;
        cell.integer = value->i;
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
typedef struct { Resolved r[MAX_CONDS]; } ResolvedConds;

static bool resolve_conds(const Filter* filter, TableCatalogEntry** tabs, const char** names, int ntabs,
                          ResolvedConds* rc, char* err, size_t el) {
    for (uint32_t i = 0; i < filter->nconditions; i++) {
        const Condition* condition = &filter->conditions[i];
        if (!resolve(&condition->left.column, tabs, names, ntabs, &rc->r[i], err, el)) return false;
        if (condition->op == OP_IS_NULL || condition->op == OP_NOT_NULL ||
            condition->op == OP_LIKE || condition->rhs.is_null) continue;
        if (!check_value(tabs[rc->r[i].t], rc->r[i].c, &condition->rhs, err, el)) {
            /* a literal longer than the column is legal in a comparison; only type matters */
            const ColumnDef* col = &tabs[rc->r[i].t]->columns[rc->r[i].c];
            bool type_ok = (col->type == COL_INT) == condition->rhs.is_int;
            if (!type_ok) return false;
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

static Truth test_condition(const Condition* condition, Cell left) {
    if (condition->op == OP_IS_NULL) return left.type ? FALSE_VALUE : TRUE_VALUE;
    if (condition->op == OP_NOT_NULL) return left.type ? TRUE_VALUE : FALSE_VALUE;
    if (!left.type) return UNKNOWN_VALUE;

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

static bool where_matches(const Statement* st, const ResolvedConds* rc, TableCatalogEntry** tabs, const char** rows) {
    const Filter* filter = &st->where;
    if (!filter->nnodes) return true;
    Truth comparisons[MAX_CONDS];
    for (uint32_t i = 0; i < filter->nconditions; i++)
        comparisons[i] = test_condition(&filter->conditions[i], read_cell(tabs, rows, rc->r[i]));
    return eval_filter(filter, comparisons, filter->root) == TRUE_VALUE;
}

/* ---------- printing ---------- */
static void print_row(TableCatalogEntry** tabs, const Resolved* cols, int ncols, const char* const* rows) {
    for (int i = 0; i < ncols; i++) {
        if (i) printf(" | ");
        print_value(read_cell(tabs, rows, cols[i]));
    }
    printf("\n");
}

typedef struct { Resolved column; bool descending; int computed; NullOrder nulls; } SortKey;

typedef struct {
    TableCatalogEntry** tabs;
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
        Resolved col = key.column;
        Cell left = key.computed ? a->values[key.computed - 1] : read_cell(order->tabs, a->rows, col);
        Cell right = key.computed ? b->values[key.computed - 1] : read_cell(order->tabs, b->rows, col);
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

static void deduplicate_results(ResultBuffer* buffer, ResultOrder* order, const Resolved* cols, int ncols,
                                bool computed) {
    SortKey keys[MAX_RESULT_COLUMNS];
    for (int i = 0; i < ncols; i++)
        keys[i] = (SortKey){ .column = cols[i], .computed = computed ? i + 1 : 0 };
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
static void exec_create(Database* db, Statement* st) {
    char err[128];
    if (st->if_not_exists && db_find_table(db, st->table)) return;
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
    TableCatalogEntry* tabs[1] = { table };
    const char* rows[1] = { existing };
    for (uint32_t col = 0; col < table->num_columns; col++) {
        if (!(mask & (1u << col)) || !values[col].type) continue;
        Cell other = read_cell(tabs, rows, (Resolved){ 0, (int)col });
        if (other.type && compare_values(values[col], other) == 0) return (int)col;
    }
    return -1;
}

static int insert_unique_conflict(Table* tree, TableCatalogEntry* table, uint8_t mask,
                                  const char* batch, uint32_t size) {
    if (!mask) return -1;
    TableCatalogEntry* tabs[1] = { table };
    for (uint32_t i = 0; i < size; i++) {
        const char* rows[1] = { batch + i * table->row_size };
        Cell values[MAX_COLUMNS];
        for (uint32_t c = 0; c < table->num_columns; c++)
            values[c] = read_cell(tabs, rows, (Resolved){ 0, (int)c });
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

static void exec_insert(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }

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
    bool uses_null = false;
    const char* defaults = e->defaults_page ? pager_get_page(db->pager, e->defaults_page) : NULL;
    const Value default_value = { .is_null = true };
    for (uint32_t i = 0; i < e->num_columns; i++) {
        if (used[i] || !table_column_is_null(e, defaults, i)) continue;
        uses_null = true;
        if (!check_value(e, (int)i, &default_value, err, sizeof err)) {
            printf("Error: %s\n", err);
            return;
        }
    }
    for (uint32_t n = 0; n < st->ninsert; n++) {
        const InsertRow* row = &st->insert_rows[n];
        if (row->size != ninputs) {
            printf("Error: INSERT into '%s' expects %u values, got %u\n", e->name, ninputs, row->size);
            return;
        }
        for (uint32_t i = 0; i < ninputs; i++) {
            if (!check_value(e, columns[i], &row->values[i], err, sizeof err)) {
                printf("Error: %s\n", err);
                return;
            }
            uses_null |= row->values[i].is_null;
        }
    }
    if (e->next_rowid > (uint64_t)INT64_MAX - (st->ninsert - 1)) {
        printf("Error: table has exhausted its row IDs\n");
        return;
    }

    size_t row_size = e->row_size + (uses_null && !table_has_null_bitmap(e));
    char* batch = malloc(row_size * st->ninsert);
    if (!batch) { printf("Error: not enough memory to prepare INSERT\n"); return; }
    bool implicit_transaction = false;
    if (uses_null && !db_enable_null_storage(db, e, &implicit_transaction, err, sizeof err)) {
        free(batch);
        printf("Error: %s\n", err);
        return;
    }

    Table table;
    db_table_handle(db, e, &table);
    for (uint32_t n = 0; n < st->ninsert; n++) {
        char* bytes = batch + n * row_size;
        if (defaults) memcpy(bytes, defaults, e->row_size);
        else {
            memset(bytes, 0, e->row_size);
            if (table_has_null_bitmap(e))
                bytes[e->row_size - 1] = (char)((1u << e->num_columns) - 1);
        }
        for (uint32_t i = 0; i < ninputs; i++)
            put_value(e, bytes, columns[i], &st->insert_rows[n].values[i]);
    }
    int conflict = insert_unique_conflict(&table, e, db_unique_columns(db, e), batch, st->ninsert);
    if (conflict >= 0) {
        print_unique_error(e, conflict);
        if (implicit_transaction && !db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
        free(batch);
        return;
    }
    for (uint32_t n = 0; n < st->ninsert; n++) {
        if (!table_insert(&table, (int64_t)(e->next_rowid + n), batch + n * row_size)) {
            if (implicit_transaction) {
                if (!db_rollback(db, err, sizeof err)) printf("Error: %s\n", err);
            } else while (n) { n--; table_delete(&table, (int64_t)(e->next_rowid + n)); }
            printf("Error: duplicate row id\n");
            free(batch);
            return;
        }
    }
    free(batch);
    e->next_rowid += st->ninsert;
    if (finish_write(db, implicit_transaction))
        printf("%u row%s inserted.\n", st->ninsert, st->ninsert == 1 ? "" : "s");
}

#define MAX_QUERY_FIELDS (MAX_RESULT_COLUMNS * 2 + MAX_CONDS)

typedef struct { Resolved column; Aggregate aggregate; bool star, distinct; } QueryField;
typedef struct {
    Cell* entries;
    size_t size, capacity;
} DistinctSet;

typedef struct {
    TableCatalogEntry* tabs[2];
    const char* names[2];
    int ntabs;
    QueryField fields[MAX_QUERY_FIELDS];
    int nfields, nout;
    Resolved out[MAX_RESULT_COLUMNS];
    int representative;
    const Filter* having;
    int having_fields[MAX_CONDS];
} QueryPlan;

typedef struct {
    uint64_t count;
    int64_t integer;
    long double real;
    Cell extreme;
    const char* extreme_rows[2];
    DistinctSet distinct;
} Accumulator;

static bool resolve_expression(const QueryExpr* expr, const QueryPlan* plan, QueryField* field,
                               char* err, size_t errlen) {
    *field = (QueryField){ .aggregate = expr->aggregate, .star = expr->star, .distinct = expr->distinct };
    if (expr->star) return true;
    if (!resolve(&expr->column, plan->tabs, plan->names,
                 plan->ntabs, &field->column, err, errlen)) return false;
    Resolved col = field->column;
    if ((expr->aggregate == AGG_SUM || expr->aggregate == AGG_AVG || expr->aggregate == AGG_TOTAL) &&
        plan->tabs[col.t]->columns[col.c].type != COL_INT) {
        snprintf(err, errlen, "%s requires an INT column", aggregate_name(expr->aggregate));
        return false;
    }
    return true;
}

static bool same_column(Resolved a, Resolved b) {
    return a.t == b.t && a.c == b.c;
}

static int alias_field(const Statement* st, const QueryExpr* expr) {
    if (expr->aggregate || expr->column.has_table) return -1;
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
        if (grouping && field.aggregate) {
            snprintf(err, errlen, "GROUP BY cannot contain an aggregate");
            return false;
        }
        if (field.aggregate && projection < 0) {
            projection = plan->nfields;
            plan->fields[plan->nfields++] = field;
        }
        keys[i] = (SortKey){ field.column, term->descending, field.aggregate ? projection + 1 : 0, term->nulls };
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
    } else hash = (uint64_t)value.integer;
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
                     read_cell(plan->tabs, rows, field->column);
        if (!value.type) continue;
        if (field->distinct) {
            bool added;
            if (!add_distinct(&state->distinct, value, &added)) return "not enough memory for DISTINCT aggregate";
            if (!added) continue;
        }
        switch (field->aggregate) {
            case AGG_COUNT: break;
            case AGG_SUM:
                if (__builtin_add_overflow(state->integer, value.integer, &state->integer))
                    return "integer overflow in SUM";
                break;
            case AGG_AVG:
            case AGG_TOTAL:
                state->real += value.integer;
                break;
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
        case AGG_NONE: return read_cell(plan->tabs, rows, field.column);
        case AGG_COUNT: return (Cell){ .type = CELL_INT, .integer = (int64_t)state.count };
        case AGG_TOTAL: return (Cell){ .type = CELL_REAL, .real = (double)state.real };
        default: break;
    }
    if (!state.count) return (Cell){0};
    if (field.aggregate == AGG_SUM) return (Cell){ .type = CELL_INT, .integer = state.integer };
    if (field.aggregate == AGG_AVG) return (Cell){ .type = CELL_REAL, .real = (double)(state.real / state.count) };
    return state.extreme;
}

static bool having_matches(const QueryPlan* plan, const Cell* values) {
    const Filter* filter = plan->having;
    if (!filter->nnodes) return true;
    Truth comparisons[MAX_CONDS];
    for (uint32_t i = 0; i < filter->nconditions; i++)
        comparisons[i] = test_condition(&filter->conditions[i], values[plan->having_fields[i]]);
    return eval_filter(filter, comparisons, filter->root) == TRUE_VALUE;
}

static bool finish_group(const QueryPlan* plan, const Accumulator* states, const char** first,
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
    for (int i = 0; i < plan->nfields; i++) computed[i] = finish_value(plan->fields[i], states[i], plan, rows);
    if (!having_matches(plan, computed)) return true;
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
        if (!finished) return "not enough memory to buffer groups";
        start = end;
    }
    return NULL;
}

typedef struct {
    QueryPlan* plan;
    ResultBuffer* inputs;
    const ResultOrder* input_order;
    bool aggregate, buffered;
    uint64_t skip, count;
    Accumulator states[MAX_QUERY_FIELDS];
    const char* first[2];
} QueryOutput;

static const char* accept_result(QueryOutput* output, const char** rows) {
    QueryPlan* plan = output->plan;
    if (output->buffered) {
        if (!append_result(output->inputs, rows, output->input_order)) return "not enough memory to buffer query results";
    } else if (output->aggregate) {
        if (!output->first[0]) { output->first[0] = rows[0]; output->first[1] = rows[1]; }
        return accumulate(plan, output->states, rows);
    } else if (output->skip) output->skip--;
    else {
        print_row(plan->tabs, plan->out, plan->nout, rows);
        output->count++;
    }
    return NULL;
}

static void print_header(const Statement* st, const QueryPlan* plan) {
    for (int i = 0; i < plan->nout; i++) {
        if (i) printf(" | ");
        const QueryField* field = &plan->fields[i];
        const char* alias = st->select_star ? "" : st->select_items[i].alias;
        Resolved col = field->column;
        const char* column = plan->tabs[col.t]->columns[col.c].name;
        if (*alias) printf("%s", alias);
        else if (field->aggregate)
            printf("%s(%s%s)", aggregate_name(field->aggregate), field->distinct ? "DISTINCT " : "",
                   field->star ? "*" : column);
        else if (st->select_star && plan->ntabs == 2) printf("%s.%s", plan->names[col.t], column);
        else printf("%s", column);
    }
    printf("\n");
    for (int i = 0; i < plan->nout; i++) printf("%s--------", i ? "-+-" : "");
    printf("\n");
}

static void exec_select(Database* db, Statement* st) {
    char err[128];
    QueryPlan plan = { .ntabs = st->has_join ? 2 : 1, .representative = -1, .having = &st->having };
    plan.tabs[0] = db_find_table(db, st->table);
    if (!plan.tabs[0]) { printf("Error: no such table: %s\n", st->table); return; }
    plan.names[0] = st->table_alias[0] ? st->table_alias : plan.tabs[0]->name;
    if (st->has_join) {
        plan.tabs[1] = db_find_table(db, st->join_table);
        if (!plan.tabs[1]) { printf("Error: no such table: %s\n", st->join_table); return; }
        plan.names[1] = st->join_alias[0] ? st->join_alias : plan.tabs[1]->name;
    }

    if (st->select_star) {
        for (int t = 0; t < plan.ntabs; t++)
            for (uint32_t c = 0; c < plan.tabs[t]->num_columns; c++)
                plan.fields[plan.nout++].column = (Resolved){ t, (int)c };
    } else {
        for (uint32_t i = 0; i < st->nselect; i++) {
            if (!resolve_expression(&st->select_items[i].expr, &plan, &plan.fields[plan.nout++], err, sizeof err)) {
                printf("Error: %s\n", err);
                return;
            }
        }
    }
    plan.nfields = plan.nout;
    for (int i = 0; i < plan.nout; i++) plan.out[i] = plan.fields[i].column;

    SortKey group_keys[MAX_RESULT_COLUMNS], order_keys[MAX_RESULT_COLUMNS];
    if (!projected_terms(st, &plan, st->group, st->ngroup, true, group_keys, err, sizeof err) ||
        !projected_terms(st, &plan, st->order, st->norder, false, order_keys, err, sizeof err)) {
        printf("Error: %s\n", err);
        return;
    }
    for (uint32_t i = 0; i < st->having.nconditions; i++) {
        const QueryExpr* expr = &st->having.conditions[i].left;
        int field = alias_field(st, expr);
        if (field < 0) {
            field = plan.nfields++;
            if (!resolve_expression(expr, &plan, &plan.fields[field], err, sizeof err)) {
                printf("Error: %s\n", err); return;
            }
        }
        plan.having_fields[i] = field;
    }
    bool aggregate = false, multiple_extrema = false;
    for (int i = 0; i < plan.nfields; i++) {
        const QueryField* field = &plan.fields[i];
        aggregate |= field->aggregate != AGG_NONE;
        if (field->aggregate != AGG_MIN && field->aggregate != AGG_MAX) continue;
        if (plan.representative < 0) plan.representative = i;
        else {
            const QueryField* prior = &plan.fields[plan.representative];
            if (prior->aggregate != field->aggregate || !same_column(prior->column, field->column))
                multiple_extrema = true;
        }
    }
    // A single MIN or MAX supplies the row used for any bare result columns.
    if (multiple_extrema) plan.representative = -1;
    bool computed = st->ngroup || aggregate;
    if (st->having.nnodes && !computed) { printf("Error: HAVING requires grouping or an aggregate\n"); return; }

    Resolved jl = {0}, jr = {0};
    if (st->has_join) {
        if (!resolve(&st->on_left, plan.tabs, plan.names, plan.ntabs, &jl, err, sizeof err) ||
            !resolve(&st->on_right, plan.tabs, plan.names, plan.ntabs, &jr, err, sizeof err)) {
            printf("Error: %s\n", err); return;
        }
        if (jl.t == jr.t) { printf("Error: JOIN ... ON must compare a column from each table\n"); return; }
        if (plan.tabs[jl.t]->columns[jl.c].type != plan.tabs[jr.t]->columns[jr.c].type) {
            printf("Error: JOIN columns have different types\n"); return;
        }
    }
    ResolvedConds rc;
    if (!resolve_conds(&st->where, plan.tabs, plan.names, plan.ntabs, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

    uint64_t limit = st->has_limit && st->limit >= 0 ? (uint64_t)st->limit : UINT64_MAX;
    bool legacy_count = !st->ngroup && !st->having.nnodes && plan.nout == 1 && plan.fields[0].aggregate == AGG_COUNT &&
                        plan.fields[0].star && !st->select_items[0].alias[0];
    if (legacy_count && (!limit || st->offset)) return;
    bool buffered = st->ngroup || (!computed && (st->norder || st->select_distinct));
    if (!computed) print_header(st, &plan);

    ResultOrder group_order = { plan.tabs, group_keys, st->ngroup };
    ResultOrder output_order = { plan.tabs, order_keys, st->norder };
    ResultBuffer inputs = {0}, groups = {0};
    QueryOutput output = { .plan = &plan, .inputs = &inputs,
                           .input_order = st->ngroup ? &group_order : &output_order,
                           .aggregate = aggregate, .buffered = buffered, .skip = st->offset };
    const char* failure = NULL;
    Table t0; db_table_handle(db, plan.tabs[0], &t0);
    Table t1;
    if (st->has_join) db_table_handle(db, plan.tabs[1], &t1);
    Cursor* c0 = table_start(&t0);
    while (!failure && limit && !c0->end_of_table && (buffered || computed || output.count < limit)) {
        const char* rows[2] = { cursor_value(c0), NULL };
        Cursor* c1 = st->has_join ? table_start(&t1) : NULL;
        bool has_match = false;
        while (!c1 || !c1->end_of_table) {
            bool matched = true;
            if (c1) {
                rows[1] = cursor_value(c1);
                Cell left = read_cell(plan.tabs, rows, jl), right = read_cell(plan.tabs, rows, jr);
                matched = left.type && right.type && compare_values(left, right) == 0;
            }
            has_match |= matched;
            if (matched && where_matches(st, &rc, plan.tabs, rows)) failure = accept_result(&output, rows);
            if (!c1 || failure || (!buffered && !computed && output.count == limit)) break;
            cursor_advance(c1);
        }
        free(c1);
        if (st->left_join && !has_match) {
            rows[1] = NULL;
            if (where_matches(st, &rc, plan.tabs, rows)) failure = accept_result(&output, rows);
        }
        cursor_advance(c0);
    }
    free(c0);

    if (!failure && limit && st->ngroup) failure = group_results(&plan, &inputs, &groups, &output_order);
    else if (!failure && limit && aggregate) {
        if (!finish_group(&plan, output.states, output.first, &groups, &output_order))
            failure = "not enough memory to buffer query results";
    }
    if (failure) printf("Error: %s\n", failure);
    else {
        if (computed) print_header(st, &plan);
        if (buffered || computed) {
            ResultBuffer* results = computed ? &groups : &inputs;
            if (st->select_distinct) deduplicate_results(results, &output_order, plan.out, plan.nout, computed);
            sort_results(results);
            for (uint64_t i = st->offset; i < results->size && output.count < limit; i++, output.count++) {
                ResultRow* row = &results->rows[i];
                if (!computed) print_row(plan.tabs, plan.out, plan.nout, row->rows);
                else {
                    for (int c = 0; c < plan.nout; c++) {
                        if (c) printf(" | ");
                        print_value(row->values[c]);
                    }
                    printf("\n");
                }
            }
        }
        if (!legacy_count)
            printf("(%llu row%s)\n", (unsigned long long)output.count, output.count == 1 ? "" : "s");
    }
    free_results(&inputs);
    free_results(&groups);
    free_accumulators(output.states, plan.nfields);
}

static int update_unique_conflict(Table* tree, TableCatalogEntry** tabs, const Statement* st,
                                  const ResolvedConds* where, uint8_t mask, const Cell* values,
                                  int first_unique) {
    Cursor* cursor = table_start(tree);
    int conflict = -1;
    bool matched = false;
    while (!cursor->end_of_table) {
        const char* rows[1] = { cursor_value(cursor) };
        if (where_matches(st, where, tabs, rows)) {
            if (matched) { conflict = first_unique; break; }
            matched = true;
        } else if (conflict < 0) conflict = unique_conflict(tabs[0], mask, rows[0], values);
        if (matched && conflict >= 0) break;
        cursor_advance(cursor);
    }
    free(cursor);
    return matched ? conflict : -1;
}

static void exec_update(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    TableCatalogEntry* tabs[1] = { e };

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
    ResolvedConds rc;
    if (!resolve_conds(&st->where, tabs, NULL, 1, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

    long n = 0;
    Table t; db_table_handle(db, e, &t);
    if (updated_unique) {
        int conflict = update_unique_conflict(&t, tabs, st, &rc, updated_unique, values, first_unique);
        if (conflict >= 0) { print_unique_error(e, conflict); return; }
    }
    Cursor* c = table_start(&t);
    bool implicit_transaction = false;
    if (uses_null && !table_has_null_bitmap(e)) {
        while (!c->end_of_table) {
            const char* rows[1] = { cursor_value(c) };
            if (where_matches(st, &rc, tabs, rows)) break;
            cursor_advance(c);
        }
        if (!c->end_of_table) {
            free(c);
            if (!db_enable_null_storage(db, e, &implicit_transaction, err, sizeof err)) {
                printf("Error: %s\n", err); return;
            }
            db_table_handle(db, e, &t);
            c = table_start(&t);
        }
    }
    while (!c->end_of_table) {
        char* row = cursor_value(c);
        const char* rows[1] = { row };
        if (where_matches(st, &rc, tabs, rows)) {
            for (uint32_t i = 0; i < st->nsets; i++)
                if (idx[i] >= 0) put_value(e, row, idx[i], &st->set_vals[i]);
            n++;
        }
        cursor_advance(c);
    }
    free(c);
    if (finish_write(db, implicit_transaction))
        printf("%ld row%s updated.\n", n, n == 1 ? "" : "s");
}

static void exec_delete(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    TableCatalogEntry* tabs[1] = { e };
    ResolvedConds rc;
    if (!resolve_conds(&st->where, tabs, NULL, 1, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

    size_t cap = 64, n = 0;
    int64_t* keys = malloc(cap * sizeof *keys);
    Table t; db_table_handle(db, e, &t);
    Cursor* c = table_start(&t);
    while (!c->end_of_table) {
        const char* rows[1] = { cursor_value(c) };
        if (where_matches(st, &rc, tabs, rows)) {
            if (n == cap) { cap *= 2; keys = realloc(keys, cap * sizeof *keys); }
            keys[n++] = cursor_key(c);
        }
        cursor_advance(c);
    }
    free(c);
    for (size_t i = 0; i < n; i++) table_delete(&t, keys[i]);
    free(keys);
    db_autocommit(db);
    printf("%zu row%s deleted.\n", n, n == 1 ? "" : "s");
}

void execute_statement(Database* db, Statement* st) {
    char err[128];
    switch (st->type) {
        case ST_CREATE: exec_create(db, st); break;
        case ST_DROP: exec_drop(db, st); break;
        case ST_ALTER_RENAME: exec_rename(db, st); break;
        case ST_ALTER_ADD: exec_add_column(db, st); break;
        case ST_INSERT: exec_insert(db, st); break;
        case ST_SELECT: exec_select(db, st); break;
        case ST_UPDATE: exec_update(db, st); break;
        case ST_DELETE: exec_delete(db, st); break;
        case ST_BEGIN:    if (db_begin(db, err, sizeof err))    printf("Transaction started.\n");   else printf("Error: %s\n", err); break;
        case ST_COMMIT:   if (db_commit(db, err, sizeof err))   printf("Transaction committed.\n"); else printf("Error: %s\n", err); break;
        case ST_ROLLBACK: if (db_rollback(db, err, sizeof err)) printf("Transaction rolled back.\n"); else printf("Error: %s\n", err); break;
    }
}
