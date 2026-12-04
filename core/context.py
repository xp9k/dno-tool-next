"""Контекст runtime: чьё состояние видит код, работающий в потоке.

Один процесс (служба) держит несколько runtime: системный и по одному на пользователя. У каждого
свои учётные данные, настройки SSH, каталог ключей, хаб локальных команд, пул сканера и ящик
секретов. Прежний код читал их из глобальных переменных модулей, поэтому состояние переехало в
`RuntimeContext`: модуль берёт его через `current()`.

Контекст лежит в `ContextVar`: он действует внутри блока `bind(ctx)`, доходит до потоков, которые
запущены через `CtxThread` и пулы `TrackedThreadPoolExecutor` (копия контекста), и до потоков
маршрутов FastAPI (их контекст копируется из запроса). Без привязки возвращается контекст по
умолчанию: он нужен режимам с одним runtime (portable, системный без службы) и тестам отдельных
модулей, поведение там прежнее. Служба включает строгий режим (`enable_strict`): поток без
контекста получает `NoContextError` и не подхватывает чужое состояние молча.
"""

from __future__ import annotations

import contextlib
import contextvars
import itertools
import threading
from collections.abc import Callable, Iterator
from typing import Any, TypeVar

T = TypeVar("T")

_counter = itertools.count(1)


class NoContextError(RuntimeError):
    """Код обратился к состоянию runtime в потоке, где контекст не задан (строгий режим службы)."""


class RuntimeContext:
    """Состояние одного runtime: изолированные слоты модулей, идентичность и ящик секретов."""

    def __init__(self, label: str = "system", *, identity: Any = None, box: Any = None,
                 context_id: str | None = None) -> None:
        self.id = context_id or f"{label}#{next(_counter)}"
        # Подпись для журнала и монитора: «system», «user:alice».
        self.label = label
        # SessionUser пользователя (Linux) или WinUser; None - процесс (системный runtime).
        self.identity = identity
        # SecretBox runtime: перекрывает общий ящик процесса в блоке bind.
        self.box = box
        self._state: dict[str, Any] = {}
        self._lock = threading.Lock()

    def state(self, name: str, factory: Callable[[], T]) -> T:
        """Слот состояния модуля; создаётся при первом обращении."""
        with self._lock:
            if name not in self._state:
                self._state[name] = factory()
            return self._state[name]

    def clear_state(self, name: str) -> None:
        with self._lock:
            self._state.pop(name, None)

    def __repr__(self) -> str:
        return f"<RuntimeContext {self.id}>"


_current: contextvars.ContextVar[RuntimeContext | None] = contextvars.ContextVar("dno_runtime", default=None)
_default = RuntimeContext("default", context_id="default")
_strict = False


def current() -> RuntimeContext:
    """Контекст потока; без привязки - контекст по умолчанию (в строгом режиме - ошибка)."""
    ctx = _current.get()
    if ctx is not None:
        return ctx
    if _strict:
        raise NoContextError("Состояние runtime запрошено в потоке без контекста")
    return _default


def current_or_none() -> RuntimeContext | None:
    return _current.get()


def default() -> RuntimeContext:
    return _default


def set_default(ctx: RuntimeContext) -> None:
    """Контекст, который видят потоки без привязки (режимы с одним runtime)."""
    global _default
    _default = ctx


def reset_default() -> None:
    global _default
    _default = RuntimeContext("default", context_id="default")


def enable_strict(enabled: bool = True) -> None:
    global _strict
    _strict = enabled


def is_strict() -> bool:
    return _strict


def label() -> str:
    """Подпись текущего контекста для журнала (без ошибки в строгом режиме)."""
    ctx = _current.get()
    return ctx.label if ctx is not None else (_default.label if not _strict else "-")


@contextlib.contextmanager
def bind(ctx: RuntimeContext) -> Iterator[RuntimeContext]:
    """Блок работает в контексте runtime: его слоты, идентичность и ящик секретов."""
    token = _current.set(ctx)
    try:
        if ctx.box is not None:
            from core import secrets

            with secrets.bind_box(ctx.box):
                yield ctx
        else:
            yield ctx
    finally:
        _current.reset(token)


_machine_admin: contextvars.ContextVar[bool] = contextvars.ContextVar("dno_machine_admin", default=False)


def machine_admin() -> bool:
    """Запрос идёт от администратора, который работает с данными пользователя: параметры машины,
    которые он меняет, записываются в хранилище службы (core/storage/machine.py), а не отклоняются."""
    return _machine_admin.get()


@contextlib.contextmanager
def bind_machine_admin() -> Iterator[None]:
    token = _machine_admin.set(True)
    try:
        yield
    finally:
        _machine_admin.reset(token)


class CtxThread(threading.Thread):
    """Поток, который выполняется в копии контекста создавшего его потока.

    В Python 3.14 поток запускается с пустым контекстом (если не включён флаг наследования),
    поэтому привязка runtime и ящик секретов сами в него не попадают.
    """

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self._dno_context = contextvars.copy_context()

    def run(self) -> None:
        self._dno_context.run(super().run)


class CtxTimer(threading.Timer):
    """Таймер, чей обработчик выполняется в копии контекста создавшего его потока."""

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self._dno_context = contextvars.copy_context()

    def run(self) -> None:
        self._dno_context.run(super().run)


class BindContextMiddleware:
    """ASGI-обёртка: каждый запрос, поток WebSocket и lifespan приложения выполняются в контексте runtime.

    Серверы веба и нод работают в своих потоках со своим циклом событий: контекст потока не
    доходит до задач запросов надёжно (зависит от реализации цикла), а в строгом режиме службы
    обращение к SSH, учётным данным и заданиям без него даёт `NoContextError`. Подключается
    через `app.add_middleware(BindContextMiddleware, ctx=runtime.ctx)`.
    """

    def __init__(self, app: Any, ctx: RuntimeContext) -> None:
        self.app = app
        self.ctx = ctx

    async def __call__(self, scope: Any, receive: Any, send: Any) -> None:
        with bind(self.ctx):
            await self.app(scope, receive, send)


def run_in_context(fn: Callable[..., T], *args: Any, **kwargs: Any) -> T:
    """Вызвать fn в копии текущего контекста (для задач, которые уходят в чужой пул)."""
    return contextvars.copy_context().run(fn, *args, **kwargs)
