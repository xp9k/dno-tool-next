"""Лексическая подсветка редакторов кода.

Разбор - лексерами pygments, без Qt: клиент присылает текст и язык, получает для каждой строки
отрезки ``[начало, длина, роль]`` в единицах UTF-16 (индексы QString) и раскрашивает сам.
Bash клиент подсвечивает своим лексером (shellhighlight.cpp).
"""

from __future__ import annotations

import re
from collections.abc import Iterator
from itertools import groupby

from pygments.lexer import DelegatingLexer, RegexLexer, bygroups, include
from pygments.lexers.css import CssLexer
from pygments.lexers.data import JsonLexer, YamlLexer
from pygments.lexers.html import HtmlLexer
from pygments.lexers.jsx import JsxLexer
from pygments.lexers.php import PhpLexer
from pygments.lexers.python import PythonLexer
from pygments.lexers.sql import SqlLexer
from pygments.token import Comment, Keyword, Literal, Name, Number, Operator, String, Text

LineSpans = list[list[tuple[int, int, str]]]

# Предел текста одного запроса: больше, чем у окна импорта Ansible (1 000 000 символов).
MAX_TEXT_CHARS = 4_000_000


class _SettingsLexer(RegexLexer):
    """Значения INI и dotenv с независимыми состояниями кавычек."""

    tokens = {
        'root': [
            (r'\s+', Text), (r'[;#][^\n]*', Comment.Single),
            (r'\[[^\]\n]+\]', Keyword),
            (r'(export)([ \t]+)', bygroups(Keyword, Text)),
            (r'([\w.-]+)([ \t]*)([=:])', bygroups(Name.Attribute, Text, Operator), 'value'),
            (r'[^\n]+', Text),
        ],
        'value': [
            (r'\n', Text, '#pop'),
            (r'[ \t]+[;#][^\n]*', Comment.Single),
            (r'"', String.Double, 'double'), (r"'", String.Single, 'single'),
            include('variable'),
            (r'[^\n\s\x22\x27$]+|[ \t]+|\$', String),
        ],
        'double': [
            (r'\\[^\n]', String.Escape), (r'"', String.Double, '#pop'),
            include('variable'), (r'[^\x22\\$]+|.', String.Double),
        ],
        'single': [(r"'", String.Single, '#pop'), (r"[^']+", String.Single)],
        'variable': [(r'\$(?:\{[^}\n]*\}|[A-Za-z_]\w*)', Name.Variable)],
    }


class _EnvLexer(_SettingsLexer):
    """В dotenv точка с запятой остаётся частью значения."""

    tokens = {
        **_SettingsLexer.tokens,
        'root': [
            (r'\s+', Text), (r'#[^\n]*', Comment.Single),
            (r'(export)([ \t]+)', bygroups(Keyword, Text)),
            (r'([\w.-]+)([ \t]*)(=)', bygroups(Name.Attribute, Text, Operator), 'value'),
            (r'[^\n]+', Text),
        ],
        'value': [
            (r'\n', Text, '#pop'), (r'[ \t]+#[^\n]*', Comment.Single),
            (r'"', String.Double, 'double'), (r"'", String.Single, 'single'),
            include('variable'), (r'[^\n\s\x22\x27$]+|[ \t]+|\$', String),
        ],
    }


class _PhpLexer(DelegatingLexer):
    """PHP-фрагменты и документы с HTML между PHP-блоками."""

    def __init__(self, **options: object) -> None:
        super().__init__(HtmlLexer, PhpLexer, **options)

    def get_tokens_unprocessed(self, text: str) -> Iterator[tuple[int, object, str]]:
        self.language_lexer.startinline = not re.search(r'<\?', text)
        yield from super().get_tokens_unprocessed(text)


def _utf16_len(text: str) -> int:
    return len(text.encode('utf-16-le')) // 2


class _TokenScanner:
    """Лексический разбор текста в отрезки строк."""

    def __init__(self, lexer_class: type, options: dict) -> None:
        self._lexer = lexer_class(**options)

    def _role(self, token: object, value: str) -> str | None:
        if token in Comment:
            return 'comment'
        if token in Keyword:
            return 'keyword'
        if token in Name.Tag:
            return 'operator'
        if token in Name.Attribute or token in Name.Variable:
            return 'variable'
        if token in Name.Function or token in Name.Class or token in Name.Builtin:
            return 'command'
        if token in String:
            return 'string'
        if token in Number:
            return 'number'
        if token in Operator:
            return 'operator'
        return None

    def _tokens(self, text: str) -> Iterator[tuple[int, object, str]]:
        # Виртуальный перевод строки завершает однострочные комментарии PHP.
        for start, token, value in self._lexer.get_tokens_unprocessed(text + '\n'):
            if start < len(text):
                yield start, token, value[:len(text) - start]

    def scan(self, text: str, block_count: int) -> LineSpans:
        lines: LineSpans = [[] for _ in range(block_count)]
        line, column, position = 0, 0, 0
        for start, token, value in self._tokens(text):
            # Лексеры возвращают исходные позиции без нормализации пробелов.
            if start > position:
                gap = text[position:start].split('\n')
                line += len(gap) - 1
                column = (column if len(gap) == 1 else 0) + _utf16_len(gap[-1])
            role = self._role(token, value)
            parts = value.split('\n')
            for index, part in enumerate(parts):
                length = _utf16_len(part)
                if role and length and line < len(lines):
                    lines[line].append((column, length, role))
                column += length
                if index < len(parts) - 1:
                    line += 1
                    column = 0
            position = start + len(value)
        return lines


class _YamlScanner(_TokenScanner):
    _ansible_keywords = frozenset(
        'hosts tasks name become become_user become_method when loop with_items with_dict '
        'with_list register notify tags vars args handlers pre_tasks post_tasks block rescue '
        'always delegate_to run_once ignore_errors changed_when failed_when environment'.split()
    )
    _jinja = re.compile(r'\{\{.*?\}\}|\{%.*?%\}|\{#.*?#\}', re.DOTALL)

    def _role(self, token: object, value: str) -> str | None:
        if token in Name.Tag:
            return 'keyword' if value in self._ansible_keywords else 'command'
        if token in String.Interpol:
            return 'variable'
        if token in Name.Constant or (token in Name.Variable and value.isspace()):
            return 'string'
        if token in Literal.Scalar.Plain:
            if value.lower() in ('true', 'false', 'yes', 'no', 'on', 'off', 'null', '~'):
                return 'keyword'
            if re.fullmatch(r'[-+]?(?:0[xX][\da-fA-F_]+|\d[\d_]*(?:\.\d*)?(?:[eE][-+]?\d+)?)', value):
                return 'number'
            return 'string'
        return super()._role(token, value)

    def _tokens(self, text: str) -> Iterator[tuple[int, object, str]]:
        # Jinja может пересекать несколько токенов YAML, в том числе кавычки.
        tokens = list(super()._tokens(text))
        template_parts, position = [], 0
        for start, token, value in tokens:
            if token in Comment:
                template_parts.extend((text[position:start], ' ' * len(value)))
                position = start + len(value)
        template_parts.append(text[position:])
        templates = iter(self._jinja.finditer(''.join(template_parts)))
        template = next(templates, None)
        # Обычный скаляр «true 123» является одной строкой, а не bool и числом.
        merged = []
        for plain, group in groupby(tokens, lambda item: item[1] in Literal.Scalar.Plain):
            if plain:
                items = list(group)
                merged.append((items[0][0], Literal.Scalar.Plain, ''.join(item[2] for item in items)))
            else:
                merged.extend(group)
        for start, token, value in merged:
            end = start + len(value)
            position = start
            while template and template.end() <= start:
                template = next(templates, None)
            while template and template.start() < end:
                left, right = max(position, template.start()), min(end, template.end())
                if left > position:
                    yield position, token, text[position:left]
                yield left, (token if token in Comment else String.Interpol), text[left:right]
                position = right
                if template.end() > end:
                    break
                template = next(templates, None)
            if position < end:
                yield position, token, text[position:end]


# Язык -> (лексер, сканер), имена как в меню языков редактора (без Bash).
LANGUAGES: dict[str, tuple[type, type]] = {
    'Python': (PythonLexer, _TokenScanner),
    'JSON': (JsonLexer, _TokenScanner),
    'YAML': (YamlLexer, _YamlScanner),
    'PHP': (_PhpLexer, _TokenScanner),
    'HTML': (HtmlLexer, _TokenScanner),
    'CSS': (CssLexer, _TokenScanner),
    'JavaScript': (JsxLexer, _TokenScanner),
    'SQL': (SqlLexer, _TokenScanner),
    'INI': (_SettingsLexer, _TokenScanner),
    'Conf': (_SettingsLexer, _TokenScanner),
    'Env': (_EnvLexer, _TokenScanner),
}


def highlight_lines(language: str, text: str) -> LineSpans:
    """Отрезки подсветки по строкам документа (число строк как blockCount QTextDocument)."""
    lexer_class, scanner_class = LANGUAGES[language]
    return scanner_class(lexer_class, {}).scan(text, text.count('\n') + 1)
