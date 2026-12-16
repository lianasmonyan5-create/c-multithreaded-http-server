# Multithreaded TCP Server & Client in C (`MHTTP/1.0`)

A lightweight, HTTP-like application protocol (**MHTTP/1.0**) implemented from scratch over IPv4 TCP sockets in C. The project includes both a **thread-per-connection** server (`pthread`) and a **non-blocking `poll()`** multiplexed server with graceful shutdown handling, plus a custom CLI client.

## Features

- **Custom Protocol (`MHTTP/1.0`):** Supports request/response lines, custom headers (`Body-Size`, `Server-Time`), and blank-line header/body separation.
- **Two Server Architectures:**
  - `server.c` — Multithreaded server using POSIX threads (`pthread_create`, `pthread_detach`) and mutex-synchronized logging.
  - `server_poll.c` — Non-blocking I/O multiplexing server using `poll()` with `SIGINT` / `SIGTERM` graceful shutdown.
- **Supported Methods:**
  - `GET` — Serves plain-text files from `./public` with path traversal (`..`) protection.
  - `POST` — Receives request payload bytes and logs the transaction.
  - `ECHO` — Reflects the exact request body back to the client.
- **Error Handling & Security:** Proper status codes (`200 OK`, `400 Bad Request`, `403 Forbidden`, `404 Not Found`, `405 Method Not Allowed`, `500 Internal Server Error`), safe path validation, buffer size limits, and partial `send()`/`recv()` handling.

## Project Structure

.
├── server.c        # Multithreaded TCP server (pthread)
├── server_poll.c   # Non-blocking poll() multiplexed server
├── client.c        # CLI TCP client for MHTTP/1.0
├── Makefile        # Build, automated test, and cleanup targets
├── public/         # Document root for GET requests
│   └── hello.txt   # Sample plain-text resource
└── .gitignore      # Excludes compiled binaries and logs

## Protocol Format

Request:
<METHOD> <PATH> MHTTP/1.0
Body-Size: <bytes>

[Optional Body]

Response:
MHTTP/1.0 <STATUS_CODE> <REASON>
Body-Size: <bytes>
Server-Time: <unix_timestamp>

[Optional Body]

## Build & Test

make all
make test
make clean

## Manual Usage

./server 8080
./server_poll 8080

./client 127.0.0.1 8080 GET /hello.txt
./client 127.0.0.1 8080 POST /submit "Hello server"
./client 127.0.0.1 8080 ECHO /echo "Ping"
