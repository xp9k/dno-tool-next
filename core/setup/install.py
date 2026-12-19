"""Запуск удалённой установки мастера из ядра: план из окна, ход установки событиями.

План собирает окно мастера из черновика (хосты, учётные данные с введёнными паролями,
ключи, параметры сервисов). Ядро проверяет его, на машине оператора читает ключи
Veyon и при необходимости ставит пакеты KRFB, затем запускает установку в своём
потоке. События (у всех ``client_id`` и ``install_id``):

- ``setup.install.status`` {message} - строка подготовки для журнала;
- ``setup.install.result`` {iid, service, code, output} - итог ячейки;
- ``setup.install.log`` {host, service, message} - краткое сообщение хода;
- ``setup.install.error`` {message};
- ``setup.install.finished`` {aborted}.

Установка клиента прерывается, когда закрывается его поток событий.
"""

from __future__ import annotations

import logging
import os
import threading
from core.context import CtxThread
import uuid
from dataclasses import dataclass, field
from typing import Any

from core.errors import Busy, Invalid, NotFound
from protocol.setup import VNC_PASSWORD_LOGIN
from core.secrets import SECRET_MASK
from core.setup.types import INSTALLERS, RESULT_ABORT, RESULT_ERROR, PrepareAccount, PreparePlan, validate_prepare

log = logging.getLogger(__name__)

STATUS_EVENT = "setup.install.status"
RESULT_EVENT = "setup.install.result"
LOG_EVENT = "setup.install.log"
ERROR_EVENT = "setup.install.error"
FINISHED_EVENT = "setup.install.finished"
PASSWORD_UNCHANGED = SECRET_MASK


def _text(value: Any, name: str, limit: int = 4096) -> str:
    if value is None:
        return ""
    if not isinstance(value, str) or len(value) > limit or "\0" in value:
        raise Invalid(f"Некорректное поле {name}")
    return value


def _port(value: Any, name: str, default: int | None = None) -> int | None:
    if value in (None, ""):
        return default
    if isinstance(value, bool) or not isinstance(value, int) or not 1 <= value <= 65535:
        raise Invalid(f"Некорректный порт {name}")
    return value


def read_public_keys(names: list[Any]) -> list[str]:
    """Открытые ключи выбранных пар из каталога SSH (по одному ключу в файле) или из
    хранилища ключей ядра."""
    from core.services import ssh_keys
    from core.services.ssh_keys import ssh_dir

    keys = []
    for name in names:
        if not isinstance(name, str) or not name or os.path.basename(name) != name or name in (".", ".."):
            raise ValueError("Недопустимое имя ключа")
        if ssh_keys.uses_core_store():
            public = ssh_keys.public_key_line(name)
            if not public:
                raise ValueError(f"В хранилище ключей ядра нет ключа «{name}»")
            keys.append(public)
            continue
        path = ssh_dir() / (name + ".pub")
        try:
            with open(path, encoding="utf-8") as stream:
                lines = [line.strip() for line in stream if line.strip()]
        except OSError as error:
            raise ValueError(f"Не удалось прочитать {path}: {error}") from error
        if len(lines) != 1:
            raise ValueError(f"В файле {path} должен быть один открытый ключ")
        keys.append(lines[0])
    return list(dict.fromkeys(keys))


def _count_hosts_without_credential(tree: Any, known: set[str]) -> int:
    """Хосты дерева (формат API) без своих существующих учётных данных."""
    count = 0
    for node in tree if isinstance(tree, list) else []:
        if not isinstance(node, dict):
            continue
        if node.get("kind") == "host":
            host = node.get("host") or {}
            if host.get("credential_iid") not in known:
                count += 1
        else:
            count += _count_hosts_without_credential(node.get("children"), known)
    return count


def prepare_warnings(plan: PreparePlan, credentials: dict[str, tuple[str, str]], default_iid: str,
                     hosts: Any) -> list[str]:
    """Предупреждения шага «Подготовка» после успешной validate_prepare."""
    warnings = []
    if not plan.connect_credential_iid and default_iid not in credentials:
        missing = _count_hosts_without_credential(hosts, set(credentials))
        if missing:
            warnings.append(
                "Данные для входа при подготовке берутся у хоста, а данные для входа по "
                f"умолчанию не заданы: {missing} хост(ов) без своих учётных данных будут пропущены."
            )
    after = credentials[plan.after_credential_iid or default_iid]
    after_login = after[0] or "root"
    connect = credentials.get(plan.connect_credential_iid) if plan.connect_credential_iid else None
    connect_login = (connect[0] or "root") if connect else ""
    if plan.revoke_admin and after_login != "root" and not any(
        a.login == after_login and a.admin for a in plan.accounts
    ):
        who = connect_login or "учётной записи входа"
        warnings.append(
            f"Права администратора у «{who}» отзываются, а после подготовки вход идёт под "
            f"«{after_login}»: её нет среди учётных записей с флажком sudo. Если у неё на "
            "хостах нет прав sudo, остальные сервисы не установятся."
        )
    if after_login != "root" and not after[1]:
        # Учётные данные «после» без пароля: вход только по ключу, sudo - только без пароля.
        if not (plan.keys and after_login in plan.key_users):
            warnings.append(
                f"В данных для входа после подготовки («{after_login}») нет пароля: вход "
                f"возможен только по ключу. Отметьте «{after_login}» в списке учётных записей "
                "для ключей, если ключа на хостах ещё нет."
            )
        if not any(a.login == after_login and a.nopasswd for a in plan.accounts):
            warnings.append(
                f"sudo под «{after_login}» спросит пароль, а в учётных данных его нет: отметьте у неё в "
                "таблице «без пароля», если на хостах sudo ещё не настроен без пароля - иначе "
                "остальные сервисы не установятся."
            )
    if after_login == "root" and not plan.permit_root:
        warnings.append(
            "После подготовки вход идёт под root, а вход root по SSH на этом шаге не "
            "разрешается: если на хостах root указан в /etc/ssh/denyusers или "
            "PermitRootLogin запрещает его, проверочный вход не пройдёт и хосты будут "
            "пропущены."
        )
    return warnings


def parse_prepare(data: Any, secrets: dict[str, tuple[str, str]] | None = None) -> PreparePlan:
    """PreparePlan из JSON окна (без проверки смысла: её делает validate_prepare).

    У учётной записи вместо пароля может быть ``secret_from_credential``: iid учётных
    данных, чей пароль подставляется (окно знает только пароли, введённые в мастере).
    """
    if not isinstance(data, dict):
        raise Invalid("Параметры подготовки не заданы")
    accounts = []
    for item in data.get("accounts") or []:
        if not isinstance(item, dict):
            raise Invalid("Учётная запись подготовки - объект")
        password = _text(item.get("password"), "password")
        source = item.get("secret_from_credential")
        if source:
            password = (secrets or {}).get(str(source), ("", ""))[1]
        accounts.append(PrepareAccount(
            login=_text(item.get("login"), "login", 64),
            password=password,
            admin=item.get("admin", False),
            nopasswd=item.get("nopasswd", False),
        ))
    keys = data.get("keys") or []
    names = data.get("key_names") or []
    users = data.get("key_users") or []
    if not isinstance(keys, list) or not isinstance(users, list) or not isinstance(names, list):
        raise Invalid("Ключи подготовки - списки")
    if names:
        try:
            keys = list(dict.fromkeys([*keys, *read_public_keys(names)]))
        except ValueError as error:
            raise Invalid(str(error)) from None
    return PreparePlan(
        connect_credential_iid=_text(data.get("connect_credential_iid"), "connect_credential_iid", 64),
        accounts=tuple(accounts),
        root_password=_text(data.get("root_password"), "root_password"),
        keys=tuple(keys),
        key_users=tuple(users),
        permit_root=_text(data.get("permit_root"), "permit_root", 32),
        after_credential_iid=_text(data.get("after_credential_iid"), "after_credential_iid", 64),
        revoke_admin=data.get("revoke_admin", False),
        after_as_default=data.get("after_as_default", False),
    )


@dataclass
class _Install:
    install_id: str
    client_id: str
    runner: Any = None
    thread: threading.Thread | None = None
    cancelled: threading.Event = field(default_factory=threading.Event)


class SetupInstallService:
    def __init__(self, runtime: Any) -> None:
        self._runtime = runtime
        self._lock = threading.Lock()
        self._installs: dict[str, _Install] = {}
        self._stopped = False

    # --- План ----------------------------------------------------------------

    def _plan_credentials(self, credentials: Any) -> tuple[tuple[tuple[str, str, str], ...], str]:
        """Учётные данные черновика {default_iid, items} с паролями: введённый или
        сохранённый (по сигнальному значению)."""
        if not isinstance(credentials, dict) or not isinstance(credentials.get("items"), list):
            raise Invalid("Нужен список учётных данных")
        stored = self._runtime.credentials.secrets("hosts")
        out = []
        for item in credentials["items"]:
            if not isinstance(item, dict) or not item.get("iid"):
                raise Invalid("Учётные данные должны быть объектом с iid")
            iid = _text(item.get("iid"), "iid", 64)
            secret = item.get("secret")
            if secret is None or secret == PASSWORD_UNCHANGED:
                secret = stored.get(iid, ("", ""))[1]
            out.append((iid, _text(item.get("login"), "login", 256).strip(), _text(secret, "secret", 1024)))
        return tuple(out), _text(credentials.get("default_iid"), "default_iid", 64)

    def check_prepare(self, body: dict[str, Any]) -> dict[str, Any]:
        """Проверка шага «Подготовка»: {ok, error, warnings} (ошибка не исключением)."""
        try:
            items, default_iid = self._plan_credentials(body.get("credentials"))
            secrets = {iid: (login, password) for iid, login, password in items}
            plan = parse_prepare(body.get("prepare"), secrets)
            validate_prepare(plan, secrets, default_iid)
        except (Invalid, ValueError) as error:
            return {"ok": False, "error": str(error), "warnings": []}
        return {"ok": True, "error": "", "warnings": prepare_warnings(plan, secrets, default_iid, body.get("hosts"))}

    def _hosts(self, items: Any) -> list[Any]:
        from core.setup.runner import InstallHost

        if not isinstance(items, list) or not items:
            raise Invalid("Отметьте хосты для установки")
        hosts = []
        seen = set()
        for item in items:
            if not isinstance(item, dict):
                raise Invalid("Хост плана - объект")
            iid = _text(item.get("iid"), "iid", 64)
            if not iid or iid in seen:
                raise Invalid("У хоста плана нет iid или он повторяется")
            seen.add(iid)
            hosts.append(InstallHost(
                iid=iid,
                name=_text(item.get("name"), "name", 512),
                host=_text(item.get("host"), "host", 512).strip(),
                port=_port(item.get("port"), "port"),
                vnc_port=_port(item.get("vnc_port"), "vnc_port"),
                credential_iid=_text(item.get("credential_iid"), "credential_iid", 64) or None,
                use_sudo=False if item.get("use_sudo") is False else None,
                node_iid=_text(item.get("node_iid"), "node_iid", 64) or None,
            ))
        return hosts

    def _vnc_password_login(self, body: dict[str, Any]) -> bool:
        if VNC_PASSWORD_LOGIN in body:
            login = body[VNC_PASSWORD_LOGIN]
            if not isinstance(login, bool):
                raise Invalid("vnc_password_login должен быть логическим значением")
            return login
        section = self._runtime.settings_store.raw_document().get("vnc")
        return not (isinstance(section, dict) and section.get("password_login") is False)

    def _ssh_settings(self) -> dict[str, Any]:
        section = self._runtime.settings_store.raw_document().get("ssh")
        section = section if isinstance(section, dict) else {}
        result = {"port": 22, "connect_timeout": 5, "ssh_connect_timeout": 10}
        for key in result:
            value = section.get(key)
            if isinstance(value, (int, float)) and not isinstance(value, bool) and value > 0:
                result[key] = int(value) if key == "port" else value
        return result

    def _thread_count(self) -> int:
        section = self._runtime.settings_store.ui_settings().get("network") or {}
        return int(section.get("thread_count") or 8)

    def _agent_plan(self) -> Any:
        """План установки агента: сервер агентов должен слушать (агент регистрируется сразу)."""
        from core.agents.rpm import bundled_package
        from core.setup.installers.agent import AgentPlan
        from protocol import __version__

        if self._runtime.tenant:
            raise Invalid("Агентов хостов ставит администратор: их сервер принадлежит службе")
        if not self._runtime.agent_server.is_running:
            raise Invalid("Сервер агентов не запущен: включите его на шаге «Агент» или в окне «Агенты хостов»")
        agents = self._runtime.agents
        name, package = bundled_package()
        return AgentPlan(issue_ticket=lambda iid: agents.issue_ticket(iid, "установка мастером настройки"), core_addresses=agents.core_addresses,
                         wait_report=agents.wait_report, port=agents.config().listen_port,
                         fingerprint=agents.fingerprint(), package_name=name, package=package,
                         version=__version__)

    def build(self, body: dict[str, Any]) -> tuple[dict[str, Any], list[str]]:
        """Аргументы установщика и список локальных пакетов; Invalid с причиной."""
        services_raw = body.get("services")
        known = {item.key for item in INSTALLERS}
        if not isinstance(services_raw, dict) or set(services_raw) - known:
            raise Invalid("Неизвестный сервис установки")
        services = {key: bool(services_raw.get(key)) for key in known}
        if not any(services.values()):
            raise Invalid("Не выбран ни один сервис.")
        hosts = self._hosts(body.get("hosts"))
        items, default_iid = self._plan_credentials(body.get("credentials"))
        prepare = None
        if services["prepare"]:
            secrets = {iid: (login, password) for iid, login, password in items}
            prepare = parse_prepare(body.get("prepare"), secrets)
            try:
                validate_prepare(prepare, secrets, default_iid)
            except ValueError as error:
                raise Invalid(str(error)) from None
        packages = body.get("extra_packages") or []
        if not isinstance(packages, list):
            raise Invalid("Пакеты - список")
        if services["packages"]:
            from core.setup.packages import validate_package_names

            try:
                validate_package_names(packages)
            except ValueError as error:
                raise Invalid(str(error)) from None
        options = body.get("service_options") or {}
        if not isinstance(options, dict):
            raise Invalid("Параметры сервисов - объект")
        ssh_public_key = _text(body.get("ssh_public_key"), "ssh_public_key", 16384).strip()
        ssh_private_key_path = _text(body.get("ssh_private_key_path"), "ssh_private_key_path", 4096)
        if services["ssh"] and (not ssh_public_key or not ssh_private_key_path):
            raise Invalid("Закрытый SSH-ключ отсутствует или пара ключей недоступна. Проверьте шаг SSH.")
        local = body.get("local_packages") or []
        if not isinstance(local, list) or any(item not in ("krdc", "krfb") for item in local):
            raise Invalid("Неизвестный локальный пакет")
        kwargs = dict(
            devices=hosts,
            services=services,
            ssh_public_key=ssh_public_key,
            ssh_private_key_path=ssh_private_key_path,
            veyon_key_name=_text(body.get("veyon_key_name"), "veyon_key_name", 128),
            veyon_server_port=_port(body.get("veyon_server_port"), "veyon_server_port", 11100),
            vnc_server=_text(body.get("vnc_server"), "vnc_server", 32) or "kmsvnc",
            vnc_port=_port(body.get("vnc_port"), "vnc_port", 5900),
            vnc_password=_text(body.get("vnc_password"), "vnc_password", 1024),
            vnc_password_login=self._vnc_password_login(body),
            extra_packages=[str(item) for item in packages],
            default_credential_iid=default_iid,
            credential_items=items,
            ssh_settings=self._ssh_settings(),
            service_options=tuple((str(key), tuple(dict(value).items()))
                                  for key, value in options.items() if isinstance(value, dict)),
            prepare=prepare,
            agent=self._agent_plan() if services.get("agent") else None,
            thread_count=self._thread_count(),
        )
        return kwargs, [str(item) for item in local]

    # --- Запуск и отмена -------------------------------------------------------

    def start(self, client_id: str, body: dict[str, Any]) -> dict[str, Any]:
        from core.setup.runner import RemoteServiceInstaller

        kwargs, local_packages = self.build(body)
        with self._lock:
            if self._stopped:
                raise Busy("Ядро завершается")
            if any(item.client_id == client_id for item in self._installs.values()):
                raise Busy("Установка уже выполняется")
            install = _Install(uuid.uuid4().hex, client_id)
            try:
                install.runner = RemoteServiceInstaller(
                    on_result=lambda device, service, code, output: self._publish(
                        install, RESULT_EVENT, {"iid": device.iid, "service": service, "code": code, "output": output}),
                    on_log=lambda host, service, message: self._publish(
                        install, LOG_EVENT, {"host": host, "service": service, "message": message}),
                    on_error=lambda message: self._publish(install, ERROR_EVENT, {"message": message}),
                    **kwargs,
                )
            except ValueError as error:
                raise Invalid(str(error)) from None
            self._installs[install.install_id] = install
        install.thread = CtxThread(target=self._run, args=(install, local_packages), daemon=True,
                                          name="setup-install")
        install.thread.start()
        log.info("Мастер настройки: установка %s запущена (%d хостов)", install.install_id, len(kwargs["devices"]))
        return {"install_id": install.install_id}

    def cancel(self, install_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            install = self._installs.get(install_id)
        if install is None or (client_id is not None and install.client_id != client_id):
            raise NotFound("Установка не найдена")
        self._abort(install)
        return True

    def cancel_client(self, client_id: str) -> None:
        with self._lock:
            installs = [item for item in self._installs.values() if item.client_id == client_id]
        for install in installs:
            self._abort(install)

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            installs = list(self._installs.values())
        for install in installs:
            self._abort(install)
        for install in installs:
            if install.thread is not None:
                install.thread.join(timeout=5)

    def active(self, client_id: str) -> str | None:
        with self._lock:
            return next((item.install_id for item in self._installs.values() if item.client_id == client_id), None)

    @staticmethod
    def _abort(install: _Install) -> None:
        install.cancelled.set()
        if install.runner is not None:
            install.runner.abort()

    def _publish(self, install: _Install, event_type: str, data: dict[str, Any]) -> None:
        self._runtime.hub.publish(event_type, {"client_id": install.client_id, "install_id": install.install_id, **data})

    def _run(self, install: _Install, local_packages: list[str]) -> None:
        runner = install.runner
        try:
            self._prepare_operator(install, local_packages)
            if not install.cancelled.is_set() and any(runner.services.values()):
                runner.run()
        except Exception:  # noqa: BLE001
            log.exception("Мастер настройки: установка %s завершилась сбоем", install.install_id)
            self._publish(install, ERROR_EVENT, {"message": "Не удалось завершить установку. Подробности в журнале."})
        finally:
            aborted = install.cancelled.is_set() or runner.aborted
            # Ячейки, до которых установка не дошла (отмена при подготовке).
            for service, enabled in runner.services.items():
                if enabled:
                    runner.report_all(service, RESULT_ABORT if aborted else RESULT_ERROR,
                                      "Прервано при подготовке" if aborted else "Операция не вернула результат")
            with self._lock:
                self._installs.pop(install.install_id, None)
            self._publish(install, FINISHED_EVENT, {"aborted": aborted})

    def _prepare_operator(self, install: _Install, local_packages: list[str]) -> None:
        """Ключи Veyon и пакеты KRFB на машине оператора до подключения к хостам."""
        from core.setup.preparation import install_local_krfb_tools, prepare_veyon_keys

        runner = install.runner

        def status(message: str) -> None:
            self._publish(install, STATUS_EVENT, {"message": message})

        if local_packages:
            ok, _error = install_local_krfb_tools(local_packages, status)
            if not ok:
                status("Локальные пакеты KRFB не установлены; удалённая установка продолжится.")
        if install.cancelled.is_set():
            return
        if runner.services.get("veyon"):
            try:
                public, private = prepare_veyon_keys(self._runtime.veyon_admin, runner.veyon_key_name)
                runner.veyon_public_key_pem = public
                runner.veyon_private_key = private
            except Exception as error:  # noqa: BLE001 - причина показывается окну
                status(str(error))
                runner.report_all("veyon", RESULT_ERROR, str(error))
                runner.services["veyon"] = False
