CC = gcc
CFLAGS ?= -std=gnu11 -Wall -Wextra -O2

.PHONY: run clean test format

db: db.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) -o $@

run: db
	./db mydb.db

clean:
	$(RM) db

test: db
	bundle exec rspec

format:
	clang-format -style=Google -i *.c
