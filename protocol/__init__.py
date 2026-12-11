"""Общий контракт ядра и клиента: версии, пути, модели API и событий.

Пакет не зависит ни от Qt, ни от FastAPI: его импортируют оба процесса.
"""

__version__ = "0.25.750"

# Несовместимое изменение API меняет и это число, и префикс маршрутов.
API_VERSION = 1
API_PREFIX = f"/api/v{API_VERSION}"

# Возможности текущей версии ядра; клиент проверяет их, а не номер версии.
CAPABILITIES = ("events", "hosts", "status", "settings", "credentials", "ssh_keys", "hosts_import", "commands", "jobs", "ansible", "text_highlight", "thumbnails", "vnc", "vnc_host", "veyon", "features")
