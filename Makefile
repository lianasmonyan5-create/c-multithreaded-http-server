CC ?= gcc
CFLAGS ?= -Wall -Wextra -std=c11
PTHREAD_FLAGS ?= -pthread

TARGETS := server server_poll client

.PHONY: all clean test

all: $(TARGETS)

server: server.c
	$(CC) $(CFLAGS) $(PTHREAD_FLAGS) $< -o $@

server_poll: server_poll.c
	$(CC) $(CFLAGS) $(PTHREAD_FLAGS) $< -o $@

client: client.c
	$(CC) $(CFLAGS) $< -o $@

test: all
	@mkdir -p public
	@printf 'Hello from MHTTP/1.0 server!\n' > public/hello.txt
	@./server_poll 18080 > poll_server.log 2>&1 & \
	PID=$$!; \
	sleep 0.3; \
	./client 127.0.0.1 18080 GET /hello.txt; \
	./client 127.0.0.1 18080 POST /submit "Make test"; \
	./client 127.0.0.1 18080 ECHO /echo "Make echo"; \
	kill -INT "$$PID" 2>/dev/null || true; \
	wait "$$PID" 2>/dev/null || true; \
	cat poll_server.log

clean:
	rm -f $(TARGETS) *.log
