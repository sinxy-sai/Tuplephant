CC = gcc
CFLAGS ?= -std=gnu11 -Wall -Wextra -O2
SOURCES = db.c $(wildcard src/*.c)

.PHONY: run clean test check sanitize format

db: $(SOURCES) $(wildcard src/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -o $@

run: db
	./db mydb.db

clean:
	$(RM) db

test: db
	bundle exec rspec

check: test
	python3 spec/compare_sql.py

sanitize:
	$(MAKE) -B check CFLAGS="-std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -no-pie"
	$(RM) db

format:
	clang-format -i db.c $(filter-out src/legacy.c,$(wildcard src/*.c)) src/*.h
