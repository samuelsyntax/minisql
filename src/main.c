/* main.c - interactive shell (REPL) for MiniSQL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include "db.h"
#include "sql.h"
#include "executor.h"

#define LINE_MAX_LEN 4096

static void print_help(void) {
    printf("MiniSQL commands:\n"
           "  CREATE TABLE t (id INT, name TEXT(30), ...);\n"
           "  INSERT INTO t VALUES (1, 'Ada');\n"
           "  SELECT * | COUNT(*) | col, t.col FROM t [JOIN u ON t.a = u.b] [WHERE c = v AND ...];\n"
           "  UPDATE t SET col = v [, ...] [WHERE ...];   DELETE FROM t [WHERE ...];\n"
           "  BEGIN; COMMIT; ROLLBACK;\n"
           "Meta commands:  .tables   .schema [table]   .help   .exit\n");
}

static void print_schema(TableCatalogEntry* e) {
    printf("CREATE TABLE %s (", e->name);
    for (uint32_t i = 0; i < e->num_columns; i++) {
        const ColumnDef* c = &e->columns[i];
        if (i) printf(", ");
        if (c->type == COL_INT) printf("%s INT", c->name); else printf("%s TEXT(%u)", c->name, c->size);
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
        char* name = strtok(NULL, " \t\r\n");
        if (name) {
            TableCatalogEntry* e = db_find_table(db, name);
            if (e) print_schema(e); else printf("Error: no such table: %s\n", name);
        } else {
            for (int i = 0; i < MAX_TABLES; i++)
                if (db->header->tables[i].in_use) print_schema(&db->header->tables[i]);
        }
        return true;
    }
    printf("Unknown command '%s'. Type .help\n", cmd);
    return true;
}

/* true if the text (ignoring spaces) ends with ';' that is not inside a string */
static bool statement_complete(const char* s) {
    bool in_str = false; char last = 0;
    for (; *s; s++) {
        if (*s == '\'') in_str = !in_str;
        if (!isspace((unsigned char)*s)) last = *s;
    }
    return !in_str && last == ';';
}

int main(int argc, char** argv) {
    const char* file = argc > 1 ? argv[1] : "minisql.db";
    Database* db = db_open(file);
    bool tty = isatty(STDIN_FILENO);

    if (tty) printf("MiniSQL - a small SQLite-style database engine.\nDatabase: %s   (type .help for help)\n", file);

    char line[LINE_MAX_LEN];
    char buf[LINE_MAX_LEN * 4]; buf[0] = '\0';

    for (;;) {
        if (tty) { printf(buf[0] ? "   ...> " : "minisql> "); fflush(stdout); }
        if (!fgets(line, sizeof line, stdin)) break;

        if (!buf[0]) {                      /* meta commands only at statement start */
            const char* p = line; while (isspace((unsigned char)*p)) p++;
            if (*p == '.') { if (!handle_meta(db, line)) break; continue; }
            if (*p == '\0') continue;
        }
        if (strlen(buf) + strlen(line) >= sizeof buf) { printf("Error: statement too long\n"); buf[0] = '\0'; continue; }
        strcat(buf, line);
        if (!statement_complete(buf)) continue;

        char err[128] = "";
        TokenList* tl = malloc(sizeof *tl);
        Statement* st = malloc(sizeof *st);
        if (!lex(buf, tl, err, sizeof err) || !parse_statement(tl, st, err, sizeof err)) printf("Error: %s\n", err);
        else execute_statement(db, st);
        free(tl); free(st);
        buf[0] = '\0';
    }
    db_close(db);
    return 0;
}
