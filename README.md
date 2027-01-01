# MiniSQL

I built MiniSQL in C to learn how a database takes a SQL statement, finds the right rows, and stores changes on disk. It has an interactive shell, a SQL lexer and parser, and a file-backed storage engine.

## What I implemented

- Tables with signed 64-bit integers and fixed-width `TEXT(n)` columns.
- `CREATE TABLE`, `INSERT`, `SELECT`, `UPDATE`, and `DELETE`, with column selection, `COUNT(*)`, `WHERE` conditions joined by `AND`, and two-table inner joins on equality.
- A page cache with 4 KiB pages, an on-disk catalog, and a B+ tree per table keyed by an internal row ID. Queries scan rows, and joins use nested loops.
- `BEGIN`, `COMMIT`, and `ROLLBACK` using a journal that snapshots the database file.

I kept the project small enough to follow from the shell to the storage layer. It supports up to eight tables, six columns per table, and 1,024 pages per database. I use it as a single-process learning project.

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

If you leave out the filename, MiniSQL opens or creates `minisql.db` in the current directory. End each SQL statement with a semicolon. The shell also accepts `.tables`, `.schema [table]`, `.help`, and `.exit`.

```sql
CREATE TABLE students (id INT, name TEXT(20), dept TEXT(10));
INSERT INTO students VALUES (1, 'Ada', 'CS');
INSERT INTO students VALUES (2, 'Tunde', 'EE');
SELECT name FROM students WHERE dept = 'CS';

BEGIN;
UPDATE students SET dept = 'CS' WHERE id = 2;
ROLLBACK;
SELECT COUNT(*) FROM students WHERE dept = 'CS';
```

The first query returns `Ada`, and the count after the rollback is `1`.

## Tests

Run `make test` on Linux or `mingw32-make test` on Windows. The suite runs randomized B+ tree insertions and deletions against an in-memory model and exercises the SQL shell with [the demo script](tests/demo.sql).

## Acknowledgments

cstack’s [Let’s Build a Simple Database](https://cstack.github.io/db_tutorial/) helped me develop MiniSQL. I used the tutorial as a reference while working through the pager and B+ tree.
