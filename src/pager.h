#ifndef MINISQL_PAGER_H
#define MINISQL_PAGER_H

#include "common.h"

typedef struct {
    int       fd;
    uint32_t  file_length_pages;          /* pages currently known/allocated */
    void*     pages[TABLE_MAX_PAGES];     /* NULL until a page is loaded     */
    uint8_t*  free_pages;                 /* optional bitmap owned by page zero */
} Pager;

Pager*   pager_open(const char* filename);
void     pager_close(Pager* pager);          /* flush + close            */
void     pager_discard(Pager* pager);        /* close WITHOUT flushing   */
void*    pager_get_page(Pager* pager, uint32_t page_num);
uint32_t pager_allocate_page(Pager* pager);
void     pager_release_page(Pager* pager, uint32_t page_num);
uint32_t pager_available_pages(const Pager* pager);
void     pager_flush(Pager* pager, uint32_t page_num);
void     pager_flush_all(Pager* pager);

#endif
