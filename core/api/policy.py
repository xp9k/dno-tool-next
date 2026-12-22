"""Какие маршруты API требуют прав на параметры машины.

Принципал без этих прав (пользовательский runtime в службе) читает почти всё, но не меняет веб,
ноды, агентов хостов, службу и параметры машины. Правило по префиксу: новый маршрут записи в /web,
/nodes, /agents, /tls-key или /daemon защищён сразу, без правки списка. Смешанные маршруты настроек (/settings, /scanner/settings,
/cameras/settings, /thumbnails/settings, /veyon/settings и др.) пропускаются: машинные поля отклоняет хранилище настроек.
"""

from __future__ import annotations

from protocol import API_PREFIX

SAFE_METHODS = frozenset({"GET", "HEAD", "OPTIONS"})
# Первый сегмент пути: запись в этих разделах - дело машины.
MACHINE_PREFIXES = frozenset({"web", "nodes", "agents", "daemon", "tls-key"})
# Остальные точные маршруты записи (метод, путь после префикса API).
MACHINE_EXACT = frozenset({
    ("PUT", "/storage/mode"),
    ("POST", "/system/shutdown"),
    ("POST", "/veyon/admin"),
    ("POST", "/veyon/diagnostics"),
    ("POST", "/monitor/veyon-restart"),
})
# Чтение, которое отдаёт секрет машины.
MACHINE_SECRET_READS = frozenset({"/nodes/access-key", "/agents/enroll-key", "/agents/script", "/agents/package"})
# Запись, которая принадлежит пользователю, хотя лежит в разделе нод: видимость секций в дереве.
USER_EXACT = frozenset({("PUT", "/nodes/visibility")})


# Маршруты, которые принадлежат службе, а не данным пользователя: запрос администратора, работающего с
# данными пользователя, выполняет системный runtime (веб, ноды, служебные действия Veyon). Остальное -
# `/storage/mode` (данные самого пользователя) и смешанные настройки - его собственный runtime.
USER_DATA_MACHINE_ROUTES = frozenset({("PUT", "/storage/mode")})


def belongs_to_system_runtime(method: str, path: str) -> bool:
    """Запрос администратора уходит в системный runtime (токен службы подставляет диспетчер)."""
    rel = path[len(API_PREFIX):] if path.startswith(API_PREFIX) else path
    if (method.upper(), rel) in USER_DATA_MACHINE_ROUTES or (method.upper(), rel) == ("POST", "/system/shutdown"):
        return False
    return requires_machine_rights(method, path)


def requires_machine_rights(method: str, path: str) -> bool:
    """Маршрут (метод и шаблон пути, например /api/v1/nodes/{iid}) доступен только с правами машины."""
    rel = path[len(API_PREFIX):] if path.startswith(API_PREFIX) else path
    method = method.upper()
    if (method, rel) in USER_EXACT:
        return False
    if rel in MACHINE_SECRET_READS:
        return True
    if method in SAFE_METHODS:
        return False
    first = rel.strip("/").split("/", 1)[0]
    return first in MACHINE_PREFIXES or (method, rel) in MACHINE_EXACT
