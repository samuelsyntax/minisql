# MiniSQL

I built MiniSQL in C to learn how a database takes a SQL statement, finds the right rows, and stores changes on disk. It has an interactive shell, a SQL lexer and parser, and a file-backed storage engine.

## What I implemented

- Tables with signed 64-bit integers and fixed-width `TEXT(n)` columns.
- `CREATE TABLE`, `INSERT`, `SELECT`, `UPDATE`, and `DELETE`, with column selection, `COUNT(*)`, and two-table inner joins on equality.
- `DISTINCT`, multi-column `ORDER BY`, and `LIMIT` with `OFFSET`. Sort keys can use a column name or its position in the result.
- `WHERE` expressions with `AND`, `OR`, and parentheses for queries, updates, and deletes.
- A page cache with 4 KiB pages, an on-disk catalog, and a B+ tree per table keyed by an internal row ID. Queries scan rows, and joins use nested loops.
- `BEGIN`, `COMMIT`, and `ROLLBACK` using a journal that snapshots the database file.

I kept the project small enough to follow from the shell to the storage layer. It uses its own database file format and supports up to eight tables, six columns per table, and 1,024 pages per database. I use it as a single-process learning project. Sorting and deduplication buffer matching rows in memory.

## Build and run

On Linux, with GCC and GNU Make:

```sh
make
./minisql example.db
```

On Windows, with MinGW-w64 GCC and `mingw32-make` on your PATH:

```powershell
mingw32-make
.\minisql.exe example.db
```

If you leave out the filename, MiniSQL opens or creates `minisql.db` in the current directory. Separate SQL statements with semicolons. The shell accepts `--` and `/* ... */` comments, double-quoted or bracketed identifiers, and the commands `.tables`, `.schema [table]`, `.help`, and `.exit`.

```sql
CREATE TABLE students (id INT, name TEXT(20), dept TEXT(10));
INSERT INTO students VALUES (1, 'Ada', 'CS');
INSERT INTO students VALUES (2, 'Tunde', 'EE');
SELECT name FROM students WHERE dept = 'CS' OR id > 2 ORDER BY id DESC LIMIT 1;

BEGIN;
UPDATE students SET dept = 'CS' WHERE id = 2;
ROLLBACK;
SELECT COUNT(*) FROM students WHERE dept = 'CS';
```

The first query returns `Ada`, and the count after the rollback is `1`.

## Tests

Run `make test` on Linux or `mingw32-make test` on Windows. The suite runs randomized B+ tree insertions and deletions against an in-memory model and checks the SQL shell with [the demo](tests/demo.sql) and [query regression cases](tests/query_features.sql).

## Acknowledgments

cstack’s [Let’s Build a Simple Database](https://cstack.github.io/db_tutorial/) helped me develop MiniSQL. I used the tutorial as a reference while working through the pager and B+ tree.

I used SQLite’s public [SELECT](https://sqlite.org/lang_select.html), [expression](https://sqlite.org/lang_expr.html), and [comment](https://sqlite.org/lang_comment.html) documentation as references for SQL behavior on this branch. The implementation uses MiniSQL's own C code and has no SQLite dependency.
