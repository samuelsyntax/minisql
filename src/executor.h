#ifndef MINISQL_EXECUTOR_H
#define MINISQL_EXECUTOR_H
#include "db.h"
#include "sql.h"

/* Runs one parsed statement against the database and prints the result. */
void execute_statement(Database* db, Statement* st);

#endif
