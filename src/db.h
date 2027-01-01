#ifndef MINISQL_DB_H
#define MINISQL_DB_H

#include <stddef.h>
#include "common.h"
#include "pager.h"
#include "btree.h"

typedef struct {
    char        filename[256];
    char        journal_path[300];
    Pager*      pager;
    FileHeader* header;          /* lives inside page 0 of the pager */
    bool        in_transaction;
} Database;

Database*          db_open(const char* filename);
void               db_close(Database* db);

TableCatalogEntry* db_find_table(Database* db, const char* name);
TableCatalogEntry* db_create_table(Database* db, const char* name,
                                   const ColumnDef* cols, uint32_t ncols, uint8_t not_null,
                                   uint8_t unique, bool has_defaults, char* err, size_t errlen);
uint8_t            db_unique_columns(const Database* db, const TableCatalogEntry* table);
void               db_drop_table(Database* db, TableCatalogEntry* table);
bool               db_enable_null_storage(Database* db, TableCatalogEntry* table,
                                           bool* implicit_transaction, char* err, size_t errlen);
bool               db_add_column(Database* db, TableCatalogEntry* table, ColumnDef column,
                                  bool not_null, const char* default_bytes,
                                  bool* implicit_transaction, char* err, size_t errlen);
void               db_table_handle(Database* db, TableCatalogEntry* e, Table* out);
int                db_column_index(const TableCatalogEntry* e, const char* col);

/* transactions (rollback-journal style) */
bool               db_begin(Database* db, char* err, size_t errlen);
bool               db_commit(Database* db, char* err, size_t errlen);
bool               db_rollback(Database* db, char* err, size_t errlen);
void               db_autocommit(Database* db);   /* flush if not in a transaction */

#endif
