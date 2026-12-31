CC = gcc
CFLAGS ?= -std=gnu11 -Wall -Wextra -O2
SOURCES = db.c $(wildcard src/*.c)

.PHONY: test-libpq bench all run clean test check sanitize format

all: tuplephant db

tuplephant: $(SOURCES) $(wildcard src/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -lssl -lcrypto -o $@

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

test-libpq: tuplephant
	timeout 30s python3 spec/libpq.py

check: test
	python3 spec/compare_sql.py
	python3 spec/reliability.py
	timeout 30s python3 spec/tls.py
	@if python3 -c 'import ctypes; ctypes.CDLL("libpq.so.5")' 2>/dev/null; then $(MAKE) test-libpq; else echo "Skipping libpq integration (libpq.so.5 unavailable)"; fi

sanitize:
	$(MAKE) -B check CFLAGS="-std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -no-pie"
	$(RM) tuplephant db

format:
	clang-format -i db.c $(filter-out src/legacy.c,$(wildcard src/*.c)) src/*.h
