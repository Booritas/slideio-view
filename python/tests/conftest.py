from __future__ import annotations

from collections import deque

import pytest


class FakeTransport:
    """Records written lines and serves scripted reply lines in order."""

    def __init__(self) -> None:
        self.replies: deque[bytes] = deque()
        self.written: list[bytes] = []
        self.closed = False

    def write_line(self, data: bytes) -> None:
        self.written.append(data)

    def read_line(self, timeout: float) -> bytes:
        if not self.replies:
            raise TimeoutError("no scripted reply left")
        return self.replies.popleft()

    def close(self) -> None:
        self.closed = True


@pytest.fixture
def fake() -> FakeTransport:
    return FakeTransport()
