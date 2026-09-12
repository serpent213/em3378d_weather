# Host-side tests. The firmware itself is built with idf.py, see firmware.md.
CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror
BUILD := build

.PHONY: test clean

test: $(BUILD)/test_em3378d_protocol
	$(BUILD)/test_em3378d_protocol
	python3 -m unittest -q tests.test_emax_proxy

$(BUILD)/test_em3378d_protocol: tests/test_em3378d_protocol.c lib/em3378d_protocol.c lib/em3378d_protocol.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -I lib -o $@ tests/test_em3378d_protocol.c lib/em3378d_protocol.c

clean:
	rm -rf $(BUILD)
