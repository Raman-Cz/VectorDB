"""One HTTP connection to a server on this machine.

Every server is measured with this same client, so no product pays for a slower client library. It
sends one request and waits for the answer. It never repeats a request on its own: a repeated write
would hide a fault from the crash runs.
"""
import socket
import time

# vecwell and Qdrant close a connection after 5 s of silence. A new one is opened before that.
MAX_SILENCE_SECONDS = 3.0


class HttpError(Exception):
    """The server answered, and the answer is an error."""

    def __init__(self, status: int, body: bytes):
        super().__init__(f"HTTP {status}: {body[:300]!r}")
        self.status = status
        self.body = body


class HttpClient:
    def __init__(self, port: int, timeout: float = 600.0):
        self._address = ("127.0.0.1", port)
        self._timeout = timeout
        self._socket = None
        self._last_use = 0.0

    def request(self, method: str, path: str, body: bytes = b"") -> bytes:
        """Returns the body of the answer. Raises HttpError, or OSError if there is no complete answer."""
        head = (
            f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{self._address[1]}\r\n"
            f"Content-Type: application/json\r\nContent-Length: {len(body)}\r\n\r\n"
        )
        try:
            connection = self._connect()
            connection.sendall(head.encode() + body)
            status, answer = self._read_answer(connection)
        except OSError:
            self.close()
            raise
        self._last_use = time.monotonic()
        if status >= 300:
            raise HttpError(status, answer)
        return answer

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
            self._socket = None

    def _connect(self) -> socket.socket:
        if self._socket is not None and time.monotonic() - self._last_use > MAX_SILENCE_SECONDS:
            self.close()
        if self._socket is None:
            self._socket = socket.create_connection(self._address, self._timeout)
            self._socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return self._socket

    def _read_answer(self, connection: socket.socket) -> tuple[int, bytes]:
        data = b""
        while (end := data.find(b"\r\n\r\n")) < 0:
            data += self._receive(connection)
        head = data[:end].decode("latin-1").lower().split("\r\n")
        status = int(head[0].split(" ")[1])
        fields = dict(line.split(":", 1) for line in head[1:])
        if "content-length" not in fields:
            raise OSError("the answer has no Content-Length, and this client needs one")
        length = int(fields["content-length"])
        parts = [data[end + 4 :]]
        received = len(parts[0])
        while received < length:
            parts.append(self._receive(connection))
            received += len(parts[-1])
        if fields.get("connection", "").strip() == "close":
            self.close()
        return status, b"".join(parts)

    @staticmethod
    def _receive(connection: socket.socket) -> bytes:
        part = connection.recv(1 << 18)
        if not part:
            raise ConnectionResetError("the server closed the connection before the answer was complete")
        return part
