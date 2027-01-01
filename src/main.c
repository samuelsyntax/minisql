/* main.c - interactive shell (REPL) for MiniSQL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include "db.h"
#include "sql.h"
#include "executor.h"

#define STATEMENT_CAPACITY 16384

static void print_help(void) {
    printf("MiniSQL commands:\n"
           "  CREATE TABLE [IF NOT EXISTS] t (id INT NOT NULL, score REAL, ...);\n"
           "  CREATE TABLE t AS SELECT ...;\n"
           "  DROP TABLE [IF EXISTS] t;\n"
           "  ALTER TABLE t ADD COLUMN name TEXT(30) DEFAULT 'Unknown';\n"
           "  ALTER TABLE t RENAME TO u;   ALTER TABLE t RENAME COLUMN id TO code;\n"
           "  INSERT INTO t [(id, name)] VALUES (1, 'Ada'), (2, NULL);\n"
           "  Omitted columns use their literal DEFAULT or NULL.\n"
           "  SELECT [DISTINCT] columns FROM t [[LEFT | RIGHT | FULL | CROSS] JOIN u [ON condition]]\n"
           "      [WHERE condition] [GROUP BY col, ...] [HAVING condition]\n"
           "      [ORDER BY col [ASC | DESC], ...] [LIMIT n [OFFSET n]];\n"
           "  Aggregates: COUNT, SUM, AVG, MIN, MAX, TOTAL.\n"
           "  Filters: AND, OR, NOT, IS [NOT] NULL, LIKE, BETWEEN, IN, and parentheses.\n"
           "  Queries support subqueries, WITH, UNION, INTERSECT, and EXCEPT.\n"
           "  UPDATE t SET col = v [, ...] [WHERE ...];   DELETE FROM t [WHERE ...];\n"
           "  BEGIN; COMMIT; ROLLBACK;\n"
           "Meta commands:  .tables   .schema [table]   .help   .exit\n");
}

static void print_identifier(const char* name) {
    const char* p = name;
    if (isalpha((unsigned char)*p) || *p == '_') {
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        if (!*p) { fputs(name, stdout); return; }
    }
    putchar('"');
    for (p = name; *p; p++) {
        if (*p == '"') putchar('"');
        putchar(*p);
    }
    putchar('"');
}

static void print_default(const ColumnDef* column, const char* row) {
    const char* value = row + column->offset;
    printf(" DEFAULT ");
    if (column->type == COL_INT) {
        int64_t number;
        memcpy(&number, value, sizeof number);
        printf("%lld", (long long)number);
    } else if (column->type == COL_REAL) {
        double number;
        char repr[48];
        memcpy(&number, value, sizeof number);
        snprintf(repr, sizeof repr, "%.15g", number);
        printf("%s%s", repr, strpbrk(repr, ".eE") ? "" : ".0");
    } else {
        putchar('\'');
        for (uint32_t i = 0; i < column->size && value[i]; i++) {
            if (value[i] == '\'') putchar('\'');
            putchar(value[i]);
        }
        putchar('\'');
    }
}

static void print_schema(Database* db, TableCatalogEntry* e) {
    const char* defaults = e->defaults_page ? pager_get_page(db->pager, e->defaults_page) : NULL;
    uint8_t unique = db_unique_columns(db, e);
    printf("CREATE TABLE ");
    print_identifier(e->name);
    printf(" (");
    for (uint32_t i = 0; i < e->num_columns; i++) {
        const ColumnDef* c = &e->columns[i];
        if (i) printf(", ");
        print_identifier(c->name);
        if (c->type == COL_INT) printf(" INT");
        else if (c->type == COL_REAL) printf(" REAL");
        else printf(" TEXT(%u)", c->size);
        if (e->not_null & (1u << i)) printf(" NOT NULL");
        if (unique & (1u << i)) printf(" UNIQUE");
        if (!table_column_is_null(e, defaults, i)) print_default(c, defaults);
    }
    printf(");\n");
}

static bool handle_meta(Database* db, char* line) {
    char* cmd = strtok(line, " \t\r\n");
    if (!cmd) return true;
    if (!strcmp(cmd, ".exit") || !strcmp(cmd, ".quit")) return false;
    if (!strcmp(cmd, ".help")) { print_help(); return true; }
    if (!strcmp(cmd, ".tables")) {
        int n = 0;
        for (int i = 0; i < MAX_TABLES; i++)
            if (db->header->tables[i].in_use) { printf("%s\n", db->header->tables[i].name); n++; }
        if (!n) printf("(no tables)\n");
        return true;
    }
    if (!strcmp(cmd, ".schema")) {
        char* name = cmd + strlen(cmd) + 1;
        while (isspace((unsigned char)*name)) name++;
        char* end = name + strlen(name);
        while (end > name && isspace((unsigned char)end[-1])) *--end = '\0';
        if (*name) {
            TableCatalogEntry* e = db_find_table(db, name);
            if (e) print_schema(db, e); else printf("Error: no such table: %s\n", name);
        } else {
            for (int i = 0; i < MAX_TABLES; i++)
                if (db->header->tables[i].in_use) print_schema(db, &db->header->tables[i]);
        }
        return true;
    }
    printf("Unknown command '%s'. Type .help\n", cmd);
    return true;
}

static void run_statement(Database* db, char* sql, size_t length, bool overflow) {
    if (overflow || !length) return;
    sql[length] = '\0';
    char err[128] = "";
    TokenList* tl = malloc(sizeof *tl);
    Statement* st = calloc(1, sizeof *st);
    if (!tl || !st) printf("Error: not enough memory to parse statement\n");
    else if (!lex(sql, tl, err, sizeof err) || !parse_statement(tl, st, err, sizeof err))
        printf("Error: %s\n", err);
    else execute_statement(db, st);
    if (st) free_statement_queries(st);
    free(tl);
    free(st);
}

static bool starts_comment(int c, bool* block) {
    if (c != '-' && c != '/') return false;
    int next = getchar();
    if (c == '-' && next == '-') { *block = false; return true; }
    if (c == '/' && next == '*') { *block = true; return true; }
    if (next != EOF) ungetc(next, stdin);
    return false;
}

static bool run_meta_command(Database* db) {
    char line[4096] = ".";
    if (fgets(line + 1, sizeof line - 1, stdin) && !strchr(line, '\n') && !feof(stdin)) {
        int c;
        while ((c = getchar()) != EOF && c != '\n') {}
        printf("Error: meta command too long\n");
        return true;
    }
    return handle_meta(db, line);
}

int main(int argc, char** argv) {
    const char* file = argc > 1 ? argv[1] : "minisql.db";
    Database* db = db_open(file);
    if (!db) return EXIT_FAILURE;
    bool tty = isatty(STDIN_FILENO);

    if (tty) printf("MiniSQL - a small SQLite-style database engine.\nDatabase: %s   (type .help for help)\n", file);

    char sql[STATEMENT_CAPACITY];
    size_t length = 0;
    int quote = 0;
    bool overflow = false;
    bool line_start = true, prompt = true;
    bool line_comment = false, block_comment = false, block_star = false;

    for (;;) {
        if (tty && prompt) {
            printf(length || block_comment ? "   ...> " : "minisql> ");
            fflush(stdout);
        }
        int c = getchar();
        if (c == EOF) break;
        prompt = c == '\n';
        if (block_comment) {
            if (block_star && c == '/') block_comment = false;
            block_star = c == '*';
            line_start = c == '\n';
            continue;
        }
        if (line_comment) {
            if (c != '\n') continue;
            line_comment = false;
        }
        if (line_start && !length && c == '.') {
            if (!run_meta_command(db)) break;
            prompt = true;
            continue;
        }
        if (c == '\n') line_start = true;
        else if (!isspace(c)) line_start = false;

        if (!quote) {
            bool block;
            if (starts_comment(c, &block)) {
                block_comment = block;
                block_star = false;
                line_comment = !block;
                c = ' ';
            } else if (c == ';') {
                run_statement(db, sql, length, overflow);
                length = 0;
                overflow = false;
                continue;
            } else if (c == '\'' || c == '"') quote = c;
            else if (c == '[') quote = ']';
        } else if (c == quote) quote = 0;    /* doubled quotes reopen immediately */

        if (!length && isspace(c)) continue;
        if (length < sizeof sql - 1) sql[length++] = (char)c;
        else if (!overflow) {
            printf("Error: statement too long\n");
            overflow = true;
        }
    }
    run_statement(db, sql, length, overflow);
    db_close(db);
    return 0;
}
