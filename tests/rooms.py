"""Exercise the Linux server and CLI over localhost with real TCP sockets."""

import os
import re
import select
import socket
import struct
import subprocess
import sys
from contextlib import ExitStack, contextmanager


def frame(kind, payload=b""):
    return struct.pack("!HB", 1 + len(payload), kind) + payload


def join(room):
    return frame(1, struct.pack("!I", room))


def move(x, y):
    return frame(2, struct.pack("!ii", x, y))


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        check(chunk, "unexpected TCP EOF")
        data.extend(chunk)
    return bytes(data)


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def receive(sock, kind):
    length, = struct.unpack("!H", read_exact(sock, 2))
    check(1 <= length <= 64, f"unexpected frame length {length}")
    body = read_exact(sock, length)
    check(body[0] == kind, f"expected type {kind:#x}, got {body.hex()}")
    return body[1:]


def joined(sock, room):
    actual, client = struct.unpack("!II", receive(sock, 0x81))
    check(actual == room and client > 0, "invalid join response")
    return client


def expect_error(sock, code):
    check(receive(sock, 0xff) == struct.pack("!I", code), f"expected error {code}")


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=3)


def test_rooms(port):
    with ExitStack() as stack:
        a, b, c = (stack.enter_context(connect(port)) for _ in range(3))
        request = join(7)
        a.sendall(request[:1])
        check(not select.select([a], [], [], 0.05)[0], "server accepted an incomplete header")
        a.sendall(request[1:4])
        check(not select.select([a], [], [], 0.05)[0], "server accepted an incomplete body")
        a.sendall(request[4:])
        a_id = joined(a, 7)
        b.sendall(join(7) + move(-2, 3))
        b_id = joined(b, 7)
        check(a_id != b_id, "duplicate client IDs")
        check(receive(a, 0x82) == struct.pack("!Iii", b_id, -2, 3), "coalesced move was lost")
        c.sendall(join(8))
        c_id = joined(c, 8)

        a.sendall(move(10, -20) + move(-2147483648, 2147483647))
        for x, y in ((10, -20), (-2147483648, 2147483647)):
            check(receive(b, 0x82) == struct.pack("!Iii", a_id, x, y), "incorrect position broadcast")
        # These replies are queued behind any erroneous earlier position broadcast.
        a.sendall(join(7))
        c.sendall(join(8))
        expect_error(a, 2)
        expect_error(c, 2)

        b.sendall(frame(3) + move(1, 2))
        check(receive(b, 0x83) == b"", "invalid leave acknowledgement")
        expect_error(b, 3)
        check(receive(a, 0x84) == struct.pack("!I", b_id), "explicit leave did not notify peers")
        b.sendall(join(8) + move(21, -24))
        check(joined(b, 8) == b_id, "rejoin changed the connection ID")
        check(receive(c, 0x82) == struct.pack("!Iii", b_id, 21, -24), "move did not reach new room")
        a.sendall(join(7))
        expect_error(a, 2)

        b.close()
        check(receive(c, 0x84) == struct.pack("!I", b_id), "TCP close did not remove room member")
        with connect(port) as newcomer:
            newcomer.sendall(join(8))
            newcomer_id = joined(newcomer, 8)
            check(newcomer_id not in {a_id, b_id, c_id}, "connection ID was reused")
            c.sendall(move(100, 200))
            check(receive(newcomer, 0x82) == struct.pack("!Iii", c_id, 100, 200), "room failed after close")
            newcomer.sendall(frame(2) + frame(0x7f) + join(0))
            for _ in range(3):
                expect_error(newcomer, 1)
            newcomer.sendall(struct.pack("!H", 65))
            check(newcomer.recv(1) == b"", "oversize frame did not close connection")
            check(receive(c, 0x84) == struct.pack("!I", newcomer_id), "invalid frame did not remove member")
        a.sendall(join(7))
        expect_error(a, 2)
    print("PASS TCP fragmentation, coalescing, room isolation, rejoin, and disconnect cleanup")


@contextmanager
def running(*args, **kwargs):
    with subprocess.Popen(args, stdout=subprocess.PIPE, bufsize=0, **kwargs) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def read_line(process):
    check(select.select([process.stdout], [], [], 4)[0], "timed out waiting for process output")
    line = process.stdout.readline()
    check(line, f"process closed stdout (status {process.poll()})")
    return line.decode().rstrip("\r\n")


def test_cli(binary, port):
    with connect(port) as peer, running(binary, str(port), stdin=subprocess.PIPE) as cli:
        peer.sendall(join(42))
        peer_id = joined(peer, 42)
        check(read_line(cli).startswith("Commands: "), "CLI did not show commands")
        os.write(cli.stdin.fileno(), b"join 42\nmove -18 5\n")
        match = re.fullmatch(r"Joined room 42 as client ([1-9]\d*)", read_line(cli))
        check(match, "CLI did not decode join confirmation")
        cli_id = int(match[1])
        check(receive(peer, 0x82) == struct.pack("!Iii", cli_id, -18, 5), "CLI did not send position")
        peer.sendall(move(9, -11))
        check(read_line(cli) == f"Client {peer_id} moved to (9, -11)", "CLI did not display peer position")
        os.write(cli.stdin.fileno(), b"leave\n")
        check(read_line(cli) == "Left room", "CLI did not display leave confirmation")
        check(receive(peer, 0x84) == struct.pack("!I", cli_id), "CLI leave was not broadcast")
        os.write(cli.stdin.fileno(), b"quit\n")
        check(cli.wait(timeout=3) == 0, "CLI failed to exit cleanly")
    print("PASS CLI join, move, receive, leave, and quit")


if __name__ == "__main__":
    with running(sys.argv[1], "0") as server:
        match = re.fullmatch(r"Listening on 127\.0\.0\.1:(\d+)", read_line(server))
        check(match, "server did not report an ephemeral port")
        port = int(match[1])
        test_rooms(port)
        test_cli(sys.argv[2], port)
