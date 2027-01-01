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
rm -f demo.db demo.db-journal
