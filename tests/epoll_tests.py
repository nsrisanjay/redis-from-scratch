#!/usr/bin/env python3
"""Exercise concurrent RESP connections against a running development server."""

import argparse
import select
import socket
import unittest
import uuid

from integration import Client, encode_command, read_reply


class EventLoopTests(unittest.TestCase):
    def connect(self):
        client = Client(self.host, self.port, self.timeout)
        self.addCleanup(client.close)
        return client

    def ping(self, client, message):
        self.assertEqual(client.command("PING", message), (b"$", message))

    def test_idle_client_does_not_block_another(self):
        first = self.connect()
        self.ping(first, b"ready")
        second = self.connect()
        self.ping(second, b"second")
        self.ping(first, b"still connected")

    def test_partial_requests_have_independent_buffers(self):
        first, second = self.connect(), self.connect()
        one = encode_command("PING", b"one")
        two = encode_command("PING", b"two")
        # A complete command before each fragment confirms that client is active.
        for client, request in ((first, one), (second, two)):
            client.socket.sendall(encode_command("PING") + request[:-4])
            self.assertEqual(read_reply(client.stream), (b"+", b"PONG"))
        self.ping(self.connect(), b"unblocked")
        for client, request, value in ((second, two, b"two"), (first, one, b"one")):
            client.socket.sendall(request[-4:])
            self.assertEqual(read_reply(client.stream), (b"$", value))

    def test_concurrent_pipelines_preserve_order_and_recipient(self):
        clients = [self.connect() for _ in range(24)]
        for index, client in enumerate(clients):
            client.socket.sendall(b"".join(
                encode_command("PING", f"{index}/{seq}") for seq in range(64)
            ))
        for seq in range(64):
            for index, client in enumerate(clients):
                self.assertEqual(read_reply(client.stream),
                                 (b"$", f"{index}/{seq}".encode()),
                                 f"client {index}, reply {seq}")

    def test_disconnect_mid_request_and_reconnect(self):
        survivor = self.connect()
        self.ping(survivor, b"ready")
        for _ in range(8):
            with Client(self.host, self.port, self.timeout) as transient:
                transient.socket.sendall(encode_command("PING") +
                                         encode_command("PING", "unfinished")[:-5])
                self.assertEqual(read_reply(transient.stream), (b"+", b"PONG"))
            self.ping(survivor, b"alive")
        self.ping(self.connect(), b"fresh")

    def test_slow_reader_and_shared_keyspace(self):
        peer = self.connect()
        key = "epoll:" + uuid.uuid4().hex
        value = b"x" * 2048
        self.assertEqual(peer.command("SET", key, value), (b"+", b"OK"))
        self.addCleanup(peer.command, "DEL", key)
        slow = self.connect()
        slow.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        # Queue about 8 MiB of replies, leaving the reader paused.
        count = 4096
        slow.socket.sendall(encode_command("GET", key) * count + encode_command("PING"))
        ready, _, _ = select.select([slow.socket], [], [], self.timeout)
        self.assertTrue(ready, "slow client received no data")
        for _ in range(10):
            self.ping(peer, b"responsive")
        for index in range(count):
            self.assertEqual(read_reply(slow.stream), (b"$", value), f"reply {index}")
        self.assertEqual(read_reply(slow.stream), (b"+", b"PONG"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=6969)
    parser.add_argument("--timeout", type=float, default=3.0)
    args = parser.parse_args()
    EventLoopTests.host = args.host
    EventLoopTests.port = args.port
    EventLoopTests.timeout = args.timeout
    unittest.main(argv=[parser.prog], verbosity=2)
