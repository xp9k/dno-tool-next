# Сторонние компоненты

Эти компоненты входят в исходный код или в готовые сборки DNO Tool и распространяются на условиях своих лицензий. Лицензия DNO Tool (файл LICENSE) на них не распространяется и не ограничивает прав, которые дают их лицензии.

## Клиент

| Компонент | Лицензия | Где |
|---|---|---|
| Qt 6 (Core, Gui, Widgets, Network, WebSockets, Svg, Multimedia, Quick, QuickWidgets) | LGPL-3.0 | библиотеки рядом с программой (Windows) или из репозиториев системы (МОС) |
| Плагин FFmpeg Qt Multimedia и библиотеки FFmpeg | LGPL-2.1+ | сборка Windows |
| Рантайм MinGW-w64 (libstdc++, libgcc, winpthreads) | GPL-3.0 с GCC Runtime Library Exception, MIT/BSD | сборка Windows |
| Перевод Qt `qtbase_ru.qm` | LGPL-3.0 | `client/assets/translations` |
| Музыка «Vibes from past», автор flz | условия автора | `client/assets/music/about.xm` |

## Ядро

| Компонент | Лицензия |
|---|---|
| Python | PSF License |
| FastAPI | MIT |
| Uvicorn | BSD-3-Clause |
| Pydantic | MIT |
| websockets | BSD-3-Clause |
| cryptography | Apache-2.0 или BSD-3-Clause |
| Paramiko | LGPL-2.1 |
| psutil | BSD-3-Clause |
| certifi | MPL-2.0 |
| PyYAML | MIT |
| Pygments | BSD-2-Clause |
| Pillow | MIT-CMU |
| Requests | Apache-2.0 |
| icmplib | LGPL-3.0 |
| PyAV | BSD-3-Clause |
| FFmpeg (внутри колеса PyAV) | LGPL-2.1+ (состав зависит от сборки колеса) |
| ldap3 | LGPL-3.0 |
| Загрузчик PyInstaller | GPL-2.0 с исключением для собранных программ |

## Веб-интерфейс

| Компонент | Лицензия | Где |
|---|---|---|
| noVNC (изменённая сборка) | MPL-2.0 | `core/web/static/lib/novnc.bundle.min.js` |
| xterm.js и addon-fit | MIT | `core/web/static/lib` |

## Устанавливается на хосты

| Компонент | Лицензия | Где |
|---|---|---|
| kmsvnc (форк), libvncserver | GPL-3.0, GPL-2.0+ | `core/setup/assets/kmsvnc-*.rpm` |

Исходный код kmsvnc и патч libvncserver предоставляются по запросу через https://github.com/xp9k.
