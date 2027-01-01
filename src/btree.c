/*
 * btree.c - B+Tree storage engine (the heart of the database).
 *
 * Every table is one B+Tree stored in 4 KB pages of the database file.
 *   - Leaf nodes hold (rowid, row-bytes) cells and are chained left->right
 *     so a full table scan is a simple walk along the leaf chain.
 *   - Internal nodes hold (child-page, max-key) pairs plus a right-most child
 *     and are used to route a lookup to the correct leaf in O(log n).
 *   - Full nodes split in two; the root page number never changes (on a root
 *     split the old root is copied to a new page and the root is rewritten).
 *
 * Page layout (all multi-byte values are stored with memcpy to avoid
 * unaligned access):
 *   common header : [0]=node type  [1]=is_root  [2..5]=parent page
 *   leaf header   : [6..9]=num_cells  [10..13]=next_leaf (0 = none)
 *   leaf cell     : 8-byte key + row_size bytes of value
 *   internal hdr  : [6..9]=num_keys   [10..13]=right_child
 *   internal cell : 4-byte child page + 8-byte key
 */
#include "btree.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define NODE_INTERNAL 0
#define NODE_LEAF     1

#define OFF_TYPE        0
#define OFF_ROOT        1
#define OFF_PARENT      2
#define OFF_NUM         6    /* num_cells (leaf) or num_keys (internal) */
#define OFF_LINK        10   /* next_leaf (leaf) or right_child (internal) */
#define HDR_SIZE        14

#define KEY_SIZE        8
#define ICELL_SIZE      12
#define INTERNAL_MAX    ((PAGE_SIZE - HDR_SIZE) / ICELL_SIZE)
#define INVALID_PAGE    0xFFFFFFFFu

/* ---------- raw field helpers ---------- */
static uint32_t rd32(const void* p, size_t off) { uint32_t v; memcpy(&v, (const char*)p + off, 4); return v; }
static void     wr32(void* p, size_t off, uint32_t v) { memcpy((char*)p + off, &v, 4); }
static int64_t  rd64(const void* p, size_t off) { int64_t v; memcpy(&v, (const char*)p + off, 8); return v; }
static void     wr64(void* p, size_t off, int64_t v) { memcpy((char*)p + off, &v, 8); }

static int      node_type(void* n)            { return ((uint8_t*)n)[OFF_TYPE]; }
static void     set_node_type(void* n, int t) { ((uint8_t*)n)[OFF_TYPE] = (uint8_t)t; }
static bool     is_root(void* n)              { return ((uint8_t*)n)[OFF_ROOT] != 0; }
static void     set_root(void* n, bool r)     { ((uint8_t*)n)[OFF_ROOT] = r ? 1 : 0; }
static uint32_t parent_of(void* n)            { return rd32(n, OFF_PARENT); }
static void     set_parent(void* n, uint32_t p){ wr32(n, OFF_PARENT, p); }

/* leaf accessors */
static uint32_t cell_size(Table* t)                 { return KEY_SIZE + t->row_size; }
static uint32_t leaf_n(void* n)                     { return rd32(n, OFF_NUM); }
static void     set_leaf_n(void* n, uint32_t v)     { wr32(n, OFF_NUM, v); }
static uint32_t leaf_next(void* n)                  { return rd32(n, OFF_LINK); }
static void     set_leaf_next(void* n, uint32_t v)  { wr32(n, OFF_LINK, v); }
static char*    leaf_cell(Table* t, void* n, uint32_t i) { return (char*)n + HDR_SIZE + i * cell_size(t); }
static int64_t  leaf_key(Table* t, void* n, uint32_t i)  { return rd64(leaf_cell(t, n, i), 0); }

/* internal accessors */
static uint32_t int_n(void* n)                      { return rd32(n, OFF_NUM); }
static void     set_int_n(void* n, uint32_t v)      { wr32(n, OFF_NUM, v); }
static uint32_t int_right(void* n)                  { return rd32(n, OFF_LINK); }
static void     set_int_right(void* n, uint32_t v)  { wr32(n, OFF_LINK, v); }
static char*    int_cell(void* n, uint32_t i)       { return (char*)n + HDR_SIZE + i * ICELL_SIZE; }
static uint32_t int_child(void* n, uint32_t i) {
    return (i == int_n(n)) ? int_right(n) : rd32(int_cell(n, i), 0);
}
static int64_t  int_key(void* n, uint32_t i)        { return rd64(int_cell(n, i), 4); }
static void     set_int_key(void* n, uint32_t i, int64_t k) { wr64(int_cell(n, i), 4, k); }

static void init_leaf(void* n) {
    memset(n, 0, HDR_SIZE);
    set_node_type(n, NODE_LEAF); set_root(n, false); set_leaf_n(n, 0); set_leaf_next(n, 0);
}
static void init_internal(void* n) {
    memset(n, 0, HDR_SIZE);
    set_node_type(n, NODE_INTERNAL); set_root(n, false); set_int_n(n, 0); set_int_right(n, INVALID_PAGE);
}

/* largest key stored under a node */
static int64_t node_max_key(Table* t, void* n) {
    if (node_type(n) == NODE_LEAF) {
        uint32_t c = leaf_n(n);
        return c ? leaf_key(t, n, c - 1) : INT64_MIN;
    }
    return node_max_key(t, pager_get_page(t->pager, int_right(n)));
}

/* ---------- setup ---------- */
void table_init(Table* t, Pager* p, uint32_t root, uint32_t row_size) {
    t->pager = p;
    t->root_page_num = root;
    t->row_size = row_size;
    t->leaf_max_cells = (PAGE_SIZE - HDR_SIZE) / (KEY_SIZE + row_size);
}

uint32_t btree_create_root(Pager* pager) {
    uint32_t pn = pager_allocate_page(pager);
    void* node = pager_get_page(pager, pn);
    init_leaf(node);
    set_root(node, true);
    return pn;
}

uint32_t btree_sorted_page_budget(uint32_t row_size, uint32_t nrows) {
    uint32_t leaf_capacity = (PAGE_SIZE - HDR_SIZE) / (KEY_SIZE + row_size);
    if (nrows <= leaf_capacity) return 1;

    /* Ascending inserts split the last leaf after every half leaf of new rows. */
    uint32_t left_at_split = (leaf_capacity + 2) / 2;
    uint32_t nodes = 2 + (nrows - leaf_capacity - 1) / left_at_split;
    uint32_t pages = nodes;
    const uint32_t min_children = INTERNAL_MAX / 2;
    while (nodes > INTERNAL_MAX + 1) {
        nodes = (nodes + min_children - 1) / min_children;
        pages += nodes;
    }
    return pages + 1;                         /* root */
}

static void release_node(Pager* pager, uint32_t page) {
    void* node = pager_get_page(pager, page);
    if (node_type(node) == NODE_INTERNAL) {
        for (uint32_t i = 0; i <= int_n(node); i++)
            release_node(pager, int_child(node, i));
    }
    pager_release_page(pager, page);
}

void btree_release(Table* table) {
    release_node(table->pager, table->root_page_num);
}

/* ---------- searching ---------- */
static uint32_t int_find_child(void* n, int64_t key) {
    uint32_t lo = 0, hi = int_n(n);
    while (lo != hi) {
        uint32_t mid = (lo + hi) / 2;
        if (int_key(n, mid) >= key) hi = mid; else lo = mid + 1;
    }
    return lo;
}

Cursor* table_find(Table* t, int64_t key) {
    uint32_t pn = t->root_page_num;
    for (;;) {
        void* node = pager_get_page(t->pager, pn);
        if (node_type(node) == NODE_LEAF) {
            Cursor* c = malloc(sizeof(Cursor));
            c->table = t; c->page_num = pn; c->end_of_table = false;
            uint32_t lo = 0, hi = leaf_n(node);
            while (lo != hi) {
                uint32_t mid = (lo + hi) / 2;
                int64_t k = leaf_key(t, node, mid);
                if (key == k) { lo = mid; break; }
                if (key < k) hi = mid; else lo = mid + 1;
            }
            c->cell_num = lo;
            return c;
        }
        pn = int_child(node, int_find_child(node, key));
    }
}

/* skip past empty / exhausted leaves following the sibling chain */
static void normalize(Cursor* c) {
    for (;;) {
        void* node = pager_get_page(c->table->pager, c->page_num);
        if (c->cell_num < leaf_n(node)) { c->end_of_table = false; return; }
        uint32_t nx = leaf_next(node);
        if (nx == 0) { c->end_of_table = true; return; }
        c->page_num = nx; c->cell_num = 0;
    }
}

Cursor* table_start(Table* t) {
    Cursor* c = table_find(t, INT64_MIN);
    c->cell_num = 0;
    normalize(c);
    return c;
}

void cursor_advance(Cursor* c) { c->cell_num++; normalize(c); }

void* cursor_value(Cursor* c) {
    void* node = pager_get_page(c->table->pager, c->page_num);
    return leaf_cell(c->table, node, c->cell_num) + KEY_SIZE;
}
int64_t cursor_key(Cursor* c) {
    void* node = pager_get_page(c->table->pager, c->page_num);
    return leaf_key(c->table, node, c->cell_num);
}

/* ---------- splitting / inserting ---------- */
static void create_new_root(Table* t, uint32_t right_page) {
    Pager* pg = t->pager;
    void* root  = pager_get_page(pg, t->root_page_num);
    void* right = pager_get_page(pg, right_page);
    uint32_t left_page = pager_allocate_page(pg);
    void* left = pager_get_page(pg, left_page);

    memcpy(left, root, PAGE_SIZE);          /* old root becomes the left child */
    set_root(left, false);

    if (node_type(left) == NODE_INTERNAL) {
        init_internal(right);               /* right is a fresh internal node  */
        for (uint32_t i = 0; i <= int_n(left); i++) {
            void* ch = pager_get_page(pg, int_child(left, i));
            set_parent(ch, left_page);
        }
    }

    int64_t left_max = node_max_key(t, left);
    init_internal(root);
    set_root(root, true);
    set_int_n(root, 1);
    wr32(int_cell(root, 0), 0, left_page);
    set_int_key(root, 0, left_max);
    set_int_right(root, right_page);
    set_parent(left, t->root_page_num);
    set_parent(right, t->root_page_num);
}

static void internal_insert(Table* t, uint32_t parent_page, uint32_t child_page);

static void update_internal_key(void* node, int64_t old_key, int64_t new_key) {
    uint32_t idx = int_find_child(node, old_key);
    if (idx < int_n(node)) set_int_key(node, idx, new_key);
}

static void internal_split_and_insert(Table* t, uint32_t parent_page, uint32_t child_page) {
    Pager* pg = t->pager;
    uint32_t old_page = parent_page;
    void* old = pager_get_page(pg, old_page);
    int64_t old_max = node_max_key(t, old);
    void* child = pager_get_page(pg, child_page);
    int64_t child_max = node_max_key(t, child);
    uint32_t new_page = pager_allocate_page(pg);
    bool splitting_root = is_root(old);
    void* parent;
    void* new_node = NULL;

    if (splitting_root) {
        create_new_root(t, new_page);
        parent = pager_get_page(pg, t->root_page_num);
        old_page = int_child(parent, 0);
        old = pager_get_page(pg, old_page);
    } else {
        parent = pager_get_page(pg, parent_of(old));
        new_node = pager_get_page(pg, new_page);
        init_internal(new_node);
    }

    uint32_t cur_page = int_right(old);
    void* cur = pager_get_page(pg, cur_page);
    internal_insert(t, new_page, cur_page);
    set_parent(cur, new_page);
    set_int_right(old, INVALID_PAGE);

    for (int i = INTERNAL_MAX - 1; i > INTERNAL_MAX / 2; i--) {
        cur_page = rd32(int_cell(old, i), 0);
        cur = pager_get_page(pg, cur_page);
        internal_insert(t, new_page, cur_page);
        set_parent(cur, new_page);
        set_int_n(old, int_n(old) - 1);
    }
    /* the highest remaining child becomes the right child of the old node */
    set_int_right(old, rd32(int_cell(old, int_n(old) - 1), 0));
    set_int_n(old, int_n(old) - 1);

    int64_t max_after = node_max_key(t, old);
    uint32_t dest = child_max < max_after ? old_page : new_page;
    internal_insert(t, dest, child_page);
    set_parent(child, dest);

    update_internal_key(parent, old_max, node_max_key(t, old));

    if (!splitting_root) {
        internal_insert(t, parent_of(old), new_page);
        set_parent(new_node, parent_of(old));
    }
}

static void internal_insert(Table* t, uint32_t parent_page, uint32_t child_page) {
    Pager* pg = t->pager;
    void* parent = pager_get_page(pg, parent_page);
    void* child  = pager_get_page(pg, child_page);
    int64_t child_max = node_max_key(t, child);
    uint32_t index = int_find_child(parent, child_max);
    uint32_t orig = int_n(parent);

    if (orig >= INTERNAL_MAX) { internal_split_and_insert(t, parent_page, child_page); return; }

    uint32_t right_page = int_right(parent);
    if (right_page == INVALID_PAGE) { set_int_right(parent, child_page); return; }

    void* right = pager_get_page(pg, right_page);
    set_int_n(parent, orig + 1);

    if (child_max > node_max_key(t, right)) {
        wr32(int_cell(parent, orig), 0, right_page);
        set_int_key(parent, orig, node_max_key(t, right));
        set_int_right(parent, child_page);
    } else {
        for (uint32_t i = orig; i > index; i--)
            memcpy(int_cell(parent, i), int_cell(parent, i - 1), ICELL_SIZE);
        wr32(int_cell(parent, index), 0, child_page);
        set_int_key(parent, index, child_max);
    }
}

static void leaf_split_and_insert(Cursor* c, int64_t key, const void* row) {
    Table* t = c->table;
    Pager* pg = t->pager;
    uint32_t cs = cell_size(t);
    void* old = pager_get_page(pg, c->page_num);
    int64_t old_max = node_max_key(t, old);

    uint32_t new_page = pager_allocate_page(pg);
    void* nw = pager_get_page(pg, new_page);
    init_leaf(nw);
    set_parent(nw, parent_of(old));
    set_leaf_next(nw, leaf_next(old));
    set_leaf_next(old, new_page);

    uint32_t L = t->leaf_max_cells;
    uint32_t right_count = (L + 1) / 2;
    uint32_t left_count = L + 1 - right_count;

    for (int32_t i = (int32_t)L; i >= 0; i--) {
        void* dest = ((uint32_t)i >= left_count) ? nw : old;
        uint32_t idx = (uint32_t)i % left_count;
        char* dcell = leaf_cell(t, dest, idx);
        if ((uint32_t)i == c->cell_num) {
            wr64(dcell, 0, key);
            memcpy(dcell + KEY_SIZE, row, t->row_size);
        } else if ((uint32_t)i > c->cell_num) {
            memcpy(dcell, leaf_cell(t, old, i - 1), cs);
        } else {
            memcpy(dcell, leaf_cell(t, old, i), cs);
        }
    }
    set_leaf_n(old, left_count);
    set_leaf_n(nw, right_count);

    if (is_root(old)) {
        create_new_root(t, new_page);
    } else {
        uint32_t parent_page = parent_of(old);
        void* parent = pager_get_page(pg, parent_page);
        update_internal_key(parent, old_max, node_max_key(t, old));
        internal_insert(t, parent_page, new_page);
    }
}

bool table_insert(Table* t, int64_t key, const void* row) {
    Cursor* c = table_find(t, key);
    void* node = pager_get_page(t->pager, c->page_num);
    uint32_t n = leaf_n(node);

    if (c->cell_num < n && leaf_key(t, node, c->cell_num) == key) { free(c); return false; }

    if (n >= t->leaf_max_cells) {
        leaf_split_and_insert(c, key, row);
    } else {
        for (uint32_t i = n; i > c->cell_num; i--)
            memcpy(leaf_cell(t, node, i), leaf_cell(t, node, i - 1), cell_size(t));
        char* cell = leaf_cell(t, node, c->cell_num);
        wr64(cell, 0, key);
        memcpy(cell + KEY_SIZE, row, t->row_size);
        set_leaf_n(node, n + 1);
    }
    free(c);
    return true;
}

/* Delete without rebalancing (leaves may become under-full or empty;
 * routing keys stay valid as upper bounds and scans skip empty leaves). */
bool table_delete(Table* t, int64_t key) {
    Cursor* c = table_find(t, key);
    void* node = pager_get_page(t->pager, c->page_num);
    uint32_t n = leaf_n(node);
    if (!(c->cell_num < n && leaf_key(t, node, c->cell_num) == key)) { free(c); return false; }
    for (uint32_t i = c->cell_num; i + 1 < n; i++)
        memcpy(leaf_cell(t, node, i), leaf_cell(t, node, i + 1), cell_size(t));
    set_leaf_n(node, n - 1);
    free(c);
    return true;
}
