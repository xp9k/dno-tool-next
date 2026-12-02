"""Вызовы Windows для брокера службы: именованный канал, токены, профиль пользователя.

Только Windows. Прототипы заданы явно: без argtypes и restype 64-битные HANDLE обрезались бы до int.
"""

from __future__ import annotations

import contextlib
import ctypes
import sys
from ctypes import wintypes
from typing import Iterator

if sys.platform != "win32":  # pragma: no cover - модуль нужен только в Windows
    raise ImportError("core.service.winapi работает только в Windows")

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
userenv = ctypes.WinDLL("userenv", use_last_error=True)

HANDLE = ctypes.c_void_p
LPVOID = ctypes.c_void_p
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

PIPE_ACCESS_DUPLEX = 0x00000003
FILE_FLAG_FIRST_PIPE_INSTANCE = 0x00080000
PIPE_TYPE_BYTE = 0x0
PIPE_READMODE_BYTE = 0x0
PIPE_WAIT = 0x0
PIPE_REJECT_REMOTE_CLIENTS = 0x8
PIPE_UNLIMITED_INSTANCES = 255
ERROR_PIPE_CONNECTED = 535
ERROR_NO_TOKEN = 1008
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
TOKEN_QUERY = 0x0008
TOKEN_DUPLICATE = 0x0002
TOKEN_IMPERSONATE = 0x0004
SECURITY_IMPERSONATION = 2
TOKEN_IMPERSONATION = 2
TOKEN_USER = 1
SDDL_REVISION_1 = 1


class SECURITY_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("nLength", wintypes.DWORD), ("lpSecurityDescriptor", LPVOID), ("bInheritHandle", wintypes.BOOL)]


class SID_AND_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("Sid", LPVOID), ("Attributes", wintypes.DWORD)]


def _sig(function, restype, *argtypes):
    function.restype = restype
    function.argtypes = list(argtypes)


_sig(kernel32.CreateNamedPipeW, HANDLE, wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
     wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, LPVOID)
_sig(kernel32.ConnectNamedPipe, wintypes.BOOL, HANDLE, LPVOID)
_sig(kernel32.DisconnectNamedPipe, wintypes.BOOL, HANDLE)
_sig(kernel32.ReadFile, wintypes.BOOL, HANDLE, LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), LPVOID)
_sig(kernel32.WriteFile, wintypes.BOOL, HANDLE, LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), LPVOID)
_sig(kernel32.FlushFileBuffers, wintypes.BOOL, HANDLE)
_sig(kernel32.CloseHandle, wintypes.BOOL, HANDLE)
_sig(kernel32.CreateFileW, HANDLE, wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, LPVOID, wintypes.DWORD,
     wintypes.DWORD, HANDLE)
_sig(kernel32.GetCurrentThread, HANDLE)
_sig(kernel32.GetNamedPipeClientProcessId, wintypes.BOOL, HANDLE, ctypes.POINTER(wintypes.ULONG))
_sig(kernel32.GetNamedPipeClientSessionId, wintypes.BOOL, HANDLE, ctypes.POINTER(wintypes.ULONG))
_sig(kernel32.LocalFree, HANDLE, HANDLE)
_sig(advapi32.ImpersonateNamedPipeClient, wintypes.BOOL, HANDLE)
_sig(advapi32.RevertToSelf, wintypes.BOOL)
_sig(advapi32.OpenThreadToken, wintypes.BOOL, HANDLE, wintypes.DWORD, wintypes.BOOL, ctypes.POINTER(HANDLE))
_sig(advapi32.SetThreadToken, wintypes.BOOL, ctypes.POINTER(HANDLE), HANDLE)
_sig(advapi32.GetTokenInformation, wintypes.BOOL, HANDLE, ctypes.c_int, LPVOID, wintypes.DWORD,
     ctypes.POINTER(wintypes.DWORD))
_sig(advapi32.DuplicateTokenEx, wintypes.BOOL, HANDLE, wintypes.DWORD, LPVOID, ctypes.c_int, ctypes.c_int,
     ctypes.POINTER(HANDLE))
_sig(advapi32.ConvertSidToStringSidW, wintypes.BOOL, LPVOID, ctypes.POINTER(wintypes.LPWSTR))
_sig(advapi32.LookupAccountSidW, wintypes.BOOL, wintypes.LPCWSTR, LPVOID, wintypes.LPWSTR,
     ctypes.POINTER(wintypes.DWORD), wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(wintypes.DWORD))
_sig(advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW, wintypes.BOOL, wintypes.LPCWSTR, wintypes.DWORD,
     ctypes.POINTER(LPVOID), ctypes.POINTER(wintypes.ULONG))
_sig(userenv.GetUserProfileDirectoryW, wintypes.BOOL, HANDLE, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD))


def last_error() -> OSError:
    code = ctypes.get_last_error()
    return ctypes.WinError(code)


def close(handle) -> None:
    if handle and handle != INVALID_HANDLE_VALUE:
        kernel32.CloseHandle(handle)


def current_thread_token(access: int = TOKEN_IMPERSONATE | TOKEN_QUERY):
    """Токен имперсонации текущего потока или None, если поток работает от токена процесса."""
    token = HANDLE()
    if advapi32.OpenThreadToken(kernel32.GetCurrentThread(), access, True, ctypes.byref(token)):
        return token.value
    if ctypes.get_last_error() != ERROR_NO_TOKEN:
        raise last_error()
    return None


def set_thread_token(token) -> None:
    """Включить токен имперсонации на текущем потоке; None - вернуться к токену процесса."""
    if not advapi32.SetThreadToken(None, token):
        raise last_error()


def token_sid(token) -> tuple[str, str]:
    """(SID, имя учётной записи) владельца токена."""
    size = wintypes.DWORD()
    advapi32.GetTokenInformation(token, TOKEN_USER, None, 0, ctypes.byref(size))
    buffer = ctypes.create_string_buffer(size.value)
    if not advapi32.GetTokenInformation(token, TOKEN_USER, buffer, size.value, ctypes.byref(size)):
        raise last_error()
    sid_ptr = ctypes.cast(buffer, ctypes.POINTER(SID_AND_ATTRIBUTES)).contents.Sid
    text = wintypes.LPWSTR()
    if not advapi32.ConvertSidToStringSidW(sid_ptr, ctypes.byref(text)):
        raise last_error()
    try:
        sid = text.value or ""
    finally:
        kernel32.LocalFree(ctypes.cast(text, HANDLE))
    name_len, domain_len, kind = wintypes.DWORD(256), wintypes.DWORD(256), wintypes.DWORD()
    name, domain = ctypes.create_unicode_buffer(256), ctypes.create_unicode_buffer(256)
    full = sid
    if advapi32.LookupAccountSidW(None, sid_ptr, name, ctypes.byref(name_len), domain, ctypes.byref(domain_len),
                                  ctypes.byref(kind)):
        full = f"{domain.value}\\{name.value}" if domain.value else name.value
    return sid, full


TOKEN_ELEVATION = 20


def token_elevated(token) -> bool:
    """Токен повышен (UAC): клиент запущен от имени администратора."""
    elevation = wintypes.DWORD(0)
    size = wintypes.DWORD()
    if not advapi32.GetTokenInformation(token, TOKEN_ELEVATION, ctypes.byref(elevation), ctypes.sizeof(elevation),
                                        ctypes.byref(size)):
        return False
    return bool(elevation.value)


def profile_directory(token) -> str:
    size = wintypes.DWORD(0)
    userenv.GetUserProfileDirectoryW(token, None, ctypes.byref(size))
    if not size.value:
        raise last_error()
    buffer = ctypes.create_unicode_buffer(size.value)
    if not userenv.GetUserProfileDirectoryW(token, buffer, ctypes.byref(size)):
        raise last_error()
    return buffer.value


def duplicate_for_impersonation(token):
    """Копия токена, которую можно подставлять потокам (живёт, пока открыт дескриптор)."""
    duplicate = HANDLE()
    access = TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE
    if not advapi32.DuplicateTokenEx(token, access, None, SECURITY_IMPERSONATION, TOKEN_IMPERSONATION,
                                     ctypes.byref(duplicate)):
        raise last_error()
    return duplicate.value


@contextlib.contextmanager
def thread_token(token) -> Iterator[None]:
    """Блок идёт с токеном имперсонации (None - от токена процесса); прежнее состояние возвращается."""
    previous = current_thread_token()
    set_thread_token(token)
    try:
        yield
    finally:
        try:
            set_thread_token(previous)
        finally:
            if previous:
                close(previous)
