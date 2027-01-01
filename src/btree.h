#ifndef MINISQL_BTREE_H
#define MINISQL_BTREE_H

#include "common.h"
#include "pager.h"

/* A Table is a handle to ONE B+Tree (rows keyed by a hidden 64-bit rowid). */
typedef struct {
    Pager*   pager;
    uint32_t root_page_num;   /* never changes, even when the root splits */
    uint32_t row_size;        /* bytes of payload per row                 */
    uint32_t leaf_max_cells;  /* derived from row_size                    */
} Table;

typedef struct {
    Table*   table;
    uint32_t page_num;
    uint32_t cell_num;
    bool     end_of_table;
} Cursor;

uint32_t btree_create_root(Pager* pager);                 /* allocates an empty leaf root */
void     table_init(Table* t, Pager* p, uint32_t root, uint32_t row_size);
uint32_t btree_sorted_page_budget(uint32_t row_size, uint32_t nrows);
void     btree_release(Table* t);

Cursor*  table_start(Table* t);                           /* first row (caller frees)     */
Cursor*  table_find(Table* t, int64_t key);               /* position of key (caller frees)*/
void     cursor_advance(Cursor* c);
void*    cursor_value(Cursor* c);                         /* pointer to row bytes in page */
int64_t  cursor_key(Cursor* c);

bool     table_insert(Table* t, int64_t key, const void* row);   /* false on duplicate key */
bool     table_delete(Table* t, int64_t key);                    /* false if key not found */

#endif
