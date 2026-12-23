"""Starts, stops and kills the servers that are compared. All of them listen on 127.0.0.1 only."""
import os
import pathlib
import signal
import socket
import subprocess
import sys
import time

from bench.common.http_client import HttpClient, HttpError

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
VECWELL = pathlib.Path(os.environ.get("VECWELL_BINARY", REPOSITORY / "build/release/vecwell"))
QDRANT = pathlib.Path(os.environ.get("QDRANT_BINARY", REPOSITORY.parents[1] / "third_party/qdrant-bin/qdrant"))


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Server:
    """A server process for one folder. `ready_path` answers with success when the server can work."""

    ready_path = "/"

    def __init__(self, folder: pathlib.Path):
        # An absolute path, because some servers run in a work folder of their own.
        self.folder = pathlib.Path(folder).absolute()
        self.port = 0
        self.process = None
        self.log_path = self.folder.with_name(self.folder.name + ".log")

    def command(self) -> list[str]:
        raise NotImplementedError

    def environment(self) -> dict[str, str]:
        return {}

    def spawn(self) -> None:
        """Starts the process and does not wait."""
        self.folder.parent.mkdir(parents=True, exist_ok=True)
        self.port = free_port()
        with open(self.log_path, "ab") as log:
            self.process = subprocess.Popen(
                self.command(), env={**os.environ, **self.environment()}, cwd=self.folder.parent, stdout=log, stderr=log
            )

    def start(self, timeout: float = 120.0) -> None:
        """Returns when the server answers. Raises RuntimeError if it stops or does not answer in time."""
        self.spawn()
        self.wait_until_ready(timeout)

    def wait_until_ready(self, timeout: float = 120.0) -> None:
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if self.process.poll() is not None:
                raise RuntimeError(f"the server stopped with code {self.process.returncode}. Its last words: {self.last_words()}")
            client = HttpClient(self.port, timeout=5)
            try:
                client.request("GET", self.ready_path)
                return
            except (OSError, HttpError):
                time.sleep(0.005)
            finally:
                client.close()
        raise RuntimeError(f"the server did not answer within {timeout} s. Its last words: {self.last_words()}")

    def stop(self) -> None:
        """Asks the server to end, as a user does with Ctrl-C."""
        if self.process is not None and self.process.poll() is None:
            self.process.send_signal(signal.SIGINT)
            self.process.wait(timeout=300)

    def kill(self) -> None:
        """kill -9. The process gets no chance to save anything."""
        self.process.kill()
        self.process.wait()

    def last_words(self) -> str:
        return self.log_path.read_bytes()[-1500:].decode("utf-8", "replace")


class VecwellServer(Server):
    ready_path = "/v1/health"

    def command(self) -> list[str]:
        return [str(VECWELL), "serve", str(self.folder), "--port", str(self.port)]


class QdrantServer(Server):
    ready_path = "/readyz"

    def __init__(self, folder: pathlib.Path, settings: dict[str, str] | None = None):
        super().__init__(folder)
        self.settings = settings or {}
        self.grpc_port = 0

    def command(self) -> list[str]:
        return [str(QDRANT)]

    def environment(self) -> dict[str, str]:
        self.grpc_port = free_port()
        return {
            "QDRANT__TELEMETRY_DISABLED": "true",
            "QDRANT__SERVICE__HOST": "127.0.0.1",
            "QDRANT__SERVICE__HTTP_PORT": str(self.port),
            "QDRANT__SERVICE__GRPC_PORT": str(self.grpc_port),
            "QDRANT__STORAGE__STORAGE_PATH": str(self.folder),
            "QDRANT__STORAGE__SNAPSHOTS_PATH": str(self.folder) + ".snapshots",
            **self.settings,
        }


class ChromaServer(Server):
    ready_path = "/api/v2/heartbeat"

    def command(self) -> list[str]:
        program = pathlib.Path(sys.executable).with_name("chroma")
        return [str(program), "run", "--path", str(self.folder), "--host", "127.0.0.1", "--port", str(self.port)]

    def environment(self) -> dict[str, str]:
        return {"ANONYMIZED_TELEMETRY": "False"}
