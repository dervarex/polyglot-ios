# Builds build/{{name}} from src/*.c; `make test` builds and runs tests/*.c against the same code.
CC      ?= gcc
CFLAGS  ?= -std=c17 -Wall -Wextra -g
CFLAGS  += -Iinclude
LDLIBS  ?= -lm

SRC  := $(filter-out src/main.c,$(wildcard src/*.c))
OBJ  := $(SRC:src/%.c=build/%.o)
BIN  := build/{{name}}

all: $(BIN)

$(BIN): build/main.o $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c $(wildcard include/*.h) | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

test: build/tests
	./build/tests

build/tests: tests/test_main.c $(OBJ) | build
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

clean:
	rm -rf build

.PHONY: all test clean
