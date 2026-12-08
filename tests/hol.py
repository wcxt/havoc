import socket
import subprocess
from sys import argv
import time


BINARY = argv[1]
HOST = "localhost"
PORT = 8080

process = subprocess.Popen([BINARY, "-d", "tests/fixture"])
s1 = s2 = None
try:
    time.sleep(0.2)

    # Client downloading big file does not block another incoming connection
    s1 = socket.create_connection((HOST, PORT), 10.0)
    s1.sendall(b"GET")

    start = time.monotonic()
    s2 = socket.create_connection((HOST, PORT), 10.0)
    s2.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    _ = s2.recv(1024)
    end = time.monotonic()
    if (end - start) > 2:
        print("Case 1: FAIL - Responded after", end - start)
        exit(1)
    print("Case 1: SUCCESS - Responded after", end - start)
finally:
    s1.close()
    s2.close()
    process.terminate()
    process.wait()
