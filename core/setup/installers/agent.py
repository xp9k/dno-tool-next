"""Агент хоста: пакет dno-agent на хост, регистрация по тикету, проверка первого отчёта.

Пакет RPM `dno-agent` лежит в `assets/setup` рядом с RPM kmsvnc. Мастер передаёт
его во временный каталог хоста и ставит dnf (зависимости из репозитория), без доступа к
репозиторию - rpm. Пакет той же или новее версии на хосте не переставляется. Регистрация -
одноразовым тикетом этого хоста, поэтому агент сразу привязан; повторная установка оставляет
ту же запись агента.
"""

from __future__ import annotations

import hashlib
import json
import re
import shlex
import time
from dataclasses import dataclass
from typing import Any, Callable

from core.agents.build_script import PACKAGE, PACKAGE_COMMAND
from core.setup.phases import PhasedInstaller, PhaseResult
from core.setup.types import RESULT_ERROR, RESULT_SUCCESS

VERIFY_TIMEOUT_SEC = 30


@dataclass(frozen=True)
class AgentPlan:
    """Что нужно установщику от ядра (без самого ядра)."""

    issue_ticket: Callable[[str], str]
    core_addresses: Callable[[str], list[str]]
    wait_report: Callable[[str, float, float], bool]
    port: int
    fingerprint: str
    # Пакет: имя файла и содержимое (core.agents.rpm.bundled_package()).
    package_name: str
    package: bytes
    version: str


def version_tuple(text: str) -> tuple[int, ...]:
    return tuple(int(part) for part in re.findall(r"\d+", text.split("-", 1)[0])[:4])


class AgentInstaller(PhasedInstaller):
    service = "agent"
    recovery_limit = "Агент хоста при ошибке не удаляется: удалить его можно в окне «Агенты хостов»."

    def prepare(self, request):
        result = super().prepare(request)
        if result.code != RESULT_SUCCESS:
            return result
        if not isinstance(self.parameters.agent, AgentPlan):
            return PhaseResult(RESULT_ERROR, "Сервер агентов не запущен: включите его на шаге «Агент»")
        return result

    @staticmethod
    def _local_address(ssh: Any) -> str:
        """Адрес этой машины, по которому к ней подключился хост (адрес ядра для агента)."""
        try:
            return str(ssh.get_transport().sock.getsockname()[0])
        except Exception:  # noqa: BLE001 - без адреса берутся адреса машины
            return ""

    def _install_package(self, plan: AgentPlan, run, write, log) -> str:
        """Передать пакет и установить; пустая строка - успех, иначе причина."""
        code, tmpdir, _ = run("umask 077; mktemp -d /tmp/dno-pkg.XXXXXXXXXX", timeout=20)
        tmpdir = (tmpdir or "").strip()
        if code != 0 or not re.fullmatch(r"/tmp/dno-pkg\.[A-Za-z0-9]+", tmpdir):
            return "Не удалось создать временный каталог на хосте"
        remote = f"{tmpdir}/{plan.package_name}"
        quoted = shlex.quote(remote)
        try:
            log(f"Передаю пакет {PACKAGE} {plan.version} на хост...")
            code, error = write(remote, plan.package, mode=0o644)
            if code != 0:
                return f"Не удалось передать пакет {PACKAGE}: {error}"
            code, out, _ = run(f"sha256sum {quoted}", timeout=30)
            if code != 0 or not (out or "").startswith(hashlib.sha256(plan.package).hexdigest()):
                return f"Пакет {PACKAGE} повреждён при передаче"
            # dnf доставляет python3 из репозитория; без репозитория dnf отказывает, тогда rpm.
            code, out, err = run(f"dnf -y -q install {quoted}", timeout=300)
            if code != 0:
                code, out, err = run(f"rpm -U --replacepkgs {quoted}", timeout=120)
            if code != 0:
                return f"Ошибка установки {PACKAGE}: {(err or out or '').strip()}"
        finally:
            run(f"rm -rf -- {shlex.quote(tmpdir)}", timeout=15)
        return ""

    def _apply_install(self, device, ssh, run, write, append):
        plan: AgentPlan = self.parameters.agent
        svc = self.service
        log = lambda text: self.context.log(device.host, svc, text)  # noqa: E731
        code, _, _ = run("command -v rpm >/dev/null", timeout=20)
        if code != 0:
            self._report(device, svc, RESULT_ERROR, "На хосте нет rpm: пакет dno-agent ставится только на системы с RPM")
            return
        code, out, _ = run(f"rpm -q --qf '%{{VERSION}}' {PACKAGE} 2>/dev/null || true", timeout=20)
        installed = out.strip() if re.match(r"^\d", out.strip()) else ""
        if installed and version_tuple(installed) >= version_tuple(plan.version):
            log(f"Пакет {PACKAGE} {installed} уже установлен")
        else:
            error = self._install_package(plan, run, write, log)
            if error:
                self._report(device, svc, RESULT_ERROR, error)
                return
            log(f"Пакет {PACKAGE} {plan.version} установлен")
        addresses = plan.core_addresses(self._local_address(ssh))
        if not addresses:
            self._report(device, svc, RESULT_ERROR, "Не удалось определить адрес ядра для агента: "
                                                    "укажите его на шаге «Агент»")
            return
        ticket = plan.issue_ticket(device.iid)
        command = (f"{PACKAGE_COMMAND} enroll --ticket {shlex.quote(ticket)} "
                   f"--core {shlex.quote(','.join(addresses))} --port {plan.port} "
                   f"--fingerprint {plan.fingerprint}")
        code, out, error = run(command, timeout=90, sensitive=False)
        agent_id = ""
        try:
            agent_id = str(json.loads(out.strip().splitlines()[-1]).get("agent_id") or "") if code == 0 else ""
        except (ValueError, IndexError, AttributeError):
            agent_id = ""
        if not agent_id:
            reason = (error or out or f"код {code}").strip().splitlines()[-1:] or [""]
            self._report(device, svc, RESULT_ERROR,
                         f"Агент не зарегистрировался на {','.join(addresses)}:{plan.port}: {reason[0]}. "
                         f"Проверьте, что порт {plan.port} этой машины доступен хосту")
            return
        log(f"Агент зарегистрирован ({agent_id})")
        self._since = time.time()
        # Служба уже включена пакетом; перезапуск подхватывает новую регистрацию.
        code, _, error = run("systemctl enable dno-agent.service && systemctl restart dno-agent.service", timeout=60)
        if code != 0:
            self._report(device, svc, RESULT_ERROR, f"Служба агента не запустилась: {error}")
            return
        self._report(device, svc, RESULT_SUCCESS, "Агент установлен и зарегистрирован")

    def verify(self, request, applied):
        plan: AgentPlan = self.parameters.agent
        since = getattr(self, "_since", time.time())
        if plan.wait_report(request.device.iid, since, VERIFY_TIMEOUT_SEC):
            return PhaseResult(RESULT_SUCCESS, "Агент установлен, на связи")
        return PhaseResult(RESULT_ERROR, f"Агент установлен, но не прислал отчёт за {VERIFY_TIMEOUT_SEC} с: "
                                         f"проверьте журнал службы dno-agent на хосте")
