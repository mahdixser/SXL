#!/usr/bin/env python3
# speedtest HTTP fixture server: one deterministic 4096-byte body,
# connection per request, single-threaded (the same server for every
# language's httpget benchmark).
import socket

HOST = "127.0.0.1"
PORT = 8975
BODY = b"X" * 4096
RESP = (b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: text/plain\r\n"
        b"Content-Length: 4096\r\n"
        b"Connection: close\r\n"
        b"\r\n" + BODY)


def main():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((HOST, PORT))
    s.listen(128)
    while True:
        c, _ = s.accept()
        try:
            buf = b""
            while b"\r\n\r\n" not in buf:
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
            c.sendall(RESP)
        except OSError:
            pass
        finally:
            try:
                c.close()
            except OSError:
                pass


if __name__ == "__main__":
    main()
