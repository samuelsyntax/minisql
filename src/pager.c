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
    if (file_length < 0 || file_length % PAGE_SIZE ||
        file_length > (off_t)TABLE_MAX_PAGES * PAGE_SIZE) {
        fprintf(stderr, "Invalid database page count in '%s'\n", filename);
        close(fd);
        exit(EXIT_FAILURE);
    }

    Pager* pager = malloc(sizeof(Pager));
    pager->fd = fd;
    pager->file_length_pages = (uint32_t)(file_length / PAGE_SIZE);
    pager->free_pages = NULL;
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
            if (lseek(pager->fd, (off_t)page_num * PAGE_SIZE, SEEK_SET) == -1) {
                perror("Error seeking database page");
                exit(EXIT_FAILURE);
            }
            ssize_t n = read(pager->fd, page, PAGE_SIZE);
            if (n != PAGE_SIZE) {
                fprintf(stderr, "Could not read complete database page %u\n", page_num);
                exit(EXIT_FAILURE);
            }
        }
        pager->pages[page_num] = page;
        if (page_num >= pager->file_length_pages)
            pager->file_length_pages = page_num + 1;
    }
    return pager->pages[page_num];
}

static bool page_is_free(const Pager* pager, uint32_t page) {
    return pager->free_pages && (pager->free_pages[page / 8] & (1u << (page % 8)));
}

uint32_t pager_allocate_page(Pager* pager) {
    uint32_t page = pager->free_pages ? 1 : pager->file_length_pages;
    while (page < pager->file_length_pages && !page_is_free(pager, page)) page++;
    if (pager->free_pages && page < TABLE_MAX_PAGES)
        pager->free_pages[page / 8] &= (uint8_t)~(1u << (page % 8));
    memset(pager_get_page(pager, page), 0, PAGE_SIZE);
    return page;
}

void pager_release_page(Pager* pager, uint32_t page) {
    pager->free_pages[page / 8] |= (uint8_t)(1u << (page % 8));
}

uint32_t pager_available_pages(const Pager* pager) {
    uint32_t available = TABLE_MAX_PAGES - pager->file_length_pages;
    for (uint32_t page = 1; page < pager->file_length_pages; page++)
        available += page_is_free(pager, page);
    return available;
}

void pager_flush(Pager* pager, uint32_t page_num) {
    if (pager->pages[page_num] == NULL) return;
    if (lseek(pager->fd, (off_t)page_num * PAGE_SIZE, SEEK_SET) == -1) {
        fprintf(stderr, "Error seeking: errno %d\n", errno);
        exit(EXIT_FAILURE);
    }
    if (write(pager->fd, pager->pages[page_num], PAGE_SIZE) != PAGE_SIZE) {
        fprintf(stderr, "Could not write complete database page %u\n", page_num);
        exit(EXIT_FAILURE);
    }
}

void pager_flush_all(Pager* pager) {
    for (uint32_t i = 0; i < pager->file_length_pages; i++) pager_flush(pager, i);
    if (fsync(pager->fd) != 0) {
        perror("Could not synchronize database");
        exit(EXIT_FAILURE);
    }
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
