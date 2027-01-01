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
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fflush(out); fsync(fileno(out));
    fclose(in); fclose(out);
    return true;
}

static void load_header(Database* db) {
    db->header = (FileHeader*)pager_get_page(db->pager, 0);
    if (db->header->magic != FILE_MAGIC) {      /* brand-new database */
        memset(db->header, 0, PAGE_SIZE);
        db->header->magic = FILE_MAGIC;
    }
}

static bool check_file_format(const char* filename, bool allow_empty) {
    FILE* file = fopen(filename, "rb");
    if (!file) {
        if (errno == ENOENT) return true;
        fprintf(stderr, "Error: cannot read '%s': %s\n", filename, strerror(errno));
        return false;
    }
    uint32_t magic;
    size_t bytes = fread(&magic, 1, sizeof magic, file);
    bool read_error = ferror(file);
    fclose(file);
    if (!read_error && ((allow_empty && !bytes) || (bytes == sizeof magic && magic == FILE_MAGIC)))
        return true;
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
    if (!check_file_format(filename, true) || !check_file_format(db->journal_path, false)) {
        free(db);
        return NULL;
    }

    /* hot-journal recovery: an old journal means a transaction never committed */
    if (access(db->journal_path, F_OK) == 0) {
        if (copy_file(db->journal_path, db->filename)) {
            printf("Recovered database from an unfinished transaction.\n");
        }
        remove(db->journal_path);
    }
    db->pager = pager_open(filename);
    load_header(db);
    db->in_transaction = false;
    return db;
}

void db_close(Database* db) {
    if (db->in_transaction) {
        char err[64];
        db_rollback(db, err, sizeof err);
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

bool db_create_table(Database* db, const char* name, const ColumnDef* cols, uint32_t ncols,
                     char* err, size_t errlen) {
    if (db_find_table(db, name)) { seterr(err, errlen, "table already exists"); return false; }
    if (ncols == 0 || ncols > MAX_COLUMNS) { seterr(err, errlen, "invalid number of columns (max 6)"); return false; }
    TableCatalogEntry* slot = NULL;
    for (uint32_t i = 0; i < MAX_TABLES; i++)
        if (!db->header->tables[i].in_use) { slot = &db->header->tables[i]; break; }
    if (!slot) { seterr(err, errlen, "maximum number of tables reached (8)"); return false; }

    memset(slot, 0, sizeof *slot);
    snprintf(slot->name, sizeof slot->name, "%s", name);
    uint32_t off = 0;
    for (uint32_t i = 0; i < ncols; i++) {
        slot->columns[i] = cols[i];
        slot->columns[i].offset = off;
        off += cols[i].size;
    }
    slot->num_columns = ncols;
    slot->row_size = off;
    slot->next_rowid = 1;
    slot->root_page = btree_create_root(db->pager);
    slot->in_use = true;
    db->header->num_tables++;
    return true;
}

void db_table_handle(Database* db, TableCatalogEntry* e, Table* out) {
    table_init(out, db->pager, e->root_page, e->row_size);
}

/* ---------- transactions ---------- */
void db_autocommit(Database* db) {
    if (!db->in_transaction) pager_flush_all(db->pager);
}

bool db_begin(Database* db, char* err, size_t errlen) {
    if (db->in_transaction) { seterr(err, errlen, "a transaction is already active"); return false; }
    pager_flush_all(db->pager);
    if (!copy_file(db->filename, db->journal_path)) { seterr(err, errlen, "could not create journal file"); return false; }
    db->in_transaction = true;
    return true;
}

bool db_commit(Database* db, char* err, size_t errlen) {
    if (!db->in_transaction) { seterr(err, errlen, "no active transaction"); return false; }
    pager_flush_all(db->pager);
    remove(db->journal_path);
    db->in_transaction = false;
    return true;
}

bool db_rollback(Database* db, char* err, size_t errlen) {
    if (!db->in_transaction) { seterr(err, errlen, "no active transaction"); return false; }
    pager_discard(db->pager);                        /* drop un-committed pages */
    if (!copy_file(db->journal_path, db->filename)) {
        seterr(err, errlen, "could not restore journal"); return false;
    }
    remove(db->journal_path);
    db->pager = pager_open(db->filename);
    load_header(db);
    db->in_transaction = false;
    return true;
}
