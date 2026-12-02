"""Итог операции с хостом: успех, причина для показа и полный вывод для подсказки."""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True)
class Outcome:
    ok: bool
    error: str = ""
    detail: str = ""

    def to_dict(self) -> dict:
        return {"ok": self.ok, "error": self.error, "detail": self.detail}
