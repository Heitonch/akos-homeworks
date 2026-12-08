CC ?= cc
CFLAGS ?= -O2
WARN = -std=c11 -Wall -Wextra -Wpedantic -Werror
clients = bin/reader bin/writer bin/observer
all: bin/server $(clients)

bin/server: server.c protocol.c common.h | bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) server.c protocol.c $(LDFLAGS) -o $@
$(clients): bin/%: %.c main.c client.c protocol.c common.h client_internal.h | bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -DCLIENT_ENTRY=run_$* $(filter %.c,$^) $(LDFLAGS) -o $@
bin:
	mkdir -p $@
test: all
	python3 tests.py
clean:
	rm -rf bin
.PHONY: all test clean
