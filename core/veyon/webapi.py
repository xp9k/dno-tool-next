"""Клиент Veyon WebAPI (REST на машине оператора, порт 11080 по умолчанию).

Аутентификация - по Veyon key-file (RSA). Порядок Veyon: одна авторизация, затем
много GET /framebuffer по таймеру. Соединение живёт по Connection-Uid независимо от
HTTP-сокетов; таймер простоя сервера (60 с) сбрасывается каждым авторизованным
запросом, срок жизни - 3 часа (поле validUntil ответа авторизации).

Протокол - plugins/webapi/ Veyon (WebApiController.cpp: performAuthentication,
getFramebuffer, listFeatures, getFeatureStatus, setFeatureStatus; WebApiConfiguration.h:
ConnectionLimit=32, ConnectionIdleTimeout=60, ConnectionLifetime=3).

requests.Session держит HTTP keep-alive между запросами. Кроме кадров клиент управляет
функциями (блокировка, сообщение и т. п.) через PUT /api/v1/feature/{uid}.
"""

from __future__ import annotations

import json
import logging
import os
import sys
import time
from typing import ClassVar

import requests

log = logging.getLogger(__name__)


class WebAPIClient:
    """Соединение WebAPI с одним удалённым хостом: кадры и функции."""

    # UID функций Veyon.
    FEATURE_SCREEN_LOCK = "ccb535a2-1d24-4cc1-a709-8b47d2b2ac79"
    FEATURE_LOCK_INPUT_DEVICES = "e4a77879-e544-4fec-bc18-e534f33b934c"
    FEATURE_USER_LOGOFF = "7311d43d-ab53-439e-a03a-8cb25f7ed526"
    FEATURE_POWER_DOWN = "6f5a27a0-0e2f-496e-afcc-7aae62eede10"
    FEATURE_REBOOT = "4f7d98f0-395a-4fff-b968-e49b8d0f748c"
    FEATURE_USER_LOGIN = "7310707d-3918-460d-a949-65bd152cb958"
    FEATURE_START_APP = "da9ca56a-b2ad-4fff-8f8a-929b2927b442"
    FEATURE_OPEN_WEBSITE = "8a11a75d-b3db-48b6-b9cb-f8422ddd5b0c"
    FEATURE_TEXT_MESSAGE = "e75ae9c8-ac17-4d00-8f0d-019348346208"

    # UID способов входа (WebApiAuthenticationProxy.cpp).
    AUTH_METHOD_KEY_FILE = "0c69b301-81b4-42d6-8fae-128cdd113314"
    AUTH_METHOD_LOGON = "63611f7c-b457-42c7-832e-67d0f9281085"

    # Коды ошибок (WebApiController.h, enum class Error).
    ERROR_NONE = 0
    ERROR_INVALID_DATA = 1
    ERROR_INVALID_CONNECTION = 2
    ERROR_INVALID_FEATURE = 3
    ERROR_INVALID_CREDENTIALS = 4
    ERROR_AUTH_METHOD_NOT_AVAILABLE = 5
    ERROR_AUTH_FAILED = 6
    ERROR_CONN_LIMIT_REACHED = 7
    ERROR_CONN_TIMED_OUT = 8
    ERROR_UNSUPPORTED_IMAGE_FORMAT = 9
    ERROR_FRAMEBUFFER_NOT_AVAILABLE = 10
    ERROR_FRAMEBUFFER_ENCODING_ERROR = 11
    ERROR_PROTOCOL_MISMATCH = 12

    # Заголовок токена соединения (сервер сравнивает без учёта регистра).
    CONNECTION_UID_HEADER = "Connection-Uid"

    # Текст сервера не показывается: в нём могут быть учётные данные или токены.
    _ERROR_MESSAGES: ClassVar[dict[int, str]] = {
        1: "Invalid request data",
        2: "Invalid connection",
        3: "Invalid feature",
        4: "Invalid credentials",
        5: "Authentication method unavailable",
        6: "Authentication failed",
        7: "Connection limit reached",
        8: "Connection timed out",
        9: "Unsupported image format",
        10: "Framebuffer unavailable",
        11: "Framebuffer encoding failed",
        12: "Protocol mismatch",
    }

    class Error(RuntimeError):
        """Из ответа берётся только числовой код, текст - свой."""

        def __init__(self, error) -> None:
            self.code: int = -1
            try:
                error_object = json.loads(error)
                code = error_object["error"]["code"]
                if isinstance(code, int) and not isinstance(code, bool):
                    self.code = code
            except (json.JSONDecodeError, KeyError, TypeError):
                pass
            self.message = WebAPIClient._ERROR_MESSAGES.get(self.code, "Invalid WebAPI response")
            super().__init__(f"WebAPI error {self.code}: {self.message}")

    def __init__(self, api_url: str, client: str) -> None:
        """api_url - базовый URL WebAPI ('http://localhost:11080/api/v1/'), client - адрес хоста."""
        self.api_url = api_url
        self.client = client
        self._session = requests.Session()
        # Прокси из окружения к локальному WebAPI не применяются.
        self._session.trust_env = False
        self._connection_uid: str | None = None
        self._valid_until: float = 0.0
        self._authenticated_at: float = 0.0
        self.last_auth_error: WebAPIClient.Error | None = None
        self.last_auth_error_code: str | None = None

    def __del__(self) -> None:
        try:
            self.close_connection()
        except Exception:  # noqa: BLE001 - деструктор не бросает
            pass

    # --- Публичный API ---------------------------------------------------------

    def is_authenticated(self) -> bool:
        """Соединение авторизовано и срок жизни (validUntil) не истёк."""
        return self._connection_uid is not None and time.time() < self._valid_until

    def authenticate(self, method: str, credentials: dict) -> bool:
        """POST /authentication/{client} -> {connection-uid, validUntil}."""
        self.last_auth_error = None
        self.last_auth_error_code = None
        try:
            result = self._post(f"authentication/{self.client}", {"method": method, "credentials": credentials})
        except WebAPIClient.Error as error:
            self.last_auth_error = error
            self.last_auth_error_code = f"webapi_{error.code}"
            return False
        except requests.Timeout:
            self.last_auth_error_code = "webapi_timeout"
            return False
        except requests.RequestException:
            self.last_auth_error_code = "webapi_connection_error"
            return False
        if not isinstance(result, dict):
            self.last_auth_error_code = "webapi_invalid_auth_response"
            return False
        uid = result.get("connection-uid")
        if not isinstance(uid, str) or not uid:
            self.last_auth_error_code = "webapi_invalid_auth_response"
            return False
        self._connection_uid = uid
        self._authenticated_at = time.time()
        valid_until = result.get("validUntil")
        if isinstance(valid_until, (int, float)) and not isinstance(valid_until, bool):
            self._valid_until = float(valid_until)
        else:
            self._valid_until = self._authenticated_at + 3 * 3600  # срок по умолчанию
        return True

    def authenticate_with_key_file(self, keyname: str, keydata: str | None = None) -> bool:
        """Вход по Veyon key-file; без keydata ключ читается из каталога Veyon."""
        if not keydata:
            if sys.platform == "win32":
                key_path = os.path.join(os.environ.get("PROGRAMDATA", r"C:\ProgramData"), "Veyon", "keys",
                                        "private", keyname, "key")
            else:
                key_path = os.path.join("/etc/veyon/keys/private", keyname, "key")
            with open(key_path, encoding="utf-8") as keyfile:
                keydata = keyfile.read()
        return self.authenticate(self.AUTH_METHOD_KEY_FILE, {"keyname": keyname, "keydata": keydata})

    def wait_for_framebuffer(self, timeout: int = 30) -> bool:
        """Ждать кадр, опрашивая раз в секунду; «кадр недоступен» (10) - холодный старт."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                if self.get_image():
                    return True
            except WebAPIClient.Error as error:
                if error.code != self.ERROR_FRAMEBUFFER_NOT_AVAILABLE:
                    raise
            time.sleep(1)
        return False

    def get_image(self, width: int = 0, height: int = 0, format: str = "png", compression: int = 5,
                  quality: int = 75) -> bytes | None:
        """GET /framebuffer; сервер кэширует результат на 1 с. Ошибка - WebAPIClient.Error."""
        params: dict = {"format": format, "compression": compression, "quality": quality}
        if width > 0:
            params["width"] = width
        if height > 0:
            params["height"] = height
        return self._get_binary("framebuffer", params)

    def list_features(self) -> list:
        data = self._get("feature")
        return data if isinstance(data, list) else []

    def get_feature_status(self, uid: str) -> bool | None:
        data = self._get(f"feature/{uid}")
        if isinstance(data, dict):
            return bool(data.get("active", False))
        return None

    def set_feature_status(self, uid: str, active: bool, arguments: dict | None = None) -> None:
        """PUT /feature/{uid}: запуск (active) или остановка; аргументы в camelCase."""
        payload: dict[str, object] = {"active": active}
        if arguments:
            payload["arguments"] = arguments
        self._put(f"feature/{uid}", payload)

    def close_connection(self) -> None:
        """DELETE /authentication/{client} и закрытие HTTP-сессии (освобождает слот лимита)."""
        if self._connection_uid is not None:
            try:
                # Короткий срок: закрытие не должно ждать 10 с на выключенном хосте.
                self._delete(f"authentication/{self.client}", timeout=(2, 2))
            except Exception as error:  # noqa: BLE001 - закрытие без гарантий
                log.debug("WebAPI: закрытие не удалось (%s)", type(error).__name__)
            finally:
                self._connection_uid = None
                self._valid_until = 0.0
        # Сессия держит сокет keep-alive и после DELETE.
        try:
            self._session.close()
        except Exception as error:  # noqa: BLE001
            log.debug("WebAPI: закрытие HTTP не удалось (%s)", type(error).__name__)

    # --- HTTP ------------------------------------------------------------------

    def _headers(self) -> dict:
        if self._connection_uid is None:
            return {}
        return {self.CONNECTION_UID_HEADER: self._connection_uid}

    def _get(self, method: str, params: dict | None = None) -> dict | list | None:
        response = self._session.get(self.api_url + method, headers=self._headers(), params=params or {},
                                     timeout=10)
        if response.status_code != 200:
            return None
        try:
            return response.json()
        except json.JSONDecodeError:
            return None

    def _get_binary(self, method: str, params: dict | None = None) -> bytes | None:
        response = self._session.get(self.api_url + method, headers=self._headers(), params=params or {},
                                     timeout=10)
        if response.status_code != 200:
            raise WebAPIClient.Error(response.text)
        return response.content

    def _post(self, method: str, data: dict | None = None) -> dict | None:
        response = self._session.post(self.api_url + method, headers=self._headers(), json=data or {}, timeout=10)
        if response.status_code != 200:
            raise WebAPIClient.Error(response.text)
        try:
            return response.json()
        except json.JSONDecodeError:
            return None

    def _put(self, method: str, data: dict | None = None) -> dict | None:
        response = self._session.put(self.api_url + method, headers=self._headers(), json=data or {}, timeout=10)
        if response.status_code != 200:
            raise WebAPIClient.Error(response.text)
        try:
            return response.json()
        except json.JSONDecodeError:
            return None

    def _delete(self, method: str, timeout=10) -> dict | None:
        response = self._session.delete(self.api_url + method, headers=self._headers(), timeout=timeout)
        if response.status_code != 200:
            raise WebAPIClient.Error(response.text)
        try:
            return response.json()
        except json.JSONDecodeError:
            return None
