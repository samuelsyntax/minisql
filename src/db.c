/*
 * db.c - database file management: catalog (schema) and transactions.
 *
 * Page 0 holds the FileHeader (magic number + table catalog).
 * Transactions use a ROLLBACK JOURNAL, the same idea SQLite uses:
 *   BEGIN     -> flush everything, copy the db file to "<db>-journal"
 *   (changes) -> stay in the in-memory page cache only
 *   COMMIT    -> flush cached pages to disk, delete the journal
 *   ROLLBACK  -> throw the cache away, restore the file from the journal
 * If the program crashes mid-transaction the journal is still on disk, and
 * db_open() "hot-recovers" by restoring it, so partial work never survives.
 */
#include "db.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#define fsync _commit
#endif

static void seterr(char* err, size_t n, const char* msg) {
    if (err && n) { strncpy(err, msg, n - 1); err[n - 1] = '\0'; }
}

static bool copy_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return false;
    FILE* out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[8192]; size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    if (ferror(in) || fflush(out) != 0 || fsync(fileno(out)) != 0) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    return ok;
}

static void load_header(Database* db) {
    db->header = (FileHeader*)pager_get_page(db->pager, 0);
    if (db->header->magic != FILE_MAGIC) {      /* brand-new database */
        memset(db->header, 0, PAGE_SIZE);
        db->header->magic = FILE_MAGIC;
    }
    db->pager->free_pages = db->header->free_pages;
}

static bool check_file_format(const char* filename, bool journal, bool recovering) {
    FILE* file = fopen(filename, "rb");
    if (!file) {
        if (errno == ENOENT) return true;
        fprintf(stderr, "Error: cannot read '%s': %s\n", filename, strerror(errno));
        return false;
    }
    uint32_t magic = 0;
    size_t bytes = fread(&magic, 1, sizeof magic, file);
    bool read_error = ferror(file);
    bool valid = bytes == sizeof magic && magic == FILE_MAGIC;
    if (journal && valid) {
        long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
        valid = length > 0 && length % PAGE_SIZE == 0 && length <= (long)TABLE_MAX_PAGES * PAGE_SIZE;
    } else if (!journal) {
        const uint32_t expected = FILE_MAGIC;
        if (!bytes || (recovering && bytes < sizeof magic && memcmp(&magic, &expected, bytes) == 0))
            valid = true;
    }
    fclose(file);
    if (!read_error && valid) return true;
    fprintf(stderr, "Error: '%s' is not a readable MiniSQL database file\n", filename);
    return false;
}

Database* db_open(const char* filename) {
    Database* db = calloc(1, sizeof(Database));
    if (!db) { fprintf(stderr, "Error: not enough memory to open database\n"); return NULL; }
    if (strlen(filename) >= sizeof db->filename) {
        fprintf(stderr, "Error: database filename is too long\n");
        free(db);
        return NULL;
    }
    snprintf(db->filename, sizeof db->filename, "%s", filename);
    snprintf(db->journal_path, sizeof db->journal_path, "%s-journal", filename);
    bool recovering = access(db->journal_path, F_OK) == 0;
    if (!check_file_format(db->journal_path, true, false) || !check_file_format(filename, false, recovering)) {
        free(db);
        return NULL;
    }

    /* hot-journal recovery: an old journal means a transaction never committed */
    if (recovering) {
        if (!copy_file(db->journal_path, db->filename) || remove(db->journal_path) != 0) {
            fprintf(stderr, "Error: could not recover '%s' from its journal\n", filename);
            free(db);
            return NULL;
        }
        printf("Recovered database from an unfinished transaction.\n");
    }
    db->pager = pager_open(filename);
    load_header(db);
    db->in_transaction = false;
    return db;
}

void db_close(Database* db) {
    if (db->in_transaction) {
        char err[64];
        if (!db_rollback(db, err, sizeof err)) {
            fprintf(stderr, "Error: %s\n", err);
            pager_discard(db->pager);
            free(db);
            return;
        }
        printf("Open transaction rolled back on exit.\n");
    }
    pager_close(db->pager);
    free(db);
}

/* ---------- catalog ---------- */
TableCatalogEntry* db_find_table(Database* db, const char* name) {
    for (uint32_t i = 0; i < MAX_TABLES; i++) {
        TableCatalogEntry* e = &db->header->tables[i];
        if (e->in_use && strcasecmp(e->name, name) == 0) return e;
    }
    return NULL;
}

int db_column_index(const TableCatalogEntry* e, const char* col) {
    for (uint32_t i = 0; i < e->num_columns; i++)
        if (strcasecmp(e->columns[i].name, col) == 0) return (int)i;
    return -1;
}

TableCatalogEntry* db_create_table(Database* db, const char* name, const ColumnDef* cols, uint32_t ncols,
                                   uint8_t not_null, uint8_t unique, bool has_defaults, char* err, size_t errlen) {
    if (db_find_table(db, name)) { seterr(err, errlen, "table already exists"); return NULL; }
    if (ncols == 0 || ncols > MAX_COLUMNS) { seterr(err, errlen, "invalid number of columns (max 6)"); return NULL; }
    TableCatalogEntry* slot = NULL;
    for (uint32_t i = 0; i < MAX_TABLES; i++)
        if (!db->header->tables[i].in_use) { slot = &db->header->tables[i]; break; }
    if (!slot) { seterr(err, errlen, "maximum number of tables reached (8)"); return NULL; }
    if (pager_available_pages(db->pager) < 1u + has_defaults) {
        seterr(err, errlen, "database is full");
        return NULL;
    }

    memset(slot, 0, sizeof *slot);
    snprintf(slot->name, sizeof slot->name, "%s", name);
    uint32_t off = 0;
    for (uint32_t i = 0; i < ncols; i++) {
        slot->columns[i] = cols[i];
        slot->columns[i].offset = off;
        off += cols[i].size;
    }
    slot->num_columns = ncols;
    slot->row_size = off + 1;                    /* packed column data followed by the NULL bitmap */
    slot->next_rowid = 1;
    slot->not_null = not_null;
    slot->root_page = btree_create_root(db->pager);
    if (has_defaults) slot->defaults_page = (uint16_t)pager_allocate_page(db->pager);
    slot->in_use = true;
    db->header->unique_columns[slot - db->header->tables] = unique;
    db->header->num_tables++;
    return slot;
}

uint8_t db_unique_columns(const Database* db, const TableCatalogEntry* table) {
    return db->header->unique_columns[table - db->header->tables];
}

void db_table_handle(Database* db, TableCatalogEntry* e, Table* out) {
    table_init(out, db->pager, e->root_page, e->row_size);
}

void db_drop_table(Database* db, TableCatalogEntry* entry) {
    Table table;
    db_table_handle(db, entry, &table);
    btree_release(&table);
    if (entry->defaults_page) pager_release_page(db->pager, entry->defaults_page);
    db->header->unique_columns[entry - db->header->tables] = 0;
    memset(entry, 0, sizeof *entry);
    db->header->num_tables--;
}

static void repack_row(char* bytes, const TableCatalogEntry* entry, const TableCatalogEntry* layout,
                       const char* row, const char* new_default) {
    uint32_t payload = table_payload_size(entry);
    uint8_t nulls = 0;
    if (row) {
        memcpy(bytes, row, payload);
        if (table_has_null_bitmap(entry)) nulls = (uint8_t)row[payload];
    } else {
        memset(bytes, 0, payload);
        nulls = (uint8_t)((1u << entry->num_columns) - 1);
    }
    if (layout->num_columns > entry->num_columns) {
        uint32_t width = layout->columns[entry->num_columns].size;
        if (new_default) memcpy(bytes + payload, new_default, width);
        else {
            memset(bytes + payload, 0, width);
            nulls |= (uint8_t)(1u << entry->num_columns);
        }
    }
    bytes[layout->row_size - 1] = (char)nulls;
}

static bool rewrite_table(Database* db, TableCatalogEntry* entry, TableCatalogEntry* layout,
                          const char* new_default, bool* implicit_transaction, char* err, size_t errlen) {
    *implicit_transaction = false;
    Table old;
    db_table_handle(db, entry, &old);
    uint32_t nrows = 0;
    Cursor* cursor = table_start(&old);
    while (!cursor->end_of_table) { nrows++; cursor_advance(cursor); }
    free(cursor);
    if (nrows && layout->num_columns > entry->num_columns && !new_default &&
        (layout->not_null & (1u << entry->num_columns))) {
        seterr(err, errlen, "cannot add a NOT NULL column with a NULL default to a nonempty table");
        return false;
    }
    bool allocate_default_page = new_default && !entry->defaults_page;
    uint32_t needed = btree_sorted_page_budget(layout->row_size, nrows) + allocate_default_page;
    if (needed > pager_available_pages(db->pager)) {
        seterr(err, errlen, "not enough free pages to rewrite the table");
        return false;
    }

    if (!db->in_transaction) {
        if (!db_begin(db, err, errlen)) return false;
        *implicit_transaction = true;
    }

    Table replacement;
    uint32_t root = btree_create_root(db->pager);
    table_init(&replacement, db->pager, root, layout->row_size);
    char bytes[MAX_ROW_SIZE];
    cursor = table_start(&old);
    while (!cursor->end_of_table) {
        repack_row(bytes, entry, layout, cursor_value(cursor), new_default);
        if (!table_insert(&replacement, cursor_key(cursor), bytes)) {
            free(cursor);
            btree_release(&replacement);
            if (*implicit_transaction && !db_rollback(db, err, errlen)) return false;
            seterr(err, errlen, "duplicate row ID while rewriting the table");
            return false;
        }
        cursor_advance(cursor);
    }
    free(cursor);

    if (entry->defaults_page || allocate_default_page) {
        const char* old_defaults = entry->defaults_page ? pager_get_page(db->pager, entry->defaults_page) : NULL;
        repack_row(bytes, entry, layout, old_defaults, new_default);
        if (allocate_default_page) layout->defaults_page = (uint16_t)pager_allocate_page(db->pager);
        memcpy(pager_get_page(db->pager, layout->defaults_page), bytes, layout->row_size);
    }
    layout->root_page = root;
    *entry = *layout;
    btree_release(&old);
    return true;
}

bool db_enable_null_storage(Database* db, TableCatalogEntry* entry, bool* implicit_transaction,
                            char* err, size_t errlen) {
    *implicit_transaction = false;
    if (table_has_null_bitmap(entry)) return true;
    TableCatalogEntry layout = *entry;
    layout.row_size++;
    return rewrite_table(db, entry, &layout, NULL, implicit_transaction, err, errlen);
}

bool db_add_column(Database* db, TableCatalogEntry* entry, ColumnDef column, bool not_null,
                   const char* default_bytes, bool* implicit_transaction, char* err, size_t errlen) {
    if (entry->num_columns == MAX_COLUMNS) { seterr(err, errlen, "too many columns (max 6)"); return false; }
    if (db_column_index(entry, column.name) >= 0) { seterr(err, errlen, "duplicate column name"); return false; }
    TableCatalogEntry layout = *entry;
    column.offset = table_payload_size(entry);
    if (not_null) layout.not_null |= (uint8_t)(1u << layout.num_columns);
    layout.columns[layout.num_columns++] = column;
    layout.row_size = column.offset + column.size + 1;
    return rewrite_table(db, entry, &layout, default_bytes, implicit_transaction, err, errlen);
}

/* ---------- transactions ---------- */
void db_autocommit(Database* db) {
    if (!db->in_transaction) pager_flush_all(db->pager);
}

bool db_begin(Database* db, char* err, size_t errlen) {
    if (db->in_transaction) { seterr(err, errlen, "a transaction is already active"); return false; }
    pager_flush_all(db->pager);
    char temporary[sizeof db->journal_path + sizeof ".tmp"];
    snprintf(temporary, sizeof temporary, "%s.tmp", db->journal_path);
    // Publish the snapshot only after all its pages have been copied and synced.
    if (!copy_file(db->filename, temporary) || rename(temporary, db->journal_path) != 0) {
        remove(temporary);
        seterr(err, errlen, "could not create journal file");
        return false;
    }
    db->in_transaction = true;
    return true;
}

bool db_commit(Database* db, char* err, size_t errlen) {
    if (!db->in_transaction) { seterr(err, errlen, "no active transaction"); return false; }
    pager_flush_all(db->pager);
    if (remove(db->journal_path) != 0) { seterr(err, errlen, "could not remove journal file"); return false; }
    db->in_transaction = false;
    return true;
}

bool db_rollback(Database* db, char* err, size_t errlen) {
    if (!db->in_transaction) { seterr(err, errlen, "no active transaction"); return false; }
    if (!copy_file(db->journal_path, db->filename)) {
        seterr(err, errlen, "could not restore journal"); return false;
    }
    pager_discard(db->pager);                        /* drop un-committed pages */
    db->pager = pager_open(db->filename);
    load_header(db);
    if (remove(db->journal_path) != 0) { seterr(err, errlen, "could not remove journal file"); return false; }
    db->in_transaction = false;
    return true;
}
