"""Маршруты службы ядра (окно «Настройки ядра», вкладка «Состояние»): только состояние.

Действия над службой (запуск, остановка, автозапуск, установка, удаление) выполняет программа: права
есть у неё, а ядро их не имеет (с пользовательскими данными оно их сбрасывает, runtime пользователя
в службе машинных прав не получает), и запрос прав идёт в сеансе человека, где есть агент polkit.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

from fastapi import FastAPI

from protocol import API_PREFIX

if TYPE_CHECKING:
    from core.runtime import CoreRuntime


def register_daemon_routes(app: FastAPI, runtime: "CoreRuntime", auth: list) -> None:
    from core.service import manager

    @app.get(f"{API_PREFIX}/daemon", dependencies=auth)
    def daemon_status() -> dict:
        data = manager.status()
        data["service_mode"] = runtime.service_mode
        data["key_count"] = len(runtime.core_keys()["keys"]) if data.get("running") or runtime.storage_kind == "system" else 0
        return data
