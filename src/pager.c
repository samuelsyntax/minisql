#include "pager.h"
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <io.h>
#define fsync _commit
#else
#define O_BINARY 0
#endif

Pager* pager_open(const char* filename) {
    int fd = open(filename, O_RDWR | O_CREAT | O_BINARY, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
    if (fd == -1) {
        fprintf(stderr, "Unable to open database file '%s'\n", filename);
        exit(EXIT_FAILURE);
    }
    off_t file_length = lseek(fd, 0, SEEK_END);

    Pager* pager = malloc(sizeof(Pager));
    pager->fd = fd;
    pager->file_length_pages = (uint32_t)(file_length / PAGE_SIZE);
    for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) pager->pages[i] = NULL;
    return pager;
}

void* pager_get_page(Pager* pager, uint32_t page_num) {
    if (page_num >= TABLE_MAX_PAGES) {
        fprintf(stderr, "Page number %u out of bounds (max %d). Database full.\n",
                page_num, TABLE_MAX_PAGES);
        exit(EXIT_FAILURE);
    }
    if (pager->pages[page_num] == NULL) {
        void* page = calloc(1, PAGE_SIZE);
        if (page_num < pager->file_length_pages) {
            lseek(pager->fd, (off_t)page_num * PAGE_SIZE, SEEK_SET);
            ssize_t n = read(pager->fd, page, PAGE_SIZE);
            if (n == -1) {
                fprintf(stderr, "Error reading file: errno %d\n", errno);
                exit(EXIT_FAILURE);
            }
        }
        pager->pages[page_num] = page;
        if (page_num >= pager->file_length_pages)
            pager->file_length_pages = page_num + 1;
    }
    return pager->pages[page_num];
}

uint32_t pager_get_unused_page_num(Pager* pager) {
    return pager->file_length_pages;
}

void pager_flush(Pager* pager, uint32_t page_num) {
    if (pager->pages[page_num] == NULL) return;
    if (lseek(pager->fd, (off_t)page_num * PAGE_SIZE, SEEK_SET) == -1) {
        fprintf(stderr, "Error seeking: errno %d\n", errno);
        exit(EXIT_FAILURE);
    }
    if (write(pager->fd, pager->pages[page_num], PAGE_SIZE) == -1) {
        fprintf(stderr, "Error writing: errno %d\n", errno);
        exit(EXIT_FAILURE);
    }
}

void pager_flush_all(Pager* pager) {
    for (uint32_t i = 0; i < pager->file_length_pages; i++) pager_flush(pager, i);
    fsync(pager->fd);
}

void pager_discard(Pager* pager) {
    for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
        if (pager->pages[i]) { free(pager->pages[i]); pager->pages[i] = NULL; }
    }
    close(pager->fd);
    free(pager);
}

void pager_close(Pager* pager) {
    pager_flush_all(pager);
    pager_discard(pager);
}
