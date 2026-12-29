CC = gcc
CFLAGS ?= -std=gnu11 -Wall -Wextra -O2
SOURCES = db.c $(wildcard src/*.c)

.PHONY: run clean test format

db: $(SOURCES) $(wildcard src/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -o $@

run: db
	./db mydb.db

clean:
	$(RM) db

test: db
	bundle exec rspec

format:
	clang-format -i db.c $(filter-out src/legacy.c,$(wildcard src/*.c)) src/*.h
