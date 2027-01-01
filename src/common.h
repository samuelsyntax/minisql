#ifndef MINISQL_COMMON_H
#define MINISQL_COMMON_H

#include <stdint.h>
#include <stdbool.h>

/* ---------- Storage-level constants ---------- */
#define PAGE_SIZE        4096
#define TABLE_MAX_PAGES  1024          /* in-memory page cache slots (4 MB DB) */
#define FILE_MAGIC       0x4D53514Cu   /* "MSQL"                               */

#define MAX_TABLES       8
#define MAX_COLUMNS      6
#define MAX_NAME_LEN     32
#define MAX_COL_NAME_LEN 16
#define MAX_TEXT_LEN     255

/* ---------- Column / schema types ---------- */
typedef enum {
    COL_INT  = 0,   /* 8-byte signed integer              */
    COL_TEXT = 1    /* fixed-width, NUL-padded byte array */
} ColumnType;

typedef struct {
    char        name[MAX_COL_NAME_LEN];
    ColumnType  type;
    uint32_t    size;    /* 8 for INT, N for TEXT(N)        */
    uint32_t    offset;  /* byte offset inside a row buffer */
} ColumnDef;

typedef struct {
    char       name[MAX_NAME_LEN];
    uint32_t   root_page;
    uint32_t   row_size;
    uint32_t   num_columns;
    uint64_t   next_rowid;   /* monotonically increasing hidden row id */
    ColumnDef  columns[MAX_COLUMNS];
    bool       in_use;
} TableCatalogEntry;

/* Page 0 of the database file: the master catalog / file header */
typedef struct {
    uint32_t           magic;
    uint32_t           num_tables;
    TableCatalogEntry  tables[MAX_TABLES];
} FileHeader;

#endif
