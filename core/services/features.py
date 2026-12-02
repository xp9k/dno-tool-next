"""Функции хостов из панелей и меню: запуск на группе хостов, итог каждого - событием.

Клиент отправляет функцию и хосты (`POST /features/run`), ядро сразу отвечает числом
запущенных и выполняет функцию на хостах в своём пуле. Итог каждого хоста - событие
`feature.result` с `client_id` и `batch_id`; сводку («N/M успешно») собирает клиент.

Пул: `execution.thread_count` потоков и резерв `max(1, n // 8)` - столько потоков
доступно интерактивным операциям в общем пуле команд.
"""

from __future__ import annotations

import logging
import threading
import uuid
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from typing import Any, Callable

from core.commands.device import Device
from core.errors import Invalid, NotFound
from core.outcome import Outcome
from core.services.pools import TrackedThreadPoolExecutor
from protocol.hosts import split_host_ref

log = logging.getLogger(__name__)

RESULT_EVENT = "feature.result"


@dataclass(frozen=True)
class FeatureSpec:
    """Функция: подпись для журнала и вызов (устройство, аргументы) -> итог."""

    label: str
    run: Callable[[Device, dict[str, str]], Outcome]
    args: tuple[str, ...] = ()
    # Необязательные строковые параметры: отсутствующий не попадает в аргументы.
    optional: tuple[str, ...] = ()


def _require(args: dict[str, Any], keys: tuple[str, ...], optional: tuple[str, ...] = ()) -> dict[str, str]:
    values: dict[str, str] = {}
    for key in keys:
        value = args.get(key)
        if not isinstance(value, str) or (key != "password" and not value.strip()):
            raise Invalid(f"Нужен параметр {key}")
        values[key] = value.strip() if key != "password" else value
    for key in optional:
        value = args.get(key)
        if value is None:
            continue
        if not isinstance(value, str):
            raise Invalid(f"Параметр {key} должен быть строкой")
        values[key] = value.strip()
    return values


def veyon_features(veyon: Any) -> dict[str, FeatureSpec]:
    """Функции Veyon (панель Veyon и подменю «Veyon» хоста)."""
    return {
        "lock": FeatureSpec("Блокировка", lambda d, a: veyon.lock_screen(d)),
        "unlock": FeatureSpec("Разблокировка", lambda d, a: veyon.unlock_screen(d)),
        "lock_input": FeatureSpec("Блокировка ввода", lambda d, a: veyon.lock_input_devices(d)),
        "unlock_input": FeatureSpec("Разблокировка ввода", lambda d, a: veyon.unlock_input_devices(d)),
        "logoff_webapi": FeatureSpec("Выход пользователя (Veyon)", lambda d, a: veyon.logoff_user_webapi(d)),
        "login": FeatureSpec("Вход пользователя (Veyon)",
                             lambda d, a: veyon.login_user(d, a["username"], a["password"]),
                             ("username", "password")),
        "website": FeatureSpec("Открытие сайта", lambda d, a: veyon.open_website(d, a["url"]), ("url",)),
        "start_app": FeatureSpec("Запуск приложения", lambda d, a: veyon.start_app(d, a["command"]), ("command",)),
        "message": FeatureSpec("Сообщение", lambda d, a: veyon.text_message(d, a["text"]), ("text",)),
        "restart_service": FeatureSpec("Перезапуск Veyon", lambda d, a: veyon.restart_service_remote(d)),
    }


def host_control_features(control: Any) -> dict[str, FeatureSpec]:
    """Функции «Управления» (панель и подменю хоста): SSH, systemd, DBus, UDP."""
    from core.hosts.control import LOCK_FEATURES

    def power_on(device: Device, args: dict[str, str]) -> Outcome:
        # MAC из окна ввода (у хоста его нет) или из записи хоста.
        return control.power_on(args.get("mac") or device.mac_address or "")

    features = {
        "power_on": FeatureSpec("Включение (WoL)", power_on, optional=("mac",)),
        "reboot": FeatureSpec("Перезагрузка", lambda d, a: control.reboot(d)),
        "powerdown": FeatureSpec("Выключение", lambda d, a: control.powerdown(d)),
        "logoff": FeatureSpec("Завершение сеанса", lambda d, a: control.logoff_user(d)),
        "login_ssh": FeatureSpec("Вход пользователя (DBus)",
                                 lambda d, a: control.login_user_ssh(d, a.get("username", ""), a["password"]),
                                 ("password",), optional=("username",)),
    }
    labels = {"ssh_lock": "Блокировка экрана (SSH)", "ssh_unlock": "Разблокировка экрана (SSH)",
              "ssh_lock_input": "Блокировка ввода (SSH)", "ssh_unlock_input": "Разблокировка ввода (SSH)"}
    for token, mode in LOCK_FEATURES.items():
        features[token] = FeatureSpec(labels[token], lambda d, a, m=mode: control.session_lock(d, m))
    return features


class FeatureService:
    def __init__(self, hub: Any, hosts: Callable[[], list[dict[str, Any]]],
                 thread_count: Callable[[], int], features: dict[str, FeatureSpec]) -> None:
        self._hub = hub
        self._hosts = hosts
        self._thread_count = thread_count
        self._features = dict(features)
        self._lock = threading.Lock()
        self._pool: ThreadPoolExecutor | None = None
        self._pool_size = 0
        self._stopped = False
        # Подключения к удалённым нодам (хосты с составным iid); задаёт ядро.
        self.node_clients: Any = None

    def add_features(self, features: dict[str, FeatureSpec]) -> None:
        with self._lock:
            self._features.update(features)

    def names(self) -> list[str]:
        with self._lock:
            return sorted(self._features)

    def _executor(self) -> ThreadPoolExecutor:
        threads = max(1, int(self._thread_count() or 1))
        size = threads + max(1, threads // 8)
        with self._lock:
            if self._pool is None or self._pool_size != size:
                old = self._pool
                self._pool = TrackedThreadPoolExecutor(max_workers=size, thread_name_prefix="host-feature",
                                                       label="Действия Veyon и управление хостами")
                self._pool_size = size
                if old is not None:
                    old.shutdown(wait=False)  # начатые задачи доработают
            return self._pool

    def run(self, client_id: str, feature: str, iids: list[str], args: dict[str, Any],
            batch_id: str | None = None) -> dict[str, Any]:
        with self._lock:
            spec = self._features.get(feature)
        if spec is None:
            raise Invalid(f"Неизвестная функция: {feature}")
        values = _require(args or {}, spec.args, spec.optional)
        wanted = list(dict.fromkeys(iids))
        by_iid = {h.get("iid"): h for h in self._hosts()}
        hosts = [by_iid[iid] for iid in wanted if iid in by_iid]
        # Хосты удалённых нод (составной iid): функцию выполняет их нода.
        remote = [iid for iid in wanted if split_host_ref(iid)[0] is not None] if self.node_clients is not None else []
        if not hosts and not remote:
            raise NotFound("Хосты не найдены")
        batch = batch_id or uuid.uuid4().hex
        total = len(hosts) + len(remote)
        executor = self._executor()
        for host in hosts:
            executor.submit(self._run_one, client_id, batch, feature, spec, host, values, total,
                            metadata={"type": "veyon_feature", "feature": feature, "host": host})
        for ref in remote:
            executor.submit(self._run_remote, client_id, batch, feature, ref, values, total,
                            metadata={"type": "veyon_feature", "feature": feature, "host": ref, "source": "nodes"})
        log.info("Функция %s: %s хостов, пакет %s", feature, total, batch)
        return {"batch_id": batch, "total": total}

    def _run_remote(self, client_id: str, batch: str, feature: str, ref: str, values: dict[str, Any],
                    total: int) -> None:
        """Функция на хосте удалённой ноды; итог - то же событие, что у локального хоста."""
        client, host_iid, host = self.node_clients.resolve(ref)
        outcome = Outcome(False, "Нода недоступна")
        if client is not None and host is not None and client.online:
            args = {key: value for key, value in values.items() if key in ("mac", "username", "password", "url",
                                                                            "text")}
            if feature == "start_app" and values.get("command"):
                args["applications"] = [str(values["command"])]
            try:
                response = client.request("POST", "/api/node/veyon",
                                          {"iid": host_iid, "feature": feature, "args": args}, timeout=60)
                body = response.json() if response.status_code == 200 else {}
                detail = "" if response.status_code == 200 else f"HTTP {response.status_code}"
                outcome = Outcome(bool(body.get("ok")), str(body.get("error") or detail))
            except Exception as error:  # noqa: BLE001 - итог хоста с текстом ошибки
                outcome = Outcome(False, f"Нода недоступна: {error}")
        elif client is not None and host is None:
            outcome = Outcome(False, "Хост на ноде не найден")
        if self._stopped:
            return
        self._hub.publish(RESULT_EVENT, {
            "client_id": client_id, "batch_id": batch, "feature": feature, "iid": ref,
            "host": str((host or {}).get("host") or ref), "ok": outcome.ok, "error": outcome.error,
            "detail": outcome.detail, "total": total,
        })

    def call(self, feature: str, host: dict[str, Any], args: dict[str, Any]) -> Outcome:
        """Выполнить функцию на одном хосте в пуле службы и дождаться итога (веб-интерфейс)."""
        with self._lock:
            spec = self._features.get(feature)
        if spec is None:
            raise Invalid(f"Неизвестная функция: {feature}")
        values = _require(args or {}, spec.args, spec.optional)
        device = Device.from_host(host)

        def run() -> Outcome:
            try:
                return spec.run(device, values)
            except Exception as error:  # noqa: BLE001 - итог с текстом ошибки
                log.warning("Функция %s на %s: сбой", feature, device.host, exc_info=True)
                return Outcome(False, str(error))

        future = self._executor().submit(run, metadata={"type": "veyon_feature", "feature": feature,
                                                        "host": device.host, "source": "web"})
        return future.result()

    def _run_one(self, client_id: str, batch: str, feature: str, spec: FeatureSpec, host: dict[str, Any],
                 values: dict[str, str], total: int) -> None:
        device = Device.from_host(host)
        try:
            outcome = spec.run(device, values)
        except Exception as error:  # noqa: BLE001 - итог хоста с текстом ошибки
            log.warning("Функция %s на %s: сбой", feature, device.host, exc_info=True)
            outcome = Outcome(False, str(error))
        if self._stopped:
            return
        self._hub.publish(RESULT_EVENT, {
            "client_id": client_id, "batch_id": batch, "feature": feature, "iid": device.iid,
            "host": device.host, "ok": outcome.ok, "error": outcome.error, "detail": outcome.detail,
            "total": total,
        })

    def stop(self) -> None:
        self._stopped = True
        with self._lock:
            pool, self._pool = self._pool, None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)
