# Multithreaded HTTP-Like Server & Client (`MHTTP/1.0`)

A multithreaded C web server and CLI client implementing a custom HTTP-like application protocol (**MHTTP/1.0**) over IPv4 TCP sockets using POSIX threads (`pthread`) and non-blocking `poll()` I/O multiplexing.

## Protocol Overview (`MHTTP/1.0`)

- **Request format:**
  ```text
  <METHOD> <PATH> MHTTP/1.0
  Body-Size: <bytes>

  [Optional Body]
