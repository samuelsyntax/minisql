#ifndef MINISQL_COMMON_H
#define MINISQL_COMMON_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---------- Storage-level constants ---------- */
#define PAGE_SIZE        4096
#define TABLE_MAX_PAGES  1024          /* in-memory page cache slots (4 MB DB) */
#define FILE_MAGIC       0x4D53514Cu   /* "MSQL"                               */

#define MAX_TABLES       8
#define MAX_COLUMNS      6
#define MAX_NAME_LEN     32
#define MAX_COL_NAME_LEN 16
#define MAX_TEXT_LEN     255
#define MAX_ROW_SIZE     (MAX_COLUMNS * MAX_TEXT_LEN + 1)

/* ---------- Column / schema types ---------- */
typedef enum {
    COL_INT  = 0,   /* 8-byte signed integer              */
    COL_TEXT = 1,   /* fixed-width, NUL-padded byte array */
    COL_REAL = 2    /* 8-byte floating-point number */
} ColumnType;

typedef struct {
    char        name[MAX_COL_NAME_LEN];
    ColumnType  type;
    uint32_t    size;    /* 8 for INT and REAL, N for TEXT(N) */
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
    uint8_t    not_null;     /* column bitmask in the original catalog padding */
    uint16_t   defaults_page;
} TableCatalogEntry;

_Static_assert(sizeof(TableCatalogEntry) ==
               ((offsetof(TableCatalogEntry, in_use) + sizeof(bool) + _Alignof(TableCatalogEntry) - 1) /
                _Alignof(TableCatalogEntry)) * _Alignof(TableCatalogEntry),
               "Constraints must preserve the original catalog layout");
_Static_assert(MAX_COLUMNS <= 8, "The row bitmap stores up to eight columns");
_Static_assert(TABLE_MAX_PAGES <= UINT16_MAX, "A default-value page uses a 16-bit number");

/* Page 0 of the database file: the master catalog / file header */
typedef struct {
    uint32_t           magic;
    uint32_t           num_tables;
    TableCatalogEntry  tables[MAX_TABLES];
    uint8_t            free_pages[(TABLE_MAX_PAGES + 7) / 8];
    uint8_t            unique_columns[MAX_TABLES];
} FileHeader;

_Static_assert(sizeof(FileHeader) <= PAGE_SIZE, "The catalog must fit on page zero");

static inline uint32_t table_payload_size(const TableCatalogEntry* table) {
    const ColumnDef* last = &table->columns[table->num_columns - 1];
    return last->offset + last->size;
}

static inline bool table_has_null_bitmap(const TableCatalogEntry* table) {
    return table->row_size > table_payload_size(table);
}

static inline bool table_column_is_null(const TableCatalogEntry* table, const char* row, uint32_t col) {
    return !row || (table_has_null_bitmap(table) && ((uint8_t)row[table->row_size - 1] & (1u << col)));
}

#endif
