"""Хранилище камер: параметры (раздел настроек `camera`), камеры (таблица `cameras`),
модели камер с учётными данными.

Учётные данные камер - записи области cameras хранилища учётных данных
(core/storage/credentials.py); камера ссылается на свою запись, без ссылки берётся запись
по умолчанию. Удаление записи база доводит сама: ссылка камеры становится NULL.

Чтение восстанавливает исправные поля; если раздел не читается, сохранение
блокируется (`load_error`), чтобы не затереть данные.
"""

from __future__ import annotations

import sqlite3
from copy import deepcopy
from dataclasses import asdict
from typing import Any, Callable

from core.cameras import tables
from core.cameras.config import TREE_FIELDS, CameraConfig, normalize_camera_config
from core.cameras.model import CAMERA_CREDENTIALS_REQUIRED, CameraModel, camera_credentials_notice
from core.errors import Invalid


def resolve_camera_credentials(known: dict[str, tuple[str, str]], own_iid: str, default_iid: str
                               ) -> tuple[str, str, str]:
    """(логин, пароль, ошибка) камеры: свои учётные данные -> по умолчанию -> без авторизации.

    known - {iid: (логин, открытый секрет)} учётных данных камер. Ссылка на отсутствующую
    запись не подменяется другой: возвращается требование заполнить данные для входа.
    """
    for iid in (own_iid, default_iid):
        if not iid:
            continue
        entry = known.get(iid)
        if entry is None:
            return "", "", CAMERA_CREDENTIALS_REQUIRED
        return entry[0], entry[1], ""
    return "", "", ""


class CameraStore:
    def __init__(self, settings_store: Any, credentials: Any) -> None:
        self._settings = settings_store
        self._credentials = credentials

    def _raw(self) -> dict[str, Any]:
        """Раздел параметров и дерево камер из таблицы - в форме CameraConfig."""
        section = self._settings.document().get("camera", {})
        if not isinstance(section, dict):
            raise ValueError("Настройки камер должны быть объектом")
        data = deepcopy(section)
        tree, ids, links = tables.rows_to_tree(tables.read_rows(self._settings.database))
        data.update(cameras=tree, camera_ids=ids, camera_credentials=links)
        return data

    def load(self) -> tuple[CameraConfig, str]:
        """(настройки, ошибка загрузки); при ошибке - настройки по умолчанию."""
        try:
            return normalize_camera_config(self._raw(), strict=False), ""
        except Exception as error:  # noqa: BLE001 - текст ошибки показывается окну
            return CameraConfig(), (f"Не удалось загрузить настройки камер: {error}. "
                                    "Сохранение заблокировано, сохранённые данные не изменены.")

    def settings(self) -> CameraConfig:
        return self.load()[0]

    def load_error(self) -> str:
        return self.load()[1]

    def resolve(self, own_iid: str, default_iid: str | None = None) -> tuple[str, str, str]:
        """(логин, пароль, ошибка) по ссылке камеры; default_iid None - сохранённые по умолчанию."""
        if default_iid is None:
            default_iid = self._credentials.default_iid("cameras")
        return resolve_camera_credentials(self._credentials.secrets("cameras"), own_iid, default_iid)

    def resolver(self, default_iid: str | None = None) -> Callable[[str], tuple[str, str, str]]:
        """То же, что resolve, для многих камер: учётные данные читаются один раз."""
        if default_iid is None:
            default_iid = self._credentials.default_iid("cameras")
        known = self._credentials.secrets("cameras")
        return lambda own_iid: resolve_camera_credentials(known, own_iid, default_iid)

    def cameras(self, cfg: CameraConfig | None = None) -> list[CameraModel]:
        """Модели камер из иерархии «адрес - кабинет - камера» с учётными данными."""
        cfg = cfg or self.settings()
        known = self._credentials.secrets("cameras")
        default_iid = self._credentials.default_iid("cameras")
        result: list[CameraModel] = []
        for address, cabinets in (cfg.cameras or {}).items():
            for cabinet, cams in (cabinets or {}).items():
                for camera_name, ip in (cams or {}).items():
                    iid = cfg.camera_ids.get(f"{address}::{cabinet}::{camera_name}", "")
                    login, password, error = resolve_camera_credentials(
                        known, cfg.camera_credentials.get(iid, ""), default_iid)
                    result.append(CameraModel(
                        address=address, cabinet=cabinet, camera_name=camera_name, ip_address=ip,
                        login=login, password=password, output_path=cfg.output,
                        path_mask=cfg.path_mask, file_mask=cfg.file_mask, iid=iid, credential_error=error))
        return result

    def credentials_notice(self) -> str:
        return camera_credentials_notice(sum(bool(camera.credential_error) for camera in self.cameras()))

    def save(self, data: dict[str, Any]) -> CameraConfig:
        """Проверить и записать параметры и камеры; ошибка проверки - отказ без записи.

        Камера без идентификатора в camera_ids сохраняет прежний (по адресу, кабинету и
        имени), новая получает новый. Ссылка на учётные данные, которых нет среди
        учётных данных камер, - отказ.
        """
        current, error = self.load()
        if error:
            raise Invalid(error)
        if not isinstance(data, dict):
            raise Invalid("Настройки камер должны быть объектом")
        data = dict(data)
        ids = data.get("camera_ids", {})
        if isinstance(ids, dict):
            data["camera_ids"] = {**current.camera_ids, **ids}
        try:
            checked = normalize_camera_config(data)
        except (ValueError, TypeError) as exc:
            raise Invalid(str(exc)) from None
        section = {key: value for key, value in asdict(checked).items() if key not in TREE_FIELDS}
        rows = tables.tree_to_rows(checked.cameras, checked.camera_ids, checked.camera_credentials)

        def write_rows(conn: sqlite3.Connection) -> None:
            # Проверка внутри транзакции записи: учётные данные не удалят между проверкой и записью.
            known = tables.known_credentials(conn)
            if any(row["credential_iid"] and row["credential_iid"] not in known for row in rows):
                raise Invalid("Учётные данные не найдены")
            tables.write_rows(conn, rows)

        self._settings.replace_section("camera", section, "camera", also=write_rows)
        return checked
