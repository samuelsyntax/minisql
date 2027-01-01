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

static bool resolve(const ColRef* r, TableCatalogEntry** tabs, int ntabs, Resolved* out, char* err, size_t el) {
    for (int t = 0; t < ntabs; t++) {
        if (r->has_table && strcasecmp(r->table, tabs[t]->name) != 0) continue;
        int idx = db_column_index(tabs[t], r->col);
        if (idx >= 0) { out->t = t; out->c = idx; return true; }
    }
    if (r->has_table) snprintf(err, el, "no such column: %s.%s", r->table, r->col);
    else              snprintf(err, el, "no such column: %s", r->col);
    return false;
}

static int64_t get_int(const TableCatalogEntry* e, const char* row, int c) {
    int64_t v; memcpy(&v, row + e->columns[c].offset, sizeof v); return v;
}

static void put_value(const TableCatalogEntry* e, char* row, int c, const Value* v) {
    const ColumnDef* col = &e->columns[c];
    if (col->type == COL_INT) memcpy(row + col->offset, &v->i, sizeof(int64_t));
    else { memset(row + col->offset, 0, col->size); memcpy(row + col->offset, v->s, strlen(v->s)); }
}

static bool check_value(const TableCatalogEntry* e, int c, const Value* v, char* err, size_t el) {
    const ColumnDef* col = &e->columns[c];
    if (col->type == COL_INT && !v->is_int) { snprintf(err, el, "column '%s' expects an INT value", col->name); return false; }
    if (col->type == COL_TEXT && v->is_int) { snprintf(err, el, "column '%s' expects a 'text' value", col->name); return false; }
    if (col->type == COL_TEXT && strlen(v->s) > col->size) {
        snprintf(err, el, "value too long for column '%s' (max %u characters)", col->name, col->size); return false;
    }
    return true;
}

/* ---------- WHERE evaluation ---------- */
typedef struct { Resolved r[MAX_CONDS]; } ResolvedConds;

static bool resolve_conds(const Statement* st, TableCatalogEntry** tabs, int ntabs,
                          ResolvedConds* rc, char* err, size_t el) {
    for (uint32_t i = 0; i < st->nconds; i++) {
        if (!resolve(&st->conds[i].left, tabs, ntabs, &rc->r[i], err, el)) return false;
        if (!check_value(tabs[rc->r[i].t], rc->r[i].c, &st->conds[i].rhs, err, el)) {
            /* a literal longer than the column is legal in a comparison; only type matters */
            const ColumnDef* col = &tabs[rc->r[i].t]->columns[rc->r[i].c];
            bool type_ok = (col->type == COL_INT) == st->conds[i].rhs.is_int;
            if (!type_ok) return false;
        }
    }
    return true;
}

static bool cond_matches(TableCatalogEntry** tabs, const char** rows, const Condition* cd, Resolved r) {
    const TableCatalogEntry* e = tabs[r.t];
    const ColumnDef* col = &e->columns[r.c];
    int cmp;
    if (col->type == COL_INT) {
        int64_t a = get_int(e, rows[r.t], r.c), b = cd->rhs.i;
        cmp = (a > b) - (a < b);
    } else {
        const char* a = rows[r.t] + col->offset;
        cmp = strncmp(a, cd->rhs.s, col->size);
        if (cmp == 0 && strlen(cd->rhs.s) > col->size) cmp = -1;
    }
    switch (cd->op) {
        case OP_EQ: return cmp == 0;  case OP_NE: return cmp != 0;
        case OP_LT: return cmp < 0;   case OP_GT: return cmp > 0;
        case OP_LE: return cmp <= 0;  default:    return cmp >= 0;
    }
}

static bool eval_where(const Statement* st, const ResolvedConds* rc, TableCatalogEntry** tabs,
                       const char** rows, int index) {
    WhereNode node = st->where_nodes[index];
    if (node.op == WHERE_CMP)
        return cond_matches(tabs, rows, &st->conds[node.left], rc->r[node.left]);
    bool left = eval_where(st, rc, tabs, rows, node.left);
    if (node.op == WHERE_AND) return left && eval_where(st, rc, tabs, rows, node.right);
    return left || eval_where(st, rc, tabs, rows, node.right);
}

static bool where_matches(const Statement* st, const ResolvedConds* rc, TableCatalogEntry** tabs, const char** rows) {
    return !st->nwhere || eval_where(st, rc, tabs, rows, st->where_root);
}

static int compare_cells(const TableCatalogEntry* left_table, const char* left_row, int left_column,
                         const TableCatalogEntry* right_table, const char* right_row, int right_column) {
    const ColumnDef* left = &left_table->columns[left_column];
    const ColumnDef* right = &right_table->columns[right_column];
    if (left->type == COL_INT) {
        int64_t a = get_int(left_table, left_row, left_column);
        int64_t b = get_int(right_table, right_row, right_column);
        return (a > b) - (a < b);
    }

    const char* a = left_row + left->offset;
    const char* b = right_row + right->offset;
    size_t common = left->size < right->size ? left->size : right->size;
    int cmp = strncmp(a, b, common);
    if (cmp || left->size == right->size || memchr(a, '\0', common)) return cmp;
    if (left->size < right->size) return -(b[common] != '\0');
    return a[common] != '\0';
}

/* ---------- printing ---------- */
static void print_cell(const TableCatalogEntry* e, const char* row, int c) {
    const ColumnDef* col = &e->columns[c];
    if (col->type == COL_INT) printf("%lld", (long long)get_int(e, row, c));
    else {
        size_t n = 0;
        while (n < col->size && row[col->offset + n]) n++;
        printf("%.*s", (int)n, row + col->offset);
    }
}

static void print_row(TableCatalogEntry** tabs, const Resolved* cols, int ncols, const char* const* rows) {
    for (int i = 0; i < ncols; i++) {
        if (i) printf(" | ");
        print_cell(tabs[cols[i].t], rows[cols[i].t], cols[i].c);
    }
    printf("\n");
}

typedef struct { Resolved column; bool descending; } SortKey;

typedef struct {
    TableCatalogEntry** tabs;
    const SortKey* keys;
    uint32_t nkeys;
} ResultOrder;

typedef struct {
    const char* rows[2];
    const ResultOrder* order;
    size_t sequence;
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
    buffer->rows[buffer->size] = (ResultRow){ { rows[0], rows[1] }, order, buffer->size };
    buffer->size++;
    return true;
}

static int compare_keys(const ResultRow* a, const ResultRow* b) {
    const ResultOrder* order = a->order;
    for (uint32_t i = 0; i < order->nkeys; i++) {
        SortKey key = order->keys[i];
        Resolved col = key.column;
        const TableCatalogEntry* table = order->tabs[col.t];
        int cmp = compare_cells(table, a->rows[col.t], col.c, table, b->rows[col.t], col.c);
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

static void deduplicate_results(ResultBuffer* buffer, ResultOrder* order, const Resolved* cols, int ncols) {
    SortKey keys[MAX_RESULT_COLUMNS];
    for (int i = 0; i < ncols; i++) keys[i] = (SortKey){ cols[i], false };
    ResultOrder saved = *order;
    order->keys = keys;
    order->nkeys = (uint32_t)ncols;
    sort_results(buffer);

    size_t unique = 0;
    for (size_t i = 0; i < buffer->size; i++) {
        if (!unique || compare_keys(&buffer->rows[unique - 1], &buffer->rows[i]) != 0)
            buffer->rows[unique++] = buffer->rows[i];
    }
    buffer->size = unique;
    *order = saved;
}

/* ---------- statements ---------- */
static void exec_create(Database* db, Statement* st) {
    char err[128];
    if (db_create_table(db, st->table, st->new_cols, st->new_ncols, err, sizeof err)) {
        db_autocommit(db);
        printf("Table '%s' created.\n", st->table);
    } else printf("Error: %s\n", err);
}

static void exec_insert(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    if (st->nvalues != e->num_columns) {
        printf("Error: table '%s' has %u columns but %u values were supplied\n", e->name, e->num_columns, st->nvalues);
        return;
    }
    char* row = calloc(1, e->row_size);
    for (uint32_t i = 0; i < e->num_columns; i++) {
        if (!check_value(e, (int)i, &st->values[i], err, sizeof err)) { printf("Error: %s\n", err); free(row); return; }
        put_value(e, row, (int)i, &st->values[i]);
    }
    Table t; db_table_handle(db, e, &t);
    if (!table_insert(&t, (int64_t)e->next_rowid, row)) printf("Error: duplicate row id\n");
    else { e->next_rowid++; db_autocommit(db); printf("1 row inserted.\n"); }
    free(row);
}

static void exec_select(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* tabs[2];
    int ntabs = 1;
    tabs[0] = db_find_table(db, st->table);
    if (!tabs[0]) { printf("Error: no such table: %s\n", st->table); return; }
    if (st->has_join) {
        tabs[1] = db_find_table(db, st->join_table);
        if (!tabs[1]) { printf("Error: no such table: %s\n", st->join_table); return; }
        ntabs = 2;
    }

    /* work out which columns to print */
    Resolved out[MAX_RESULT_COLUMNS]; int nout = 0;
    if (st->select_star) {
        for (int t = 0; t < ntabs; t++)
            for (uint32_t c = 0; c < tabs[t]->num_columns; c++) { out[nout].t = t; out[nout].c = (int)c; nout++; }
    } else if (!st->select_count) {
        for (uint32_t i = 0; i < st->nselect; i++)
            if (!resolve(&st->select_cols[i], tabs, ntabs, &out[nout++], err, sizeof err)) { printf("Error: %s\n", err); return; }
    }

    Resolved jl = {0, 0}, jr = {0, 0};
    if (st->has_join) {
        if (!resolve(&st->on_left, tabs, ntabs, &jl, err, sizeof err) ||
            !resolve(&st->on_right, tabs, ntabs, &jr, err, sizeof err)) { printf("Error: %s\n", err); return; }
        if (jl.t == jr.t) { printf("Error: JOIN ... ON must compare a column from each table\n"); return; }
        if (tabs[jl.t]->columns[jl.c].type != tabs[jr.t]->columns[jr.c].type) {
            printf("Error: JOIN columns have different types\n"); return;
        }
    }
    ResolvedConds rc;
    if (!resolve_conds(st, tabs, ntabs, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

    SortKey keys[MAX_RESULT_COLUMNS];
    for (uint32_t i = 0; i < st->norder; i++) {
        const OrderTerm* term = &st->order[i];
        Resolved column = {0};
        if (term->position) {
            int nresult = st->select_count ? 1 : nout;
            if (term->position > nresult) {
                printf("Error: ORDER BY position is outside the result columns\n");
                return;
            }
            if (!st->select_count) column = out[term->position - 1];
        } else if (!resolve(&term->column, tabs, ntabs, &column, err, sizeof err)) {
            printf("Error: %s\n", err);
            return;
        }
        keys[i] = (SortKey){ column, term->descending };
    }

    if (!st->select_count) {
        for (int i = 0; i < nout; i++) {
            const char* nm = tabs[out[i].t]->columns[out[i].c].name;
            if (ntabs == 2 && st->select_star) printf("%s%s.%s", i ? " | " : "", tabs[out[i].t]->name, nm);
            else printf("%s%s", i ? " | " : "", nm);
        }
        printf("\n");
        for (int i = 0; i < nout; i++) printf("%s--------", i ? "-+-" : "");
        printf("\n");
    }

    uint64_t limit = st->has_limit && st->limit >= 0 ? (uint64_t)st->limit : UINT64_MAX;
    uint64_t skip = st->offset;
    uint64_t count = 0;
    bool buffered = !st->select_count && (st->norder || st->select_distinct);
    bool count_visible = limit && !skip;
    if (st->select_count && !count_visible) return;

    ResultOrder order = { tabs, keys, st->norder };
    ResultBuffer results = {0};
    bool ok = true;
    Table t0; db_table_handle(db, tabs[0], &t0);
    Table t1;
    if (st->has_join) db_table_handle(db, tabs[1], &t1);
    Cursor* c0 = table_start(&t0);
    while (ok && limit && !c0->end_of_table && (buffered || st->select_count || count < limit)) {
        const char* rows[2] = { cursor_value(c0), NULL };
        Cursor* c1 = st->has_join ? table_start(&t1) : NULL;
        while (!c1 || !c1->end_of_table) {
            bool joined = true;
            if (c1) {
                rows[1] = cursor_value(c1);
                joined = compare_cells(tabs[jl.t], rows[jl.t], jl.c, tabs[jr.t], rows[jr.t], jr.c) == 0;
            }
            if (joined && where_matches(st, &rc, tabs, rows)) {
                if (st->select_count) count++;
                else if (buffered) ok = append_result(&results, rows, &order);
                else if (skip) skip--;
                else {
                    print_row(tabs, out, nout, rows);
                    count++;
                }
            }
            if (!c1 || !ok || (!buffered && !st->select_count && count == limit)) break;
            cursor_advance(c1);
        }
        free(c1);
        cursor_advance(c0);
    }
    free(c0);

    if (!ok) {
        printf("Error: not enough memory to buffer query results\n");
    } else if (st->select_count) {
        printf("COUNT(*)\n--------\n%llu\n", (unsigned long long)count);
    } else {
        if (buffered) {
            if (st->select_distinct) deduplicate_results(&results, &order, out, nout);
            sort_results(&results);
            for (uint64_t i = skip; i < results.size && count < limit; i++, count++)
                print_row(tabs, out, nout, results.rows[i].rows);
        }
        printf("(%llu row%s)\n", (unsigned long long)count, count == 1 ? "" : "s");
    }
    free(results.rows);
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
        if (!check_value(e, idx[i], &st->set_vals[i], err, sizeof err)) { printf("Error: %s\n", err); return; }
    }
    ResolvedConds rc;
    if (!resolve_conds(st, tabs, 1, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

    long n = 0;
    Table t; db_table_handle(db, e, &t);
    Cursor* c = table_start(&t);
    while (!c->end_of_table) {
        char* row = cursor_value(c);
        const char* rows[1] = { row };
        if (where_matches(st, &rc, tabs, rows)) {
            for (uint32_t i = 0; i < st->nsets; i++) put_value(e, row, idx[i], &st->set_vals[i]);
            n++;
        }
        cursor_advance(c);
    }
    free(c);
    db_autocommit(db);
    printf("%ld row%s updated.\n", n, n == 1 ? "" : "s");
}

static void exec_delete(Database* db, Statement* st) {
    char err[128];
    TableCatalogEntry* e = db_find_table(db, st->table);
    if (!e) { printf("Error: no such table: %s\n", st->table); return; }
    TableCatalogEntry* tabs[1] = { e };
    ResolvedConds rc;
    if (!resolve_conds(st, tabs, 1, &rc, err, sizeof err)) { printf("Error: %s\n", err); return; }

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
        case ST_INSERT: exec_insert(db, st); break;
        case ST_SELECT: exec_select(db, st); break;
        case ST_UPDATE: exec_update(db, st); break;
        case ST_DELETE: exec_delete(db, st); break;
        case ST_BEGIN:    if (db_begin(db, err, sizeof err))    printf("Transaction started.\n");   else printf("Error: %s\n", err); break;
        case ST_COMMIT:   if (db_commit(db, err, sizeof err))   printf("Transaction committed.\n"); else printf("Error: %s\n", err); break;
        case ST_ROLLBACK: if (db_rollback(db, err, sizeof err)) printf("Transaction rolled back.\n"); else printf("Error: %s\n", err); break;
    }
}
