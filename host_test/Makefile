# Host build for picoruby-midi unit tests (parser, routes). The transport
# registry and the BLE-MIDI codec are picoruby-midi_transport's (its own
# host_test); the route tests build the registry from there.
# No FreeRTOS / ESP-IDF — just gcc/clang + libc.
#
#     make            # build + run
#     make clean

CC      ?= cc
TRANSPORT ?= ../../picoruby-midi_transport
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter -std=c99 -I.. -I$(TRANSPORT)/include
LDFLAGS ?=

SRC     = ../src/midi_parser.c test_midi_parser.c
BIN     = test_midi_parser

ROUTE_SRC = $(TRANSPORT)/src/midi_transport_registry.c $(TRANSPORT)/src/midi_packet.c ../src/midi_route.c test_midi_route.c
ROUTE_BIN = test_midi_route

all: run

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

$(ROUTE_BIN): $(ROUTE_SRC)
	$(CC) $(CFLAGS) -o $@ $(ROUTE_SRC) $(LDFLAGS)

run: $(BIN) $(ROUTE_BIN)
	./$(BIN)
	./$(ROUTE_BIN)

clean:
	rm -f $(BIN) $(ROUTE_BIN)

.PHONY: all run clean
