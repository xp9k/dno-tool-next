"""Импорт задач в черновик редактора и загрузка набора задач с сервера."""

from __future__ import annotations

import json
import os
import ssl
import sys
import urllib.error
import urllib.request
from copy import deepcopy
from pathlib import Path
from typing import Any
from uuid import uuid4

import certifi

from core.commands.importing import (
    find_conflicts,
    flatten_tasks,
    format_stats_message,
    merge_command_trees,
    preview_merge,
)
from core.commands.schema import validate_command_tree

COMMANDS_REPO = "xp9k/dno-tool-commands"
COMMANDS_DOWNLOAD_URL = f"https://github.com/{COMMANDS_REPO}"
GITHUB_API = "https://api.github.com"

_LINUX_CA_BUNDLES = (
    Path("/etc/pki/tls/certs/ca-bundle.crt"),
    Path("/etc/ssl/certs/ca-certificates.crt"),
    Path("/etc/ssl/ca-bundle.pem"),
)


def normalize_tree(items: Any) -> list[Any]:
    """Проверить дерево задач черновика и выдать недостающие iid (normalize_tree)."""
    if not isinstance(items, list):
        raise ValueError("Ожидался список")
    result = deepcopy(items)
    seen: set[str] = set()

    def walk(nodes: list[Any]) -> None:
        for node in nodes:
            if not isinstance(node, dict):
                raise ValueError("Недопустимая запись дерева")
            if "commands" in node:
                if not node.get("name"):
                    raise ValueError("Заполните имя и адрес хоста/имя команды")
                if not isinstance(node["commands"], list):
                    raise ValueError("commands должен быть списком")
                if node.get("type", "ssh") not in ("ssh", "sftp", "local"):
                    raise ValueError("Неизвестный тип команды")
                iid = node.get("iid") or uuid4().hex
                if iid in seen:
                    raise ValueError("Повторяющийся iid в дереве")
                node["iid"] = iid
                seen.add(iid)
            elif len(node) == 1 and isinstance(next(iter(node.values())), list):
                walk(next(iter(node.values())))
            else:
                raise ValueError("Недопустимая структура дерева")

    walk(result)
    validate_command_tree(result)
    return result


def _incoming(imported: Any) -> tuple[list[Any], list[str]]:
    """Дерево из файла под схему задач: неизвестные поля отброшены; (дерево, предупреждения)."""
    from core.commands.task_tables import TaskCleaner

    incoming = normalize_tree(imported)
    cleaner = TaskCleaner(strict=False)
    return cleaner.tree(incoming), cleaner.warnings()


def draft_preview(existing: Any, imported: Any) -> dict[str, Any]:
    """Превью импорта в черновик: статистика, число задач, конфликты."""
    data = normalize_tree(existing)
    incoming, _warnings = _incoming(imported)
    return {
        "stats": preview_merge(deepcopy(data), incoming),
        "local_count": len(flatten_tasks(data)),
        "conflicts": find_conflicts(data, incoming),
    }


def draft_import(existing: Any, imported: Any, mode: str, resolution: dict | None) -> dict[str, Any]:
    """Импорт в черновик редактора (CommandDraft.import_commands_from_file)."""
    data = normalize_tree(existing)
    incoming, warnings = _incoming(imported)
    if mode == "replace":
        result = incoming
        stats = {"mode": mode, "total_imported": len(flatten_tasks(incoming))}
        message = f"Импортировано команд: {stats['total_imported']}"
    elif mode == "merge":
        result = deepcopy(data)
        stats = merge_command_trees(result, incoming, resolution=resolution)
        message = format_stats_message(stats, mode)
    else:
        raise ValueError("Неизвестный режим импорта")
    return {"tasks": normalize_tree(result), "message": "\n".join([message, *warnings]), "stats": stats,
            "warnings": warnings}


def create_https_context() -> ssl.SSLContext:
    """Доверие ОС и переносимый набор CA с проверкой TLS."""
    context = ssl.create_default_context()
    if sys.platform.startswith("linux"):
        for bundle in _LINUX_CA_BUNDLES:
            if bundle.is_file():
                context.load_verify_locations(cafile=str(bundle))
                break
    context.load_verify_locations(cafile=certifi.where())
    return context


def _headers(token: str | None = None) -> dict[str, str]:
    headers = {"User-Agent": "dno-tool-updater", "Accept": "application/vnd.github.v3+json"}
    if token is None:
        token = os.environ.get("GITHUB_TOKEN_READ", "")
    if token:
        headers["Authorization"] = f"token {token}"
    return headers


def download_commands_json(token: str | None = None) -> dict[str, Any]:
    """Скачать commands.json из репозитория задач на GitHub (Contents API)."""
    try:
        url = f"{GITHUB_API}/repos/{COMMANDS_REPO}/contents/commands.json"
        headers = _headers(token)
        headers["Accept"] = "application/vnd.github.v3.raw"
        request = urllib.request.Request(url, headers=headers)
        with urllib.request.urlopen(request, timeout=15, context=create_https_context()) as response:
            raw = response.read().decode("utf-8")
        data = json.loads(raw)
        return {"success": True, "message": "Команды загружены с сервера", "data": data, "error": None}
    except (urllib.error.URLError, ssl.SSLError) as error:
        reason = getattr(error, "reason", error)
        certificate_error = isinstance(reason, ssl.SSLCertVerificationError) or (
            isinstance(reason, ssl.SSLError) and reason.reason == "CERTIFICATE_VERIFY_FAILED"
        )
        if certificate_error:
            return {
                "success": False,
                "message": (
                    "Не удалось подтвердить подлинность сервера загрузки (HTTPS).\n\n"
                    "Возможные причины: неверные дата и время на компьютере, "
                    "устаревшие корневые сертификаты, проверка HTTPS антивирусом "
                    "или прокси организации, либо проблема сертификата сервера.\n\n"
                    "Проверьте дату и время, обновите системные сертификаты. "
                    "В сети организации обратитесь к администратору для проверки "
                    "доверия к сертификату прокси.\n\n"
                    "Можно скачать commands.json через браузер со страницы загрузки "
                    "и выбрать «Загрузить из файла». Если браузер тоже сообщает "
                    "об ошибке сертификата, обратитесь к администратору."
                ),
                "data": None,
                "error": str(error),
                "error_code": "certificate_verify_failed",
                "manual_url": COMMANDS_DOWNLOAD_URL,
            }
        return {"success": False, "message": f"Ошибка загрузки команд: {error}", "data": None, "error": str(error)}
    except PermissionError as error:
        return {"success": False, "message": f"Ошибка авторизации: {error}", "data": None, "error": str(error)}
    except ConnectionError as error:
        return {"success": False, "message": f"Сетевая ошибка: {error}", "data": None, "error": str(error)}
    except Exception as error:  # noqa: BLE001 - итог для окна с текстом причины
        return {"success": False, "message": f"Ошибка загрузки команд: {error}", "data": None, "error": str(error)}
