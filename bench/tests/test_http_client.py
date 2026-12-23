"""The client must never repeat a request and never invent an answer: the crash runs depend on it."""
import socket
import threading
import unittest

from bench.common.http_client import HttpClient, HttpError


class ScriptedServer:
    """Gives one prepared answer to each request, and counts requests and connections."""

    def __init__(self, answers: list[bytes]):
        self.answers = answers
        self.requests = self.connections = 0
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self) -> None:
        while True:
            connection, _ = self.listener.accept()
            self.connections += 1
            while connection.recv(65536):
                self.requests += 1
                answer = self.answers.pop(0)
                connection.sendall(answer)
                if b"close" in answer or len(answer) < 20:
                    break
            connection.close()


def ok(body: bytes, more: bytes = b"") -> bytes:
    return b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n%s\r\n" % (len(body), more) + body


class Client(unittest.TestCase):
    def test_two_requests_use_one_connection(self):
        server = ScriptedServer([ok(b"one"), ok(b"two")])
        client = HttpClient(server.port, timeout=5)
        self.assertEqual([client.request("GET", "/"), client.request("POST", "/", b"{}")], [b"one", b"two"])
        self.assertEqual((server.requests, server.connections), (2, 1))

    def test_an_error_status_is_raised_with_its_body(self):
        server = ScriptedServer([b"HTTP/1.1 429 Too Many\r\nContent-Length: 4\r\n\r\nbusy"])
        with self.assertRaises(HttpError) as caught:
            HttpClient(server.port, timeout=5).request("GET", "/")
        self.assertEqual((caught.exception.status, caught.exception.body), (429, b"busy"))

    def test_a_connection_that_ends_early_is_an_error_and_is_not_repeated(self):
        for broken in (b"HTTP/1.1 200", b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\nx: close\r\n\r\nhalf"):
            server = ScriptedServer([broken, ok(b"a repeated request would get this")])
            with self.assertRaises(OSError):
                HttpClient(server.port, timeout=5).request("PUT", "/", b"{}")
            self.assertEqual(server.requests, 1)

    def test_after_connection_close_the_next_request_opens_a_new_one(self):
        server = ScriptedServer([ok(b"one", b"Connection: close\r\n"), ok(b"two")])
        client = HttpClient(server.port, timeout=5)
        self.assertEqual([client.request("GET", "/"), client.request("GET", "/")], [b"one", b"two"])
        self.assertEqual(server.connections, 2)


if __name__ == "__main__":
    unittest.main()
