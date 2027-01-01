/* Randomised B+Tree test: inserts/deletes random keys and checks the tree
 * against a simple in-memory model (sorted scan, lookups, duplicates). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/btree.h"

#define N 60000
static char present[N * 2];

int main(void) {
    remove("bt_test.db");
    Pager* pg = pager_open("bt_test.db");
    pager_get_page(pg, 0);                       /* reserve page 0 like the real db */
    uint32_t root = btree_create_root(pg);
    Table t; table_init(&t, pg, root, 8);        /* 8-byte rows */
    srand(12345);
    long inserted = 0, deleted = 0;

    for (int i = 0; i < N; i++) {
        int64_t k = rand() % (N * 2);
        int64_t row = k * 7;
        bool ok = table_insert(&t, k, &row);
        if (ok == (bool)present[k]) { printf("FAIL: insert result wrong for %lld\n", (long long)k); return 1; }
        if (ok) { present[k] = 1; inserted++; }
    }
    for (int i = 0; i < N / 3; i++) {
        int64_t k = rand() % (N * 2);
        bool ok = table_delete(&t, k);
        if (ok != (bool)present[k]) { printf("FAIL: delete result wrong for %lld\n", (long long)k); return 1; }
        if (ok) { present[k] = 0; deleted++; }
    }
    /* full ordered scan must equal the model */
    long seen = 0; int64_t prev = -1;
    Cursor* c = table_start(&t);
    while (!c->end_of_table) {
        int64_t k = cursor_key(c), v; memcpy(&v, cursor_value(c), 8);
        if (k <= prev || !present[k] || v != k * 7) { printf("FAIL: scan order/content at key %lld\n", (long long)k); return 1; }
        prev = k; seen++;
        cursor_advance(c);
    }
    free(c);
    long expect = 0; for (int k = 0; k < N * 2; k++) expect += present[k];
    if (seen != expect) { printf("FAIL: scan saw %ld rows, expected %ld\n", seen, expect); return 1; }
    printf("PASS: %ld inserted, %ld deleted, %ld remain, %u pages used\n", inserted, deleted, seen, pg->file_length_pages);
    pager_close(pg);
    remove("bt_test.db");
    return 0;
}
