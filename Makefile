CC = gcc
CFLAGS ?= -std=gnu11 -Wall -Wextra -O2
SOURCES = db.c $(wildcard src/*.c)

.PHONY: bench all run clean test check sanitize format

all: tuplephant db

tuplephant: $(SOURCES) $(wildcard src/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -o $@

# Keep existing scripts and legacy database commands working.
db: tuplephant
	ln -sf tuplephant db

run: all
	./tuplephant mydb.db

clean:
	$(RM) tuplephant db

test: all
	bundle exec rspec

bench: tuplephant
	python3 spec/benchmark.py

check: test
	python3 spec/compare_sql.py

sanitize:
	$(MAKE) -B check CFLAGS="-std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -no-pie"
	$(RM) tuplephant db

format:
	clang-format -i db.c $(filter-out src/legacy.c,$(wildcard src/*.c)) src/*.h
