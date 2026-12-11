"""Запросы консоли DNO Recovery к ядру: хранилище образов и восстановление, начатое на самом хосте.

Канал Recovery - запросы ядра и ответы хоста, поэтому хост сам ядру не пишет: консоль кладёт запрос
в состояние агента, ядро видит его в ответе `agent-status` (наблюдение сеанса, `request`), выполняет
и возвращает ответ командой `store-reply` с тем же номером. Пока консоль ждёт ответа (`console`),
ядро опрашивает хост чаще.

Виды запросов:
- catalog - образы хранилища (core/hosts/clone/store.py), образы этого хоста первыми;
- plan {image, key, choice?} - варианты переноса раздела образа на этот хост (план клонирования
  с одной целью по свежему анализу разметки);
- restore {image, key, choice, plan_hash} - запуск клонирования из образа в сеансе Recovery;
  сразу ответ `accepted` с объёмом потока, по окончании - ответ с номером `<id>:done`.
Ход восстановления виден окнам в фазе сеанса (событие partitions.agent).
"""

from __future__ import annotations

import base64
import json
import logging
import threading
import time
import uuid
from typing import Any

from core.context import CtxThread
from core.errors import Busy, CoreError, Invalid
from core.hosts.clone import plan as planner
from core.hosts.clone.remote import RemoteError
from protocol.recovery import IMAGE_MODE

log = logging.getLogger(__name__)

KINDS = ("catalog", "plan", "restore")
CATALOG_MAX = 300
PHASE_INTERVAL = 1.0
# Варианты плана, недоступные в Recovery (перезагрузка хоста).
REBOOT_CHOICES = ("replace_reboot:",)


def _encode(data: dict[str, Any]) -> str:
    return base64.b64encode(json.dumps(data, ensure_ascii=False).encode("utf-8")).decode("ascii")


def _message(error: BaseException) -> str:
    if isinstance(error, (CoreError, RemoteError, ValueError)):
        return str(error)
    return f"{type(error).__name__}: {error}"


class ConsoleRequests:
    def __init__(self, service: Any) -> None:
        self._service = service
        self._lock = threading.Lock()
        self._seen: dict[str, str] = {}
        self._restoring: set[str] = set()

    def busy(self, iid: str) -> bool:
        with self._lock:
            return iid in self._restoring

    def handle(self, session: Any, status: dict[str, Any]) -> None:
        """Вызывается наблюдением сеанса после каждого agent-status."""
        request = status.get("request")
        if not isinstance(request, dict) or not isinstance(request.get("id"), str) or not request["id"]:
            return
        with self._lock:
            if self._seen.get(session.iid) == request["id"]:
                return
            self._seen[session.iid] = request["id"]
        reply: dict[str, Any] = {"id": request["id"]}
        try:
            kind = request.get("kind")
            if kind not in KINDS:
                raise Invalid("Неизвестный запрос консоли")
            if self._service.clone is None or self._service.image_store is None:
                raise Invalid("Хранилище образов недоступно")
            reply.update({"catalog": self._catalog, "plan": self._plan, "restore": self._restore}[kind](
                session, request))
        except Exception as error:  # noqa: BLE001 - ошибка уходит в консоль хоста
            if not isinstance(error, (CoreError, RemoteError, ValueError)):
                log.exception("Запрос консоли Recovery")
            reply["error"] = _message(error)
        self.reply(session, reply)

    def reply(self, session: Any, reply: dict[str, Any]) -> None:
        try:
            session.link.run_script(["store-reply", _encode(reply)], timeout=30)
        except RemoteError as error:
            log.warning("Ответ консоли Recovery %s не доставлен: %s", session.iid, error)

    # ------------------------------------------------------------------ запросы

    def _own(self, iid: str) -> tuple[str, str]:
        try:
            device = self._service._device(iid)
            return device.name or "", device.host or ""
        except Exception:  # noqa: BLE001 - хоста уже нет в списке
            return "", ""

    def _catalog(self, session: Any, _request: dict[str, Any]) -> dict[str, Any]:
        store = self._service.image_store
        name, address = self._own(session.iid)
        items = []
        for item in store.items():
            if item["error"] or not item["partitions"]:
                continue
            source = item["source"]
            own = bool((name and source.get("name") == name) or (address and source.get("host") == address))
            items.append({"image": item["rel"], "name": item["name"], "created": item["created"],
                          "host": source.get("name") or source.get("hostname") or source.get("host") or "",
                          "own": own, "bytes": item["bytes"], "partitions": item["partitions"]})
        items.sort(key=lambda i: not i["own"])
        return {**store.info(), "items": items[:CATALOG_MAX], "more": max(0, len(items) - CATALOG_MAX)}

    def _open(self, session: Any, request: dict[str, Any]) -> tuple[dict[str, Any], str, int]:
        file = self._service.image_store.resolve(request.get("image"))
        summary = self._service.clone.open_image(str(file), None)
        key = request.get("key")
        if not isinstance(key, str) or not key:
            raise Invalid("Не выбран раздел образа")
        total = 0
        for disk in summary["inspect"]["disks"]:
            for part in disk["partitions"]:
                if part["key"] == key:
                    if not part.get("available"):
                        raise Invalid(part.get("reason") or "Раздел нельзя восстановить")
                    total = int((part.get("stream") or {}).get("bytes") or 0)
        if not total:
            raise Invalid("В образе нет этого раздела")
        return summary, key, total

    def _compute(self, session: Any, summary: dict[str, Any], key: str, choice: Any) -> dict[str, Any]:
        body: dict[str, Any] = {"source": summary["id"], "partitions": [{"key": key}], "targets": [session.iid]}
        if isinstance(choice, str) and choice:
            body["pins"] = {session.iid: {key: choice}}
        return self._service.clone.plan(body)

    def _plan(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        summary, key, total = self._open(session, request)
        # Свежая разметка: консоль показывает варианты по тому, что сейчас на дисках.
        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        self._service.inspected(session.iid, data)
        plan = self._compute(session, summary, key, request.get("choice"))
        target = plan["targets"][0]
        row = target["rows"][0]
        choices = []
        for choice in row.get("choices") or []:
            value = str(choice.get("value") or "")
            if not value or value.split(":", 1)[0] not in ("replace", "replace_live", "replace_reboot",
                                                                         "free", "merge"):
                continue
            enabled = bool(choice.get("enabled"))
            reason = str(choice.get("reason") or "")
            if value.startswith(REBOOT_CHOICES):
                enabled, reason = False, "В Recovery недоступно: нужна перезагрузка"
            choices.append({"value": value, "text": str(choice.get("text") or value), "enabled": enabled,
                            "reason": reason})
        return {"choices": choices, "choice": row.get("choice") or "", "action": row.get("action") or "",
                "active": row.get("action") in planner.ACTIVE, "warnings": list(row.get("warnings") or []),
                "reason": row.get("reason") or target.get("reason") or "", "plan_hash": plan["plan_hash"],
                "mount": row.get("mount") or "", "size": row.get("size") or 0, "total": total}

    def _restore(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        iid = session.iid
        choice = request.get("choice")
        if not isinstance(choice, str) or not choice or choice.startswith(REBOOT_CHOICES):
            raise Invalid("Не выбрано, куда восстановить")
        summary, key, total = self._open(session, request)
        plan = self._compute(session, summary, key, choice)
        row = plan["targets"][0]["rows"][0]
        if row.get("choice") != choice or row.get("action") not in planner.ACTIVE:
            raise Invalid(row.get("reason") or "Выбранный вариант недоступен")
        if plan["plan_hash"] != request.get("plan_hash"):
            raise Invalid("Разметка или образ изменились. Выберите раздел заново")
        with self._lock:
            if iid in self._restoring:
                raise Busy("Восстановление уже идёт")
            self._restoring.add(iid)
        run_id = uuid.uuid4().hex
        watch = _Progress(self, session, str(request["id"]), summary["name"])
        body = {"run_id": run_id, "action": "clone", "source": summary["id"], "partitions": [{"key": key}],
                "targets": [iid], "pins": {iid: {key: choice}}, "allow_reboot": False, IMAGE_MODE: True,
                "options": {"transport": "relay", "parallel": 1, "compression": "auto", "screen": False,
                            "confirm": True, "plan_hash": plan["plan_hash"]}}
        try:
            self._service.clone.start(f"recovery:{iid}", body, None, watch.event)
        except Exception:
            with self._lock:
                self._restoring.discard(iid)
            raise
        self._service.agents.update(session, phase=f"Восстановление из образа {summary['name']}")
        return {"accepted": True, "run_id": run_id, "total": total}

    def _finished(self, session: Any, request_id: str, ok: bool, error: str, warnings: list[str]) -> None:
        with self._lock:
            self._restoring.discard(session.iid)
        text = "Восстановление из образа завершено" if ok else f"Восстановление из образа: {error or 'ошибка'}"
        if not session.link.closed:
            self._service.agents.update(session, phase=text)
            self.reply(session, {"id": request_id + ":done", "done": True, "ok": ok, "error": error,
                                 "warnings": warnings})


class _Progress:
    """Наблюдатель запуска клонирования: фаза сеанса для окон и итог для консоли хоста."""

    def __init__(self, owner: ConsoleRequests, session: Any, request_id: str, name: str) -> None:
        self.owner = owner
        self.session = session
        self.request_id = request_id
        self.name = name
        self.state: dict[str, Any] = {}
        self.shown = 0.0

    def event(self, kind: str, data: dict[str, Any]) -> None:
        if kind == "clone.hosts":
            for item in data.get("items") or []:
                if item.get("iid") == self.session.iid:
                    self.state.update({k: v for k, v in item.items() if k != "inspect"})
            now = time.monotonic()
            if now - self.shown >= PHASE_INTERVAL:
                self.shown = now
                phase = str(self.state.get("phase") or "")
                percent = self.state.get("percent")
                text = f"Восстановление из образа {self.name}: {phase}"
                if isinstance(percent, (int, float)):
                    text += f", {int(percent)}%"
                # Публикация события - короткое действие, наблюдатель вызывается под замком запуска.
                self.owner._service.agents.update(self.session, phase=text)
        elif kind == "clone.finished":
            ok = self.state.get("state") == "done" and not data.get("aborted")
            error = str(self.state.get("error") or ("Отменено" if data.get("aborted") else ""))
            warnings = [str(w) for w in self.state.get("warnings") or []]
            CtxThread(target=self.owner._finished, args=(self.session, self.request_id, ok, error, warnings),
                      name="recovery-console", daemon=True).start()
