"""Меню GRUB установленной системы: разбор настроек и новые тексты файлов, без обращения к дискам.

Тексты grub.cfg, grubenv и /etc/default/grub отдаёт remote_clone.grub_read, записывает remote_clone.grub_write.
Параметры (пункт по умолчанию, ожидание, параметры ядра) меняются точечно сразу в двух местах: в готовом
grub.cfg, чтобы они действовали при следующей загрузке, и в /etc/default/grub, чтобы их сохранила пересборка
меню самой системой. Пересборка (remote_clone.grub_generate) - отдельное действие: compare показывает, чем новое
меню отличается от прежнего, verify отклоняет меню, с которым система не загрузится.
"""

from __future__ import annotations

import posixpath
import re
import shlex
from collections import Counter
from typing import Any

from core.hosts.partitions.model import ModelError

ENV_HEADER = "# GRUB Environment Block\n"
ENV_SIZE = 1024
STYLES = {"menu": "показывать", "countdown": "отсчёт, меню по Esc", "hidden": "скрыто, меню по Esc"}
TIMEOUT_MAX = 600
CMDLINE_KEYS = ("GRUB_CMDLINE_LINUX", "GRUB_CMDLINE_LINUX_DEFAULT")
# Параметр ядра без кавычек и подстановок: он попадает и в скрипт оболочки, и в скрипт GRUB.
PARAM_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.,:=/+@%-]*$")
# Эти параметры для каждого ядра подставляет сам генератор меню.
OWN_PARAMS = ("root", "rootflags", "BOOT_IMAGE", "initrd")
HEADER_SECTION = "/etc/grub.d/00_header"
LINUX_SECTION = "/etc/grub.d/10_linux"
SECTION_RE = re.compile(r"^### (BEGIN|END) (\S+) ###$")
DEFAULT_RE = re.compile(r'^(\s*set default=")([^"]*)("\s*)$')
STYLE_RE = re.compile(r"^(\s*set timeout_style=)(\w+)(\s*)$")
TIMEOUT_RE = re.compile(r"^(\s*set timeout=)(-?\d+)(\s*)$")
SLEEP_RE = re.compile(r"^(\s*elif sleep(?: --\w+)* )(-?\d+)( ; then\s*)$")
LINUX_RE = re.compile(r"^(\s*linux(?:efi|16)?\s+\S+)(.*)$")
# Отметка загрузки один раз в 00_header.
ONCE_RE = re.compile(r"^([ \t]*)save_env next_entry\n[ \t]*set boot_once=true\n", re.M)
ONCE_EXPORT_RE = re.compile(r"^[ \t]*export boot_once[ \t]*$", re.M)
SAVED = "${saved_entry}"
NEXT = "${next_entry}"
# Параметры menuentry и submenu со значением; $menuentry_id_option в grub.cfg равен --id.
HEAD_VALUES = {"--class", "--users", "--hotkey", "--source", "--id", "$menuentry_id_option"}


# --- Разбор ---------------------------------------------------------------------------------------


def _words(line: str) -> list[str]:
    try:
        return shlex.split(line)
    except ValueError:
        # Незакрытая кавычка: строка чужого скрипта, пунктом меню она не бывает.
        return line.split()


def _head(words: list[str]) -> tuple[str, str]:
    """Название и id из слов заголовка пункта: у МОС --unrestricted стоит и до, и после названия."""
    title, ident = None, ""
    items = iter(words)
    for word in items:
        name, sep, value = word.partition("=")
        if name in HEAD_VALUES:
            value = value if sep else next(items, "")
            if name in ("--id", "$menuentry_id_option"):
                ident = value
        elif not word.startswith("--") and title is None:
            title = word
    return title or "", ident


def parse_menu(text: str) -> list[dict[str, Any]]:
    """Дерево пунктов grub.cfg: {kind, title, id, section, children, line, kernel, args, initrd}."""
    top: list[dict[str, Any]] = []
    stack: list[dict[str, Any] | None] = []
    section = ""
    for number, line in enumerate(text.split("\n")):
        line = line.strip()
        mark = SECTION_RE.match(line)
        if mark:
            section = mark.group(2) if mark.group(1) == "BEGIN" else ""
            continue
        if not line or line.startswith("#"):
            continue
        words = _words(line)
        node = next((n for n in reversed(stack) if n is not None), None)
        if words[-1:] == ["{"]:
            if words[0] not in ("menuentry", "submenu"):
                stack.append(None)
                continue
            title, ident = _head(words[1:-1])
            entry = dict(kind=words[0], title=title, id=ident, section=section, children=[], line=None, kernel="",
                         args=[], initrd=[])
            (node["children"] if node else top).append(entry)
            stack.append(entry)
        elif words == ["}"]:
            if stack:
                stack.pop()
        elif stack and stack[-1] is not None and words:
            if words[0] in ("linux", "linuxefi", "linux16") and len(words) > 1:
                node.update(line=number, kernel=words[1], args=line.split()[2:])
            elif words[0] in ("initrd", "initrdefi", "initrd16"):
                node["initrd"] = words[1:]
    return top


def _part(node: dict[str, Any], siblings: list[dict[str, Any]], index: int) -> str:
    """Чем пункт назвать в default: id, название или номер. GRUB берёт первый пункт с таким id или названием,
    а строку, которая начинается с цифры, читает как номер."""
    for value in (node["id"], node["title"]):
        same = [n for n in siblings if value in (n["id"], n["title"])]
        if value and len(same) == 1 and not re.match(r"[\s\d]", value) and not re.search(r"[\"'$`\\\x00-\x1f]", value):
            return value.replace(">", ">>")
    return str(index)


def flatten(nodes: list[dict[str, Any]], prefix: str = "", titles: tuple[str, ...] = ()) -> list[dict[str, Any]]:
    """Пункты меню по порядку: ref - значение default («подменю>пункт»), path - названия с подменю."""
    result: list[dict[str, Any]] = []
    for index, node in enumerate(nodes):
        ref, path = prefix + _part(node, nodes, index), (*titles, node["title"])
        if node["kind"] == "submenu":
            result += flatten(node["children"], ref + ">", path)
        else:
            result.append(dict(node, ref=ref, path=path))
    return result


def bootable(entries: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Пункты, которые есть смысл выбирать по умолчанию: не «Вернуться в главное меню» подменю МОС."""
    return [e for e in entries if e["kernel"] or not (e["section"] == LINUX_SECTION and len(e["path"]) > 1)]


def resolve(value: str, nodes: list[dict[str, Any]]) -> str:
    """ref пункта, который GRUB загрузит при default=value; пусто - такого нет (GRUB возьмёт первый)."""
    prefix = ""
    while nodes:
        head, rest = re.fullmatch(r"((?:[^>]|>>)*)(?:>(?!>)(.*))?", value, re.S).groups()
        name = head.replace(">>", ">")
        number = re.match(r"\s*(\d+)", name)
        index = int(number.group(1)) if number else next(
            (i for i, n in enumerate(nodes) if name and name in (n["title"], n["id"])), -1)
        if not 0 <= index < len(nodes):
            return ""
        node = nodes[index]
        prefix += _part(node, nodes, index)
        if node["kind"] != "submenu":
            return prefix
        nodes, value, prefix = node["children"], rest or "0", prefix + ">"
    return ""


def parse_env(text: str | None) -> dict[str, str]:
    """Переменные блока окружения GRUB (grubenv)."""
    result = {}
    for line in re.split(r"(?<!\\)\n", text or ""):
        name, sep, value = line.partition("=")
        if sep and not line.startswith("#"):
            result[name] = re.sub(r"\\(.)", r"\1", value, flags=re.S)
    return result


def env_set(text: str | None, changes: dict[str, str | None]) -> str:
    """Блок окружения с новыми значениями (None - убрать). Размер блока прежний: GRUB пишет в него на месте."""
    if text is None:
        text = ENV_HEADER + "#" * (ENV_SIZE - len(ENV_HEADER))
    size = len(text.encode("utf-8", "surrogateescape"))
    if not text.startswith(ENV_HEADER) or size < ENV_SIZE:
        raise ModelError("Файл grubenv повреждён: восстановите его в системе (grub2-editenv create)")
    lines = re.split(r"(?<!\\)\n", text[len(ENV_HEADER):])
    # Последняя «строка» - заполнитель из «#», остальные строки с «#» - предупреждение grub2-editenv.
    keep = [line for line in lines if line.strip("#") and line.partition("=")[0] not in changes]
    for name, value in changes.items():
        if value is not None:
            keep.append(name + "=" + re.sub(r"([\\\n])", r"\\\1", value))
    body = ENV_HEADER + "".join(line + "\n" for line in keep)
    left = size - len(body.encode("utf-8", "surrogateescape"))
    if left < 0:
        raise ModelError("В блоке окружения GRUB (grubenv) не хватает места")
    return body + "#" * left


def _assignments(text: str, key: str) -> list[tuple[int, str]]:
    pattern = re.compile(r"^\s*(?:export\s+)?%s=(.*)$" % re.escape(key))
    return [(n, m.group(1)) for n, m in ((n, pattern.match(line)) for n, line in enumerate(text.split("\n"))) if m]


def defaults_get(text: str, key: str) -> str | None:
    """Значение /etc/default/grub (действует последнее присваивание); None - не задано."""
    found = _assignments(text, key)
    if not found:
        return None
    raw = found[-1][1]
    try:
        words = shlex.split(raw, comments=True)
    except ValueError:
        words = ["", ""]
    if len(words) > 1 or re.search(r"[$`]", re.sub(r"'[^']*'", "", raw)):
        raise ModelError(f"{key} в /etc/default/grub задан не простой строкой: правьте его в системе")
    return words[0] if words else ""


def defaults_set(text: str, key: str, value: str) -> str:
    """Новое значение на месте действующего присваивания, без него - строкой в конце файла."""
    if re.search(r"[\"$`\\\x00-\x1f]", value):
        raise ModelError(f"Недопустимые символы в значении {key}: {value}")
    line = f'{key}="{value}"'
    found = _assignments(text, key)
    if not found:
        return text + ("" if not text or text.endswith("\n") else "\n") + line + "\n"
    lines = text.split("\n")
    lines[found[-1][0]] = line
    return "\n".join(lines)


# --- Состояние ------------------------------------------------------------------------------------


def _header(text: str) -> dict[str, Any]:
    """Номера строк 00_header, которые правит консоль: default и style (None - нет или не одна), timeouts, sleeps."""
    found: dict[str, list[int]] = {"default": [], "style": [], "timeouts": [], "sleeps": []}
    section = ""
    for number, line in enumerate(text.split("\n")):
        mark = SECTION_RE.match(line.strip())
        if mark:
            section = mark.group(2) if mark.group(1) == "BEGIN" else ""
        elif section == HEADER_SECTION:
            default = DEFAULT_RE.match(line)
            if default and default.group(2) != NEXT:
                found["default"].append(number)
            elif STYLE_RE.match(line):
                found["style"].append(number)
            elif TIMEOUT_RE.match(line):
                found["timeouts"].append(number)
            elif SLEEP_RE.match(line):
                found["sleeps"].append(number)
    # Второй набор строк появляется у машин с кнопкой загрузки (GRUB_BUTTON_CMOS_ADDRESS): какой из них
    # действует, решает прошивка.
    one = {key: found[key][0] if len(found[key]) == 1 else None for key in ("default", "style")}
    return dict(found, **one)


def state(info: dict[str, Any]) -> dict[str, Any]:
    """Что задано сейчас: пункты, действующие значения и причины, по которым значение нельзя менять."""
    files = info["files"]
    text = files.get("cfg") or ""
    lines = text.split("\n")
    nodes = parse_menu(text)
    entries = bootable(flatten(nodes))
    env = parse_env(files.get("env"))
    header = _header(text)
    locked: dict[str, str] = {}
    general = ""
    if not text.strip():
        general = "Файла grub.cfg нет или он пуст: пересоберите меню"
    elif "blscfg" in text:
        general = "Меню строится из записей BLS (blscfg): консоль их не правит"
    elif info.get("esp_menu"):
        general = f"Загрузчик читает меню с раздела EFI ({info['esp_menu']}): консоль его не правит"
    elif not entries:
        general = "В grub.cfg нет пунктов меню: пересоберите меню"
    defaults = files.get("defaults")
    if defaults is None and not general:
        general = "Нет файла /etc/default/grub"
    if general:
        locked = {key: general for key in ("default", "timeout", "params", "next")}
    result: dict[str, Any] = dict(entries=entries, nodes=nodes, header=header, env=env, locked=locked, general=general,
                                  default="", saved=False, style="", timeout=None, params=[], next="",
                                  remembers=False)
    if general:
        return result

    if header["default"] is None:
        locked["default"] = "В grub.cfg нет строки пункта по умолчанию в обычном виде"
    else:
        value = DEFAULT_RE.match(lines[header["default"]]).group(2)
        result["saved"] = value == SAVED
        if result["saved"]:
            # prev_saved_entry при загрузке возвращается на место saved_entry.
            value = env.get("prev_saved_entry") or env.get("saved_entry") or "0"
        result["default"] = resolve(value, nodes) or entries[0]["ref"]
        result["remembers"] = result["saved"] and bool(info.get("env_writable")) and any(
            line.strip() == "savedefault" for line in lines)
    if header["style"] is None or not header["timeouts"]:
        locked["timeout"] = "В grub.cfg нет строк ожидания в обычном виде"
    else:
        result["style"] = STYLE_RE.match(lines[header["style"]]).group(2)
        result["timeout"] = int(TIMEOUT_RE.match(lines[header["timeouts"][0]]).group(2))
        if result["style"] not in STYLES:
            locked["timeout"] = f"Неизвестный вид меню: {result['style']}"
    try:
        values = [defaults_get(defaults, key) or "" for key in CMDLINE_KEYS]
        if any(re.search(r"[\"'$`\\]", value) for value in values):
            raise ModelError("В параметрах ядра есть кавычки или подстановки: правьте их в системе")
        # Один параметр бывает в обеих переменных (quiet в МОС): в списке он один, правится в обеих.
        result["params"] = list(dict.fromkeys(p for value in values for p in value.split()))
    except ModelError as error:
        locked["params"] = str(error)
    if NEXT not in text:
        locked["next"] = "Настройки GRUB не читают next_entry"
    elif not info.get("env_writable"):
        locked["next"] = info.get("env_reason") or "GRUB не сбросит отметку: пункт загружался бы каждый раз"
    result["next"] = resolve(env["next_entry"], nodes) if env.get("next_entry") else ""
    result["next_set"] = bool(env.get("next_entry"))
    return result


def desired(current: dict[str, Any]) -> dict[str, Any]:
    """Желаемое состояние редактора без изменений."""
    return dict(default=current["default"], style=current["style"], timeout=current["timeout"],
                params=list(current["params"]), next=current["next"], next_set=current.get("next_set", False))


def entry_name(entries: list[dict[str, Any]], ref: str) -> str:
    entry = next((e for e in entries if e["ref"] == ref), None)
    return " > ".join(entry["path"]) if entry else "нет"


def check_param(value: str) -> str:
    """Проверенный параметр ядра (без пробелов по краям)."""
    value = value.strip()
    if not PARAM_RE.match(value):
        raise ModelError("Параметр ядра - одно слово: латинские буквы, цифры и знаки _ . , : = / + @ % -")
    if value.partition("=")[0] in OWN_PARAMS:
        raise ModelError(f"{value.partition('=')[0]} подставляет сам генератор меню")
    return value


# --- План -----------------------------------------------------------------------------------------


def export_once(text: str) -> str:
    """grub.cfg, в котором отметка загрузки один раз (boot_once) видна и в подменю.

    Генератор её не экспортирует, а подменю получает только экспортированные переменные: savedefault пункта
    подменю отметки не видел и запоминал пункт навсегда. Незнакомый вид 00_header остаётся прежним."""
    if ONCE_EXPORT_RE.search(text):
        return text
    return ONCE_RE.sub(lambda m: f"{m.group(0)}{m.group(1)}export boot_once\n", text, count=1)


def keep_once(old: str | None, new: str) -> str:
    """Пересобранное меню с экспортом boot_once, если он был в прежнем: загрузка один раз может ещё ждать."""
    return export_once(new) if ONCE_EXPORT_RE.search(old or "") else new


def _edit_params(lines: list[str], entries: list[dict[str, Any]], added: list[str], removed: list[str]) -> None:
    """Параметры ядра в строках linux пунктов этой системы (10_linux). Пункты восстановления получают только
    GRUB_CMDLINE_LINUX, поэтому новые параметры в них не добавляются."""
    for entry in entries:
        if entry["section"] != LINUX_SECTION or entry["line"] is None:
            continue
        head, tail = LINUX_RE.match(lines[entry["line"]]).groups()
        args = [word for word in tail.split() if word not in removed]
        if "-recovery-" not in entry["id"]:
            args += [word for word in added if word not in args]
        lines[entry["line"]] = " ".join([head, *args])


def plan(info: dict[str, Any], want: dict[str, Any]) -> dict[str, Any]:
    """Новые тексты файлов для желаемого состояния: {ok, lines, warnings, errors, files}.

    Новый grub.cfg разбирается заново и сверяется с желаемым состоянием: правка, которая задела что-то ещё
    или не дошла до меню, на диск не попадает."""
    now = state(info)
    entries, header, locked = now["entries"], now["header"], now["locked"]
    text, env, defaults = (info["files"].get(key) for key in ("cfg", "env", "defaults"))
    lines = (text or "").split("\n")
    notes: list[str] = []
    warnings: list[str] = []
    errors: list[str] = []
    refs = {e["ref"]: e for e in entries}
    variables: dict[str, str | None] = {}
    export = False

    def allowed(key: str) -> bool:
        if key in locked:
            errors.append(locked[key])
        return key not in locked

    try:
        if want["default"] != now["default"] and allowed("default"):
            if want["default"] not in refs:
                raise ModelError("Выбранного пункта меню нет")
            notes.append("Пункт по умолчанию: " + entry_name(entries, want["default"]))
            if now["remembers"]:
                warnings.append("GRUB запоминает последний загруженный пункт: выбранный останется, пока при загрузке "
                                "не выберут другой")
            fixed = defaults_get(defaults, "GRUB_DEFAULT") != "saved"
            if now["saved"] or not fixed:
                variables.update(saved_entry=want["default"], prev_saved_entry=None)
            if not now["saved"]:
                match = DEFAULT_RE.match(lines[header["default"]])
                lines[header["default"]] = match.group(1) + want["default"] + match.group(3)
            if fixed:
                defaults = defaults_set(defaults, "GRUB_DEFAULT", want["default"])
        if (want["style"], want["timeout"]) != (now["style"], now["timeout"]) and allowed("timeout"):
            style, timeout = want["style"], want["timeout"]
            if style not in STYLES or not isinstance(timeout, int) or not -1 <= timeout <= TIMEOUT_MAX:
                raise ModelError(f"Время ожидания - от 0 до {TIMEOUT_MAX} секунд, -1 - ждать выбора")
            if style != "menu" and timeout < 0:
                raise ModelError("Без времени ожидания меню должно показываться")
            if style != now["style"]:
                notes.append("Меню при загрузке: " + STYLES[style])
                lines[header["style"]] = STYLE_RE.sub(lambda m: m.group(1) + style + m.group(3), lines[header["style"]])
            # Без явного вида меню устаревший GRUB_HIDDEN_TIMEOUT при пересборке заменил бы и вид, и время.
            if style != now["style"] or defaults_get(defaults, "GRUB_HIDDEN_TIMEOUT") not in (None, "", "0"):
                defaults = defaults_set(defaults, "GRUB_TIMEOUT_STYLE", style)
            if timeout != now["timeout"]:
                notes.append("Время ожидания: " + ("до выбора пункта" if timeout < 0 else f"{timeout} с"))
                for number in header["timeouts"] + header["sleeps"]:
                    match = TIMEOUT_RE.match(lines[number]) or SLEEP_RE.match(lines[number])
                    if int(match.group(2)) == now["timeout"]:
                        lines[number] = f"{match.group(1)}{timeout}{match.group(3)}"
                defaults = defaults_set(defaults, "GRUB_TIMEOUT", str(timeout))
            if timeout == 0:
                warnings.append("Меню не появится: выбрать другой пункт при загрузке будет нельзя")
        if want["params"] != now["params"] and allowed("params"):
            added = [check_param(p) for p in want["params"] if p not in now["params"]]
            removed = [p for p in now["params"] if p not in want["params"]]
            if removed:
                notes.append("Убрать параметры ядра: " + " ".join(removed))
            if added:
                notes.append("Добавить параметры ядра: " + " ".join(added))
            _edit_params(lines, entries, added, removed)
            for key in CMDLINE_KEYS:
                old = (defaults_get(defaults, key) or "").split()
                new = [p for p in old if p not in removed]
                if key == CMDLINE_KEYS[1]:
                    new += [p for p in added if p not in new]
                if new != old:
                    defaults = defaults_set(defaults, key, " ".join(new))
        if (want["next"], want["next_set"]) != (now["next"], now.get("next_set", False)):
            if not want["next"]:
                notes.append("Отменить загрузку один раз")
                variables["next_entry"] = None
            elif allowed("next"):
                if want["next"] not in refs:
                    raise ModelError("Выбранного пункта меню нет")
                notes.append("Загрузить один раз: " + entry_name(entries, want["next"]))
                variables["next_entry"] = want["next"]
                export = now["remembers"] and len(refs[want["next"]]["path"]) > 1
        if variables:
            env = env_set(env, variables)
    except ModelError as error:
        errors.append(str(error))

    files: dict[str, str] = {}
    if not errors:
        cfg = text and "\n".join(lines)
        if export:
            cfg = export_once(cfg)
            if not ONCE_EXPORT_RE.search(cfg):
                warnings.append("GRUB запоминает последний загруженный пункт: загруженный один раз останется пунктом "
                                "по умолчанию")
        new = dict(cfg=cfg, env=env, defaults=defaults)
        files = {key: value for key, value in new.items() if value != info["files"].get(key)}
        errors += _recheck(info, now, want, files)
    if errors:
        files = {}
    return dict(ok=not errors, lines=notes, warnings=warnings, errors=errors, files=files)


def _recheck(info: dict[str, Any], now: dict[str, Any], want: dict[str, Any], files: dict[str, str]) -> list[str]:
    """Разобрать новые тексты и сверить с желаемым состоянием: всё остальное должно остаться прежним."""
    after = state(dict(info, files=dict(info["files"], **files)))
    problems = []
    for key, name in (("default", "пункт по умолчанию"), ("style", "вид меню"), ("timeout", "время ожидания"),
                      ("next", "загрузка один раз"), ("next_set", "загрузка один раз")):
        if after.get(key, False) != want[key] and name not in problems:
            problems.append(name)
    if Counter(after["params"]) != Counter(want["params"]):
        problems.append("параметры ядра")
    changed = {p for p in now["params"] + want["params"] if (p in now["params"]) != (p in want["params"])}

    def shape(entries: list[dict[str, Any]]) -> list[Any]:
        return [(e["ref"], e["path"], e["kernel"], e["initrd"], [a for a in e["args"] if a not in changed])
                for e in entries]

    if shape(after["entries"]) != shape(now["entries"]):
        problems.append("пункты меню")
    return ["Правка не сошлась с настройками GRUB (%s): файлы не изменены" % ", ".join(problems)] if problems else []


# --- Новое меню целиком (пересборка, возврат копии) -------------------------------------------------


def verify(info: dict[str, Any], files: dict[str, str | None]) -> dict[str, list[str]]:
    """Пункты нового меню, с которыми система не загрузится: errors - записывать нельзя (нет ядер или не загрузится
    пункт по умолчанию), warnings - остальные, например ядро, у которого не собран initrd."""
    text = files.get("cfg") or ""
    entries = flatten(parse_menu(text))
    own = [e for e in entries if e["section"] == LINUX_SECTION and e["kernel"]]
    if not own:
        return dict(errors=["В новом меню нет ни одного ядра этой системы"], warnings=[])
    before = {(e["kernel"], a) for e in flatten(parse_menu(info["files"].get("cfg") or "")) for a in e["args"]}
    boot, uuid = set(info.get("boot") or []), str(info["root"]["uuid"]).lower()
    subvol = str(info["root"].get("subvol") or "")
    chosen = state(dict(info, files=dict(info["files"], **files)))["default"] or entries[0]["ref"]
    result: dict[str, list[str]] = dict(errors=[], warnings=[])
    for entry in own:
        name = " > ".join(entry["path"])
        errors = result["errors" if entry["ref"] == chosen else "warnings"]
        lost = [posixpath.basename(p) for p in [entry["kernel"], *entry["initrd"]] if posixpath.basename(p) not in boot]
        if lost:
            errors.append(f"{name}: в /boot нет {', '.join(lost)}")
        root = next((a for a in entry["args"] if a.startswith("root=")), "")
        # Имя устройства (root=/dev/...) в Recovery может отличаться от имени в системе.
        if root.lower() != "root=uuid=" + uuid and (entry["kernel"], root) not in before:
            errors.append(f"{name}: корень {root[5:] or 'не задан'}, а у системы UUID={uuid}")
        flags = next((a for a in entry["args"] if a.startswith("rootflags=")), "")
        if subvol and "subvol=" + subvol not in flags[10:].split(",") and (entry["kernel"], flags) not in before:
            errors.append(f"{name}: не указан подтом корня {subvol}")
    return result


def compare(info: dict[str, Any], files: dict[str, str | None]) -> dict[str, list[str]]:
    """Чем меню с новыми файлами отличается от нынешнего: {lines, warnings}."""
    old, new = state(info), state(dict(info, files=dict(info["files"], **files)))

    def key(entry: dict[str, Any]) -> Any:
        return entry["id"] or entry["path"]

    before, after = ({key(e): e for e in s["entries"]} for s in (old, new))
    lines = ["Новый пункт: " + " > ".join(e["path"]) for k, e in after.items() if k not in before]
    warnings = ["Исчезнет пункт: " + " > ".join(e["path"]) for k, e in before.items() if k not in after]
    # Одинаковая разница у всех ядер - одной строкой.
    changes: dict[tuple[str, str], list[str]] = {}
    for k in [k for k in before if k in after]:
        was, now = Counter(before[k]["args"]), Counter(after[k]["args"])
        if was != now:
            diff = " ".join((was - now).elements()), " ".join((now - was).elements())
            changes.setdefault(diff, []).append(" > ".join(after[k]["path"]))
        if before[k]["kernel"] != after[k]["kernel"]:
            lines.append(f"{' > '.join(after[k]['path'])}: ядро {posixpath.basename(after[k]['kernel'])}")
        if before[k]["path"][-1] != after[k]["path"][-1]:
            lines.append(f"Название: {before[k]['path'][-1]} -> {after[k]['path'][-1]}")
    for (lost, extra), names in changes.items():
        where = names[0] if len(names) == 1 else f"пунктов: {len(names)}"
        if lost:
            warnings.append(f"Исчезнут параметры ядра ({where}): {lost}")
        if extra:
            lines.append(f"Новые параметры ядра ({where}): {extra}")
    for name, title in (("timeout", "Время ожидания"), ("style", "Вид меню")):
        if old[name] != new[name] and new[name] is not None:
            lines.append(f"{title}: {STYLES.get(new[name], new[name])}")
    chosen = [next((key(e) for e in s["entries"] if e["ref"] == s["default"]), None) for s in (old, new)]
    if chosen[0] is not None and chosen[0] != chosen[1]:
        warnings.append("Пункт по умолчанию станет другим: " + entry_name(new["entries"], new["default"]))
    if (old["next"], old.get("next_set")) != (new["next"], new.get("next_set")):
        warnings.append("Загрузка один раз: " + entry_name(new["entries"], new["next"]))
    if "defaults" in files and files["defaults"] != info["files"].get("defaults"):
        lines.append("Изменится /etc/default/grub")
    return dict(lines=lines, warnings=warnings)
