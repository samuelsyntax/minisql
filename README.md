# MiniSQL

I built MiniSQL in C to learn how a database takes a SQL statement, finds the right rows, and stores changes on disk. It has an interactive shell, a SQL lexer and parser, and a file-backed storage engine.

## What I implemented

- Tables with signed 64-bit integers and fixed-width `TEXT(n)` columns.
- `CREATE TABLE [IF NOT EXISTS]`, `DROP TABLE [IF EXISTS]`, table and column renames, and `ALTER TABLE ... ADD COLUMN`. Dropped tables release their pages for reuse.
- Multi-row `INSERT`, `INSERT ... DEFAULT VALUES`, `INSERT ... SELECT`, and `CREATE TABLE ... AS SELECT`. Unspecified columns use their literal default or `NULL`.
- Stored `NULL` values and single-column `NOT NULL` and `UNIQUE` constraints. Unique checks allow multiple `NULL` values and scan the table.
- Two-table inner, left, right, full, and cross joins with aliases and `ON` filters.
- Derived tables, nonrecursive common table expressions, and `UNION`, `UNION ALL`, `INTERSECT`, and `EXCEPT`.
- Scalar subqueries and `IN` and `EXISTS` subqueries. These can reference columns from their enclosing query in result expressions and predicates.
- `GROUP BY`, `HAVING`, and the aggregates `COUNT`, `SUM`, `AVG`, `MIN`, `MAX`, and `TOTAL`, including distinct arguments such as `COUNT(DISTINCT dept)`.
- `DISTINCT`, multi-column `ORDER BY`, and `LIMIT` with `OFFSET`. Sort keys can use a column name or its position in the result and specify `NULLS FIRST` or `NULLS LAST`.
- `WHERE` and `HAVING` filters with `AND`, `OR`, `NOT`, parentheses, `BETWEEN`, `IN`, `LIKE`, and `IS NULL`.
- A page cache with 4 KiB pages, an on-disk catalog, and a B+ tree per table keyed by an internal row ID. Queries scan rows, and joins use nested loops.
- `BEGIN`, `COMMIT`, and `ROLLBACK` using a journal that snapshots the database file.

I kept the project small enough to follow from the shell to the storage layer. It uses its own database file format and supports up to eight tables, six columns per table, and 1,024 pages per database. I use it as a single-process learning project. Sorting, grouping, and deduplication buffer matching rows in memory. Stored columns use `INT`, `REAL`, or fixed-width `TEXT`. Adding a column or upgrading an older table to store `NULL` uses temporary space to rewrite the table. Use this version to read and write databases that use the new storage features.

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

SELECT dept, COUNT(*) AS student_count
FROM students
GROUP BY dept
HAVING COUNT(*) >= 1
ORDER BY student_count DESC, dept;

WITH department_sizes AS (
    SELECT dept, COUNT(*) AS student_count FROM students GROUP BY dept
)
SELECT dept FROM department_sizes WHERE student_count >= 1 ORDER BY dept;
```

The first query returns `Ada`, and the count after the rollback is `1`.

## Tests

Run `make test` on Linux or `mingw32-make test` on Windows. The suite runs randomized B+ tree insertions and deletions against an in-memory model and checks the SQL shell with [the demo](tests/demo.sql), [query cases](tests/query_features.sql), [grouped queries](tests/grouped_queries.sql), [storage cases](tests/nullable_rows.sql), and [nested and compound queries](tests/subqueries.sql).

## Acknowledgments

cstack’s [Let’s Build a Simple Database](https://cstack.github.io/db_tutorial/) helped me develop MiniSQL. I used the tutorial as a reference while working through the pager and B+ tree.

I used SQLite’s public [SELECT](https://sqlite.org/lang_select.html), [aggregate](https://sqlite.org/lang_aggfunc.html), [expression](https://sqlite.org/lang_expr.html), [ALTER TABLE](https://sqlite.org/lang_altertable.html), and [comment](https://sqlite.org/lang_comment.html) documentation as references for SQL behavior on this branch. The implementation uses MiniSQL’s own C code and has no SQLite dependency.

I also used the public references for [NULL handling](https://sqlite.org/nulls.html), [CREATE TABLE](https://sqlite.org/lang_createtable.html), [DROP TABLE](https://sqlite.org/lang_droptable.html), and [INSERT](https://sqlite.org/lang_insert.html).
