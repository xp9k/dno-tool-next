"""Режим обслуживания хоста: сеансы агента в памяти ядра.

Хост перезапускается в среду из памяти (ядро хоста и initramfs с сетью, sshd и программами работы
с дисками, см. раздел «Агент обслуживания» скрипта клонирования): корень системы там не
монтируется, все разделы свободны. В агент ядро входит временным ключом root, который живёт только
в памяти ядра и в образе агента; закрытая часть не пишется ни на диск ядра, ни на хост.

Состояния сеанса: preparing (сборка образа), rebooting (вход в агент), ready (агент на связи),
waiting (Recovery потерял связь, допускается повторное подключение),
leaving (возврат в систему), off (сеанс закончен), failed. Событие partitions.agent получают все
программы: {iid, state, phase, method, address, since, error, note, manual, boot, activity, leaving, job,
matched, console_screen, poweroff}. Для Recovery boot - вид загрузки (operator, manual, job), activity и
leaving - что Recovery делает по своему ответу, job - ход задания.
"""

from __future__ import annotations

import threading
import time
from dataclasses import dataclass, field
from typing import Any, Callable

from core.commands.executor_base import CredentialsResult
from core.hosts.clone import keys

# Сколько ядро ждёт хост после входа в агент и после возврата в систему (сборка образа не входит).
AGENT_WINDOW = 15 * 60
AGENT_POLL = 10.0
STATES = ("preparing", "rebooting", "ready", "waiting", "leaving", "off", "failed")
# Переходные состояния: хост перезагружается, с ним нельзя работать.
MOVING = ("preparing", "rebooting", "leaving")


@dataclass(eq=False)
class AgentSession:
    iid: str
    op: str
    method: str
    private_key: Any = None
    link: Any = None
    public_key: str = ""
    state: str = "preparing"
    phase: str = ""
    address: str = ""
    boot_before: str = ""
    boot_id: str = ""
    since: float = 0.0
    error: str = ""
    note: str = ""
    # Recovery загружен на хосте вручную и подключился сам: хоста может не быть в списке, ведёт его консоль.
    manual: bool = False
    # Вид загрузки Recovery: operator (вход оператора по BootNext), manual (меню UEFI, флешка), job (задание);
    # у агента обслуживания пусто.
    boot: str = ""
    # Что делает Recovery по его ответу agent-status: menu, locked, disks, efi, grub, images, install, smart,
    # network, cleanup, operator, job; leaving - уходит из Recovery (reboot, poweroff, iso).
    activity: str = ""
    leaving: str = ""
    # Задание Recovery: {id, state, step, total, text, error}.
    job: dict[str, Any] = field(default_factory=dict)
    # Ручной Recovery узнан как хост списка (по признакам машины).
    matched: bool = False
    # Recovery принимает ядро на экран консоли (порт VNC хоста): окно VNC хоста в программе.
    console_screen: bool = False
    # Recovery умеет выключение по команде (agent-poweroff).
    poweroff: bool = False
    started: float = field(default_factory=time.time)

    def login(self) -> CredentialsResult:
        return CredentialsResult(username="root", password="", private_key=self.private_key)

    def public(self) -> dict[str, Any]:
        return {"iid": self.iid, "state": self.state, "phase": self.phase, "method": self.method,
                "address": self.address, "since": self.since, "error": self.error, "note": self.note,
                "manual": self.manual, "boot": self.boot, "activity": self.activity, "leaving": self.leaving,
                "job": dict(self.job), "matched": self.matched,
                "console_screen": self.console_screen, "poweroff": self.poweroff}


def new_session(iid: str, op: str, method: str) -> AgentSession:
    """Сеанс с новой парой ключей ed25519 (только в памяти)."""
    import io

    import paramiko

    private, public = keys.generate()
    # Без общего кэша ключей: после сеанса ключ не должен оставаться в памяти ядра.
    key = paramiko.Ed25519Key.from_private_key(io.StringIO(private.decode("ascii")))
    return AgentSession(iid=iid, op=op, method=method, private_key=key, public_key=public)


class AgentSessions:
    """Сеансы режима обслуживания по iid хоста; изменения публикуются событием partitions.agent."""

    def __init__(self, publish: Callable[[str, dict], Any], on_drop: Callable[[str], None] | None = None) -> None:
        self._publish = publish
        self._on_drop = on_drop
        self._lock = threading.Lock()
        self._sessions: dict[str, AgentSession] = {}

    def get(self, iid: str) -> AgentSession | None:
        with self._lock:
            return self._sessions.get(iid)

    def ready(self, iid: str) -> AgentSession | None:
        session = self.get(iid)
        return session if session is not None and session.state == "ready" else None

    def moving(self, iid: str) -> bool:
        session = self.get(iid)
        return session is not None and session.state in MOVING

    def put(self, session: AgentSession) -> None:
        with self._lock:
            self._sessions[session.iid] = session
        self.publish(session)

    def update(self, session: AgentSession, **changes: Any) -> None:
        for key, value in changes.items():
            setattr(session, key, value)
        self.publish(session)

    def drop(self, session: AgentSession, state: str = "off", **changes: Any) -> None:
        """Сеанс закончен: ключ забывается, программы получают итоговое состояние."""
        with self._lock:
            current = self._sessions.get(session.iid) is session
            if current:
                del self._sessions[session.iid]
        session.private_key = None
        if session.link is not None:
            session.link.shutdown()
            if current and self._on_drop:
                self._on_drop(session.iid)
        self.update(session, state=state, **changes)

    def publish(self, session: AgentSession) -> None:
        self._publish("partitions.agent", session.public())

    def items(self) -> list[dict[str, Any]]:
        with self._lock:
            return [session.public() for session in self._sessions.values()]
