"""Параметры машины и параметры пользователя в config.conf.

Служба обслуживает нескольких пользователей одним процессом. Параметры, от которых зависит
нагрузка и доступность машины (размеры пулов, порты и серверы веба и нод, Veyon, миниатюры), задаёт
администратор в системном config.conf: пользовательский runtime читает их оттуда, а попытка их
изменить без прав отклоняется (Forbidden). Остальное (SSH, поля подсказки, пинг, параметры камер)
пользователь меняет в своём config.conf.

Правило отказа по умолчанию: раздел, которого нет в таблице ниже, считается машинным. Значения
верхнего уровня без раздела (General) принадлежат пользователю. Полнота таблицы проверяется
тестом (tests/test_machine_settings.py): новый параметр сначала классифицируется здесь.
"""

from __future__ import annotations

import copy
from typing import Any

from core.errors import Forbidden

# Разделы, которые целиком принадлежат пользователю.
USER_SECTIONS = frozenset({"ssh", "vnc"})
# Разделы, которые целиком принадлежат машине (администратору).
# Журнал (log) - один на процесс службы: его уровни задаёт администратор.
# Агенты хостов (agents): сервер на порту машины и отчёты в данные службы.
# Хранилище образов (images): папка на компьютере ядра, её читает консоль DNO Recovery любого хоста.
# Приём подключений DNO Recovery (recovery): порт машины.
# Ключ TLS ядра (tls): им представляется один на машину приём Recovery и настроены экраны хостов.
MACHINE_SECTIONS = frozenset({"web", "nodes", "agents", "core", "execution", "log", "images", "recovery", "tls"})
# Разделы с частью машинных ключей: остальные ключи принадлежат пользователю.
MACHINE_KEYS: dict[str, frozenset[str]] = {
    "network": frozenset({"thread_count", "scanner_thread_count", "topology_threads", "topology_trace_threads"}),
    "camera": frozenset({"ping_workers", "max_simultaneous"}),
    # Источник, интервал, стиль, размер и формат миниатюр - выбор человека; размер пула, кэш и бюджеты памяти и
    # соединений источников (VNC, Veyon напрямую) определяют нагрузку на машину.
    "thumbnails": frozenset({"thread_count", "resources", "vnc", "veyon"}),
}
# Разделы, где машинное - всё, кроме перечисленных ключей пользователя.
USER_KEYS: dict[str, frozenset[str]] = {}

REFUSAL = "Параметр принадлежит службе: изменить его может администратор"
_MISSING = object()


def is_machine(section: str, key: str | None = None) -> bool:
    """Принадлежит ли параметр машине; key=None - раздел целиком (без разбора ключей)."""
    if section in USER_SECTIONS:
        return False
    if section in MACHINE_SECTIONS:
        return True
    if section in MACHINE_KEYS:
        return key is not None and key in MACHINE_KEYS[section]
    if section in USER_KEYS:
        return key is not None and key not in USER_KEYS[section]
    return True


def _is_key_section(section: str) -> bool:
    return section in MACHINE_KEYS or section in USER_KEYS


def _section_names(*documents: dict[str, Any]) -> set[str]:
    return {name for document in documents for name, value in document.items() if isinstance(value, dict)}


def overlay(own: dict[str, Any], machine: dict[str, Any]) -> dict[str, Any]:
    """Документ пользователя с машинными параметрами из документа службы."""
    result = copy.deepcopy(own)
    for name in _section_names(own, machine):
        if not is_machine(name) and not _is_key_section(name):
            continue
        if not _is_key_section(name):
            # Раздел целиком машинный: берётся у службы (нет у службы - нет и у пользователя).
            if name in machine and isinstance(machine[name], dict):
                result[name] = copy.deepcopy(machine[name])
            else:
                result.pop(name, None)
            continue
        source = machine.get(name) if isinstance(machine.get(name), dict) else {}
        target = result.get(name) if isinstance(result.get(name), dict) else {}
        for key in [key for key in target if is_machine(name, key)]:
            del target[key]
        for key, value in source.items():
            if is_machine(name, key):
                target[key] = copy.deepcopy(value)
        if target or name in result:
            result[name] = target
    return result


def guard_write(own: dict[str, Any], new: dict[str, Any], machine: dict[str, Any]) -> dict[str, Any]:
    """Документ для записи в файл пользователя.

    Машинный параметр, который запись меняет относительно файла пользователя: если значение равно
    действующему (клиент вернул то, что получил из ядра) - остаётся как в файле, иначе Forbidden.
    Возвращает исправленную копию; без машинных изменений - тот же документ.
    """
    effective = overlay(own, machine)
    result = new
    copied = False

    def edit() -> dict[str, Any]:
        nonlocal result, copied
        if not copied:
            result = copy.deepcopy(new)
            copied = True
        return result

    for name in _section_names(own, new, effective):
        if not is_machine(name) and not _is_key_section(name):
            continue
        if not _is_key_section(name):
            _check(own.get(name, _MISSING), new.get(name, _MISSING), effective.get(name, _MISSING),
                   lambda value, name=name: _restore(edit(), name, None, value))
            continue
        own_sec, new_sec, eff_sec = (item.get(name) if isinstance(item.get(name), dict) else {}
                                     for item in (own, new, effective))
        for key in set(own_sec) | set(new_sec) | set(eff_sec):
            if not is_machine(name, key):
                continue
            _check(own_sec.get(key, _MISSING), new_sec.get(key, _MISSING), eff_sec.get(key, _MISSING),
                   lambda value, name=name, key=key: _restore(edit(), name, key, value))
    return result


def split_write(own: dict[str, Any], new: dict[str, Any], machine: dict[str, Any]) -> tuple[dict[str, Any], dict[str, Any]]:
    """Запись администратора, который работает с данными пользователя.

    Возвращает документ для файла пользователя (машинные параметры в нём остаются как были) и изменения
    машинных параметров относительно действующих значений: {раздел: значение целиком | {ключ: значение}}.
    Отсутствие значения в изменениях - `_MISSING` (параметр удаляется у службы).
    """
    effective = overlay(own, machine)
    result = copy.deepcopy(new)
    changes: dict[str, Any] = {}
    for name in _section_names(own, new, effective):
        if not is_machine(name) and not _is_key_section(name):
            continue
        if not _is_key_section(name):
            if new.get(name, _MISSING) != own.get(name, _MISSING) and new.get(name, _MISSING) != effective.get(name, _MISSING):
                changes[name] = new.get(name, _MISSING)
            _restore(result, name, None, own.get(name, _MISSING))
            continue
        own_sec, new_sec, eff_sec = (item.get(name) if isinstance(item.get(name), dict) else {}
                                     for item in (own, new, effective))
        for key in set(own_sec) | set(new_sec) | set(eff_sec):
            if not is_machine(name, key):
                continue
            if new_sec.get(key, _MISSING) != own_sec.get(key, _MISSING) \
                    and new_sec.get(key, _MISSING) != eff_sec.get(key, _MISSING):
                changes.setdefault(name, {})[key] = new_sec.get(key, _MISSING)
            _restore(result, name, key, own_sec.get(key, _MISSING))
    return result, changes


def apply_changes(document: dict[str, Any], changes: dict[str, Any]) -> dict[str, Any]:
    """Изменения машинных параметров (split_write) поверх документа службы."""
    result = copy.deepcopy(document)
    for name, change in changes.items():
        if isinstance(change, dict) and _is_key_section(name):
            for key, value in change.items():
                _restore(result, name, key, value)
        else:
            _restore(result, name, None, change)
    return result


def _check(own: Any, new: Any, effective: Any, restore: Any) -> None:
    if new == own:
        return
    if new == effective:
        restore(own)
        return
    raise Forbidden(REFUSAL)


def _restore(document: dict[str, Any], section: str, key: str | None, value: Any) -> None:
    if key is None:
        if value is _MISSING:
            document.pop(section, None)
        else:
            document[section] = copy.deepcopy(value)
        return
    target = document.get(section)
    if not isinstance(target, dict):
        target = {}
        document[section] = target
    if value is _MISSING:
        target.pop(key, None)
    else:
        target[key] = copy.deepcopy(value)
