"""Запросы консоли DNO Recovery к ядру: хранилище образов и восстановление, начатое на самом хосте.

Канал Recovery - запросы ядра и ответы хоста, поэтому хост сам ядру не пишет: консоль кладёт запрос
в состояние агента, ядро видит его в ответе `agent-status` (наблюдение сеанса, `request`), выполняет
и возвращает ответ командой `store-reply` с тем же номером. Пока консоль ждёт ответа (`console`),
ядро опрашивает хост чаще.

Виды запросов:
- catalog - образы хранилища (core/hosts/clone/store.py), образы этого хоста первыми;
- verify {image} - сверка контрольных сумм потоков на сервере до восстановления;
- plan {image, keys, choices?} - варианты переноса отмеченных разделов образа на этот хост (план
  клонирования с одной целью по свежему анализу разметки): строка `rows` на раздел, у каждой свои
  варианты; `choices` {раздел: выбор} закрепляет выбор оператора, остальные разделы план раскладывает сам;
- plan {image, disk: {image, target, align}} - диск образа целиком на диск этого хоста (`image` внутри `disk` -
  путь диска образа, `target` - диск хоста, `align`: keep, last или spread - что делать с лишним местом диска
  назначения); ответ - сведения новой разметки `disk`, строки `rows` на раздел, `plan_hash`, `total`;
- restore {image, keys, choices, plan_hash} (или {image, disk, plan_hash}) - запуск клонирования из образа в сеансе Recovery (выбор
  закреплён у каждого раздела); сразу ответ `accepted` с объёмом потока, по окончании - ответ с номером
  `<id>:done`.
- iso_catalog - образы ISO папки установки хранилища (метка, размер LiveOS, причина, если не подходит);
- install {iso, lang, screen?} - установка системы с ISO хранилища через этот сеанс Recovery (установщик в памяти,
  как способ «DNO Recovery по сети» окна установки; `screen: false` - прямая загрузка ISO без экрана VNC
  dno-tool, установку ведёт человек за хостом); сразу ответ `accepted`, при сбое до запуска установщика -
  ответ `<id>:done` с ошибкой (после запуска Recovery уже заменён установщиком).
- save {keys, disks, name} - образ дисков этого хоста в хранилище: `disks` - диски целиком, `keys` - отдельные
  разделы других дисков, `name` - имя файла без расширения (пусто - имя хоста, диски и время); ответы как у
  restore (`accepted` с объёмом данных и именем файла, затем `<id>:done`).
- job_restore {job, target} - задание «диск из образа» (исполнитель задания Recovery): файл образа и выбор диска
  ядро берёт из своего задания (от хоста - только номер задания и путь диска в этой загрузке), строит план по
  свежему анализу и сверяет раскладку с подтверждённой в программе; ответы как у restore. Задание цели
  клонирования (мастер «Диски и резервные копии») ядро передаёт запуску клонирования, который ждёт эту цель:
  он сверяет план по разметке в Recovery и сам отвечает «<id>:done» после переноса.
Прежняя консоль присылает один раздел (`key`, `choice`) и читает поля первой строки плана в корне ответа.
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
from core.hosts.clone import images, plan as planner
from core.hosts.clone.remote import RemoteError
from protocol.recovery import IMAGE_MODE

log = logging.getLogger(__name__)

KINDS = ("catalog", "plan", "restore", "save", "iso_catalog", "install", "job_restore", "verify")
# Запросы без хранилища образов .dnoimg и клонирования.
ISO_KINDS = ("iso_catalog", "install")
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
        self._checks = threading.BoundedSemaphore(2)

    def busy(self, iid: str) -> bool:
        with self._lock:
            return iid in self._restoring

    def handle(self, session: Any, status: dict[str, Any]) -> None:
        """Вызывается наблюдением сеанса после каждого agent-status."""
        request = status.get("request")
        if not request:
            with self._lock:
                if self._seen.get(session.iid, "").startswith("verify:"):
                    self._seen.pop(session.iid, None)
        if not isinstance(request, dict) or not isinstance(request.get("id"), str) or not request["id"]:
            return
        with self._lock:
            token = ("verify:" if request.get("kind") == "verify" else "") + request["id"]
            if self._seen.get(session.iid) == token:
                return
            self._seen[session.iid] = token
        reply: dict[str, Any] = {"id": request["id"]}
        try:
            kind = request.get("kind")
            if kind not in KINDS:
                raise Invalid("Неизвестный запрос консоли")
            if self._service.image_store is None or (kind not in ISO_KINDS and self._service.clone is None):
                raise Invalid("Хранилище образов недоступно")
            if kind == "install":
                # Запуск занимает канал Recovery надолго: ответ уходит до запуска.
                self._install(session, request)
                return
            if kind == "verify":
                if not self._checks.acquire(blocking=False):
                    raise Busy("Сервер уже проверяет образы. Повторите позже.")
                try:
                    CtxThread(target=self._verify, args=(session, request, token),
                              name="recovery-verify", daemon=True).start()
                except Exception:
                    self._checks.release()
                    raise
                return
            reply.update({"catalog": self._catalog, "plan": self._plan, "restore": self._restore, "save": self._save,
                          "iso_catalog": self._iso_catalog, "job_restore": self._job_restore}[kind](session, request))
        except Exception as error:  # noqa: BLE001 - ошибка уходит в консоль хоста
            if not isinstance(error, (CoreError, RemoteError, ValueError)):
                log.exception("Запрос консоли Recovery")
            reply["error"] = _message(error)
        self.reply(session, reply)

    def _verify(self, session: Any, request: dict[str, Any], token: str) -> None:
        """Читаем по частям, не задерживая опрос Recovery. Отмена снимает запрос из agent-status."""
        reply = {"id": request["id"]}
        try:
            file = self._service.image_store.resolve(request.get("image"))
            path, data, members = images.read_manifest(str(file), None)
            count = total = 0
            for disk in data["disks"]:
                for part in disk["partitions"]:
                    stream = part.get("stream")
                    if not stream:
                        continue
                    if not stream.get("sha256"):
                        raise Invalid("В описании раздела нет контрольной суммы")
                    name = stream["file"]
                    source = images.FileSource(path, None, name, *members[name], stream["sha256"])
                    try:
                        source.start()
                        while source.read(images.READ):
                            with self._lock:
                                if session.link.closed or self._seen.get(session.iid) != token:
                                    return
                        if source.failure:
                            raise Invalid(source.failure)
                        total += source.done
                        count += 1
                    finally:
                        source.close()
            if not count:
                raise Invalid("Нет потоков разделов для проверки")
            reply.update(count=count, total=total)
        except Exception as error:
            reply["error"] = _message(error)
        finally:
            self._checks.release()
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
                          "own": own, "bytes": item["bytes"], "partitions": item["partitions"],
                          "disks": item["disks"]})
        items.sort(key=lambda i: not i["own"])
        return {**store.info(), "items": items[:CATALOG_MAX], "more": max(0, len(items) - CATALOG_MAX)}

    @staticmethod
    def _selection(request: dict[str, Any]) -> tuple[list[str], dict[str, str]]:
        """Отмеченные разделы образа и выбор оператора по разделам (новая и прежняя консоль)."""
        keys = request.get("keys")
        if keys is None and request.get("key") is not None:
            keys = [request.get("key")]
        if not isinstance(keys, list) or not keys or not all(isinstance(k, str) and k for k in keys):
            raise Invalid("Не выбран раздел образа")
        keys = list(dict.fromkeys(keys))
        choices = request.get("choices")
        if choices is None and isinstance(request.get("choice"), str) and request.get("choice"):
            choices = {keys[0]: request["choice"]}
        if choices is None:
            choices = {}
        if not isinstance(choices, dict) or not all(isinstance(k, str) and isinstance(v, str) for k, v in choices.items()):
            raise Invalid("Неверный выбор места")
        return keys, {k: v for k, v in choices.items() if k in keys and v}

    def _open(self, session: Any, request: dict[str, Any]) -> tuple[dict[str, Any], list[str], dict[str, str], dict[str, int]]:
        file = self._service.image_store.resolve(request.get("image"))
        summary = self._service.clone.open_image(str(file), None)
        keys, choices = self._selection(request)
        sizes: dict[str, int] = {}
        for disk in summary["inspect"]["disks"]:
            for part in disk["partitions"]:
                if part["key"] in keys:
                    if not part.get("available"):
                        raise Invalid(part.get("reason") or f"Раздел {part.get('path') or part['key']} нельзя восстановить")
                    sizes[part["key"]] = int((part.get("stream") or {}).get("bytes") or 0)
        missing = [k for k in keys if not sizes.get(k)]
        if missing:
            raise Invalid("В образе нет раздела " + ", ".join(missing))
        return summary, keys, choices, sizes

    def _compute(self, session: Any, summary: dict[str, Any], keys: list[str], choices: dict[str, str]) -> dict[str, Any]:
        body: dict[str, Any] = {"source": summary["id"], "partitions": [{"key": k} for k in keys],
                                "targets": [session.iid]}
        if choices:
            body["pins"] = {session.iid: dict(choices)}
        return self._service.clone.plan(body)

    @staticmethod
    def _row(row: dict[str, Any], target: dict[str, Any], size: int) -> dict[str, Any]:
        """Строка плана для консоли: варианты раздела (с перезагрузкой - выключены) и выбор плана."""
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
        chosen = str(row.get("choice") or "")
        active = row.get("action") in planner.ACTIVE and not chosen.startswith(REBOOT_CHOICES)
        return {"key": row.get("key") or "", "choices": choices, "choice": chosen, "action": row.get("action") or "",
                "active": active, "warnings": list(row.get("warnings") or []),
                "reason": row.get("reason") or ("" if active else target.get("reason") or ""),
                "mount": row.get("mount") or "", "size": row.get("size") or 0, "total": size,
                "fs_uuid": row.get("fs_uuid") or "", "keep_uuid": bool(row.get("keep_uuid"))}

    @staticmethod
    def _disk(request: dict[str, Any]) -> dict[str, str] | None:
        """Диск образа целиком на диск этого хоста: {image, target, align} или None."""
        disk = request.get("disk")
        if disk is None:
            return None
        if (not isinstance(disk, dict) or not isinstance(disk.get("image"), str) or not disk["image"]
                or not isinstance(disk.get("target"), str) or not disk["target"]):
            raise Invalid("Неверный диск образа или диск назначения")
        align = disk.get("align", "keep")
        if align not in planner.ALIGN_MODES:
            raise Invalid("Неверный способ выравнивания")
        return {"image": disk["image"], "target": disk["target"], "align": align}

    def _plan_disk(self, session: Any, request: dict[str, Any], disk: dict[str, str]) -> dict[str, Any]:
        """План восстановления диска образа целиком: сведения о новой разметке (`disk`) и строка на раздел."""
        file = self._service.image_store.resolve(request.get("image"))
        summary = self._service.clone.open_image(str(file), None)
        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        self._service.inspected(session.iid, data)
        plan = self._service.clone.plan({"source": summary["id"], "targets": [session.iid], "disk": disk})
        target = plan["targets"][0]
        sizes = {part["key"]: int((part.get("stream") or {}).get("bytes") or 0)
                 for image in summary["inspect"]["disks"] if image["path"] == disk["image"]
                 for part in image["partitions"]}
        rows = [self._row(row, target, sizes.get(row.get("key"), 0)) for row in target["rows"]]
        reason = (target.get("disk") or {}).get("reason") or target.get("reason") or ""
        return {"disk": target.get("disk") or {}, "rows": rows, "plan_hash": plan["plan_hash"],
                "active": not reason and bool(rows) and all(r["active"] for r in rows), "reason": reason,
                "total": sum(sizes.values()), "choices": [], "choice": "", "action": "free", "warnings": [],
                "mount": "", "size": 0}

    def _plan(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        disk = self._disk(request)
        if disk is not None:
            return self._plan_disk(session, request, disk)
        summary, keys, choices, sizes = self._open(session, request)
        # Свежая разметка: консоль показывает варианты по тому, что сейчас на дисках.
        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        self._service.inspected(session.iid, data)
        plan = self._compute(session, summary, keys, choices)
        target = plan["targets"][0]
        rows = [self._row(row, target, sizes.get(row.get("key"), 0)) for row in target["rows"]]
        first = rows[0]
        # Поля первой строки в корне ответа - для консоли, которая восстанавливает один раздел.
        return {**{k: first[k] for k in ("choices", "choice", "action", "warnings", "mount", "size")},
                "active": all(r["active"] for r in rows), "reason": first["reason"] or target.get("reason") or "",
                "rows": rows, "plan_hash": plan["plan_hash"], "total": sum(sizes.values())}

    def _restore_disk(self, session: Any, request: dict[str, Any], disk: dict[str, str]) -> dict[str, Any]:
        plan = self._plan_disk(session, request, disk)
        if not plan["active"]:
            raise Invalid(plan["reason"] or "Диск образа нельзя восстановить на этот диск")
        if plan["plan_hash"] != request.get("plan_hash"):
            raise Invalid("Разметка или образ изменились. Выберите диск заново")
        file = self._service.image_store.resolve(request.get("image"))
        summary = self._service.clone.open_image(str(file), None)
        body = {"action": "clone", "source": summary["id"], "targets": [session.iid], "disk": disk,
                "options": {"transport": "relay", "parallel": 1, "compression": "auto", "screen": False,
                            "confirm": True, "plan_hash": plan["plan_hash"]}}
        run_id = self._start(session, request, body, _Progress(self, session, str(request["id"]), summary["name"]))
        return {"accepted": True, "run_id": run_id, "total": plan["total"]}

    def _job_restore(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        """Перенос образа задания Recovery «диск из образа»: план по свежей разметке, сверка раскладки, запуск."""
        from core.hosts.partitions.service import layout_shape

        job_id = str(request.get("job") or "")
        spec = self._service.image_job(job_id)
        if spec is None or spec["iid"] != session.iid or (session.job or {}).get("id") != job_id:
            raise Invalid("Сервер не знает это задание восстановления (сервер перезапускался после передачи "
                          "задания): образ не передан, восстановите диск заново")
        if spec.get("clone") is not None:
            return self._job_clone(session, request, spec)
        target = request.get("target")
        if not isinstance(target, str) or not target.startswith("/dev/"):
            raise Invalid("Неверный диск задания")
        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        self._service.inspected(session.iid, data)
        summary = self._service.clone.open_image(spec["path"], spec["owner"])
        disk = dict(spec["disk"], target=target)
        plan = self._service.clone.plan({"source": summary["id"], "targets": [session.iid], "disk": disk})
        item = plan["targets"][0]
        info = item.get("disk") or {}
        reason = info.get("reason") or item.get("reason")
        if reason:
            raise Invalid(reason)
        if layout_shape(info.get("layout") or []) != spec["layout"]:
            raise Invalid("Разметка диска в DNO Recovery не совпадает с подтверждённой в программе: восстановление "
                          "не выполнялось")
        body = {"action": "clone", "source": summary["id"], "targets": [session.iid], "disk": disk,
                "options": {"transport": "relay", "parallel": 1, "compression": "auto", "screen": False,
                            "confirm": True, "plan_hash": plan["plan_hash"]}}
        total = sum(int((part.get("stream") or {}).get("bytes") or 0)
                    for image in summary["inspect"]["disks"] if image["path"] == disk["image"]
                    for part in image["partitions"] if part["key"] not in disk.get("skip", ()))
        with self._service.job_restore(session.iid):
            run_id = self._start(session, request, body, _Progress(self, session, str(request["id"]), summary["name"]))
        return {"accepted": True, "run_id": run_id, "total": total}

    def _job_clone(self, session: Any, request: dict[str, Any], spec: dict[str, Any]) -> dict[str, Any]:
        """Задание цели клонирования: свежая разметка в Recovery, пути дисков и разделов этой загрузки, затем запрос
        уходит запуску клонирования (он ждёт цель и выполняет перенос; итог - ответ «:done»)."""
        from core.hosts.partitions import model

        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        try:
            mapping = model.path_map(spec.get("disks") or [], data)
        except model.ModelError as error:
            raise Invalid(f"Диски хоста не совпадают с заданием: {error}") from None
        return spec["clone"](session, request, data, mapping, self.reply)

    def _restore(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        iid = session.iid
        disk = self._disk(request)
        if disk is not None:
            return self._restore_disk(session, request, disk)
        summary, keys, choices, sizes = self._open(session, request)
        for key in keys:
            choice = choices.get(key) or ""
            if not choice or choice.startswith(REBOOT_CHOICES):
                raise Invalid("Не выбрано, куда восстановить раздел " + key)
        plan = self._compute(session, summary, keys, choices)
        for row in plan["targets"][0]["rows"]:
            if row.get("choice") != choices.get(row.get("key")) or row.get("action") not in planner.ACTIVE:
                raise Invalid(row.get("reason") or "Выбранный вариант недоступен")
        if plan["plan_hash"] != request.get("plan_hash"):
            raise Invalid("Разметка или образ изменились. Выберите разделы заново")
        body = {"action": "clone", "source": summary["id"], "partitions": [{"key": k} for k in keys],
                "targets": [iid], "pins": {iid: {k: choices[k] for k in keys}}, "allow_reboot": False,
                "options": {"transport": "relay", "parallel": 1, "compression": "auto", "screen": False,
                            "confirm": True, "plan_hash": plan["plan_hash"]}}
        run_id = self._start(session, request, body, _Progress(self, session, str(request["id"]), summary["name"]))
        return {"accepted": True, "run_id": run_id, "total": sum(sizes.values())}

    def _start(self, session: Any, request: dict[str, Any], body: dict[str, Any], watch: _Progress) -> str:
        """Запуск переноса в сеансе Recovery: один на хост, итог уходит консоли через watch."""
        iid = session.iid
        with self._lock:
            if iid in self._restoring:
                raise Busy("Операция с образом уже идёт")
            self._restoring.add(iid)
        run_id = uuid.uuid4().hex
        try:
            self._service.clone.start(f"recovery:{iid}", {**body, "run_id": run_id, IMAGE_MODE: True}, None,
                                      watch.event)
        except Exception:
            with self._lock:
                self._restoring.discard(iid)
            raise
        self._service.agents.update(session, phase=f"{watch.title} {watch.name}")
        return run_id

    def _save(self, session: Any, request: dict[str, Any]) -> dict[str, Any]:
        keys, disks = request.get("keys") or [], request.get("disks") or []
        for items in (keys, disks):
            if not isinstance(items, list) or not all(isinstance(i, str) and i for i in items):
                raise Invalid("Неверный список разделов")
        if not keys and not disks:
            raise Invalid("Не выбраны разделы")
        data = session.link.inspect(session.boot_id)
        self._service.remember(session.iid, data)
        self._service.inspected(session.iid, data)
        name = str(request.get("name") or "").strip()
        if not name:
            host = self._own(session.iid)[0] or str(data.get("hostname") or "") or "recovery"
            devices = "-".join(str(d).rsplit("/", 1)[-1] for d in [*disks, *keys][:4])
            name = f"{host}_{devices}_{time.strftime('%Y-%m-%d_%H-%M')}"
        file = self._service.image_store.new_file(name)
        selected = set(keys)
        total = sum(int(part.get("used") or 0) for disk in data.get("disks") or []
                    for part in disk.get("partitions") or []
                    if disk.get("path") in disks or part.get("key") in selected)
        body = {"action": "save_image", "source": session.iid, "partitions": [{"key": k} for k in keys],
                "disk": list(disks) or None, "image": {"path": str(file)}, "options": {"compression": "auto"}}
        watch = _Progress(self, session, str(request["id"]), file.stem, saving=True, file=file)
        run_id = self._start(session, request, body, watch)
        return {"accepted": True, "run_id": run_id, "total": total, "file": file.name}

    def _iso_catalog(self, _session: Any, _request: dict[str, Any]) -> dict[str, Any]:
        store = self._service.image_store
        items = [{k: item[k] for k in ("iso", "name", "label", "size", "live_size", "modified", "error")}
                 for item in store.isos()]
        info = store.info()
        return {"directory": info["iso_directory"], "exists": info["iso_exists"], "items": items[:CATALOG_MAX],
                "more": max(0, len(items) - CATALOG_MAX)}

    def _install(self, session: Any, request: dict[str, Any]) -> None:
        identifier = str(request["id"])
        file = self._service.image_store.resolve_iso(request.get("iso"))
        lang = request.get("lang") or "ru_RU"
        screen = request.get("screen") is not False
        run_id = uuid.uuid4().hex
        body = {"run_id": run_id, "action": "install", "iid": session.iid, "via": "recovery", "iso": str(file),
                "lang": lang, "screen": screen, "confirm": True}

        def finished(result: dict[str, Any]) -> None:
            if result.get("ok") or session.link.closed:
                return
            self.reply(session, {"id": identifier + ":done", "done": True, "ok": False,
                                 "error": result.get("error") or "Ошибка запуска установщика"})

        # Проверка образа и хоста до ответа: ошибка уходит консоли обычным ответом.
        self._service.start(f"recovery:{session.iid}", body, None, on_finish=finished, defer=True)
        self.reply(session, {"id": identifier, "accepted": True, "run_id": run_id, "name": file.name})
        self._service.release_deferred(run_id)

    def _finished(self, watch: _Progress, ok: bool, error: str, warnings: list[str]) -> None:
        session = watch.session
        with self._lock:
            self._restoring.discard(session.iid)
        text = f"{watch.title}: завершено" if ok else f"{watch.title}: {error or 'ошибка'}"
        if not session.link.closed:
            self._service.agents.update(session, phase=text)
            reply = {"id": watch.request_id + ":done", "done": True, "ok": ok, "error": error, "warnings": warnings,
                     "title": watch.title}
            if ok and watch.file is not None:
                try:
                    reply["bytes"] = watch.file.stat().st_size
                except OSError:
                    pass
            self.reply(session, reply)


class _Progress:
    """Наблюдатель запуска клонирования: фаза сеанса для окон и итог для консоли хоста."""

    def __init__(self, owner: ConsoleRequests, session: Any, request_id: str, name: str, *,
                 saving: bool = False, file: Any = None) -> None:
        self.owner = owner
        self.session = session
        self.request_id = request_id
        self.name = name
        self.title = "Сохранение в образ" if saving else "Восстановление из образа"
        self.file = file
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
                text = f"{self.title} {self.name}: {phase}"
                if isinstance(percent, (int, float)):
                    text += f", {int(percent)}%"
                # Публикация события - короткое действие, наблюдатель вызывается под замком запуска.
                self.owner._service.agents.update(self.session, phase=text)
        elif kind == "clone.finished":
            ok = self.state.get("state") == "done" and not data.get("aborted")
            error = str(self.state.get("error") or ("Отменено" if data.get("aborted") else ""))
            warnings = [str(w) for w in self.state.get("warnings") or []]
            CtxThread(target=self.owner._finished, args=(self, ok, error, warnings),
                      name="recovery-console", daemon=True).start()
