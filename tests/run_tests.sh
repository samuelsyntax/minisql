#!/bin/bash
# Runs the B+Tree randomised test and the SQL demo script.
set -e
cd "$(dirname "$0")/.."
gcc -O2 -Wall -o /tmp/btree_test tests/btree_test.c src/btree.c src/pager.c
/tmp/btree_test
rm -f demo.db demo.db-journal
./minisql demo.db < tests/demo.sql > /tmp/demo.out
grep -Fqx "Transaction rolled back." /tmp/demo.out
reopened_output=$(./minisql demo.db <<< 'SELECT * FROM students WHERE id = 2573;')
grep -Fqx '2573 | Kept | YY' <<< "$reopened_output"
echo "PASS: SQL demo ran (see /tmp/demo.out)"
for fixture in query_features grouped_queries nullable_rows subqueries; do
    query_output=$(./minisql demo.db < "tests/$fixture.sql")
    diff --strip-trailing-cr -u "tests/$fixture.out" - <<< "$query_output"
    echo "PASS: $fixture"
done
reopened_output=$(./minisql demo.db <<< "INSERT INTO replacement DEFAULT VALUES; SELECT COUNT(*) FROM replacement WHERE num = 12 AND source = 'seed' AND weight IS NULL AND textval IS NULL;")
grep -Fqx '2' <<< "$reopened_output"
rm -f demo.db demo.db-journal
