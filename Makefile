CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -std=gnu11
SRC     = src/main.c src/pager.c src/btree.c src/db.c src/lexer.c src/parser.c src/executor.c

ifeq ($(OS),Windows_NT)
TARGET = minisql.exe
else
TARGET = minisql
endif

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRC) $(wildcard src/*.h)
	$(CC) $(CFLAGS) -o $@ $(SRC)

test: $(TARGET)
ifeq ($(OS),Windows_NT)
	powershell -NoProfile -ExecutionPolicy Bypass -File tests/run_tests.ps1
else
	bash tests/run_tests.sh
endif

clean:
	rm -f minisql minisql.exe

cleandb:
	rm minisql.db
