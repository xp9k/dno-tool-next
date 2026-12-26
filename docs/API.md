# API ядра, версия 1

Префикс всех маршрутов: `/api/v1`. Модели запросов и ответов: `protocol/models.py`. Описание меняется вместе с кодом.

## Общее

- Каталог данных: пользовательский `~/.dno-tool` (`DNO_HOME`) или системный (`DNO_SYSTEM_HOME`; установленная сборка Windows - `%ProgramData%\dno-tool`, Linux и запуск из исходников - `<папка программы>/data`; у переносной сборки Windows и пользовательский, и системный каталог - `<папка программы>/data`), см. «Хранилище». Адрес и порт - из `<каталог данных>/core/core.json` (`host`, `port`).
- Авторизация: `Authorization: Bearer <токен>`, токен - содержимое `core/core.token`. Без токена доступен только `GET /health`.
- Клиент передаёт `X-Client-Id` (свой идентификатор) в каждом запросе и при открытии потока событий: по нему ядро ведёт подписки клиента.
- Клиент передаёт `X-Client-Uid` (uid пользователя, у которого запущен клиент; при запуске от root через pkexec или sudo - пользователь сеанса) в каждом запросе и при открытии потока событий. Ядро от root (системные данные, служба) создаёт файлы клиента (локальная панель обмена файлами, скачанное, записи камер и хоста, отчёты, экспорт ключей, задания, «Загрузки» обновления) от имени этого пользователя с его группами; uid проверяется по passwd (gid и домашний каталог берутся оттуда), uid 0 и неизвестный uid не применяются. Ядро с хранилищем пользователя, запущенное от root, само сбрасывает привилегии до пользователя сеанса при старте.
- В потоке событий клиент передаёт и `X-Client-Pid` (PID своего процесса): ядро, запущенное программой (`--owner-pid`), работает, пока жив хотя бы один такой процесс.
- Ошибка: HTTP-код и тело `{"error": {"code": "...", "message": "..."}}`. У `conflict` дополнительно `revision` (текущая ревизия).

| code | HTTP | Когда |
|---|---|---|
| `unauthorized` | 401 | нет токена или он неверный |
| `not_found` | 404 | хоста, папки или маршрута нет |
| `conflict` | 409 | `expected_revision` не совпал с текущей ревизией |
| `busy` | 409 | операция уже идёт: задание, хост занят снимками, клонированием или режимом обслуживания |
| `stale` | 409 | анализ разметки или план клонирования устарел; в `hosts` - хосты, которые нужно проанализировать заново |
| `data_locked` | 409 | каталог данных пользователя открыт другим ядром |
| `limit` | 429 | открыто предельное число runtime пользователей службы (`core.max_tenants`) |
| `invalid` | 422 | неверные данные (текст причины в `message`) |
| `need_name` | 422 | импорт ключа: тип не определён по имени файла; в `default` - предлагаемое имя, повторить запрос с `name` |
| `forbidden` | 403 | действие запрещено (служба: `POST /system/shutdown`; токен без прав машины: запись параметров машины, маршрутов `/web`, `/nodes`, `/daemon` и других из `core/api/policy.py`) |
| `storage` | 500 | данные не записаны в базу, ничего не изменилось |
| `secret` | 500 | секрет не раскрывается (повреждён или зашифрован другим ключом) |
| `service` | 500 | сбой команды управления службой ОС |
| `internal` | 500 | прочие ошибки |

- `expected_revision` необязателен. Его стоит передавать для операций над деревом целиком (`PUT /hosts/tree`); операции над одним хостом по `iid` безопасны и без него.
- Неизвестные поля в теле запроса - 422, в том числе поля хоста и задачи вне схемы хранения («Поле X не поддерживается»).

## Служба и данные пользователя (брокер)

Служба (`dno-core --service`, системные данные) обслуживает и пользователей без прав администратора: по запросу брокера она открывает для пользователя отдельный runtime на его каталог данных (`~/.dno-tool`) и выдаёт токен. Один процесс, один порт API: запрос уходит в runtime по токену. Токен администратора (файл `core/core.token` системного каталога) даёт системный runtime как раньше.

Правила, которые действуют для токена пользователя (`machine_rights: false`):
- Данные (хосты, задачи, учётные данные, камеры, ключи SSH, списки окон), секреты и `config.conf` - свои, ключ секретов - свой (`core/secret.key` каталога пользователя). Файлы создаются от имени пользователя, `X-Client-Uid` игнорируется (личность задаёт ОС, а не заголовок).
- Параметры машины читаются из системного `config.conf` и меняются только администратором: `network.thread_count`, `network.scanner_thread_count`, `network.topology_threads`, `network.topology_trace_threads`, разделы `execution`, `web`, `nodes`, `core`, `log`, `tls` целиком, `thumbnails.thread_count`, `thumbnails.resources`, `thumbnails.vnc`, `thumbnails.veyon` (остальные ключи `thumbnails` - выбор пользователя), `camera.ping_workers`, `camera.max_simultaneous`, а также любой раздел, которого нет в таблице (`veyon` и др.). Раздел `vnc` (общие порт и пароль VNC) принадлежит пользователю. Список и правила - `core/storage/machine.py`. Запись машинного параметра отвечает 403 `forbidden`; значение, равное действующему (клиент вернул то, что получил), отбрасывается молча, поэтому разделы целиком (`PUT /cameras/settings`) не ломаются.
- Веб, ноды и служба принадлежат системному runtime. 403 на: запись `/web*`, `/nodes*` (кроме `PUT /nodes/visibility`), `/agents*`, `/tls-key*`, `/daemon*` (маршрутов записи сейчас нет), `PUT /storage/mode`, `POST /system/shutdown`, `POST /veyon/admin`, `POST /veyon/diagnostics`, `POST /monitor/veyon-restart`, а также на чтение `GET /nodes/access-key`, `GET /agents/enroll-key`, `GET /agents/script`, `GET /agents/package`. `PUT /thumbnails/settings` смешанный: 403 только на машинные ключи. Чтение `GET /web`, `GET /nodes` показывает состояние службы без секретов; `GET /nodes/hosts` пуст (хосты нод в пользовательских данных не показываются). Правило по префиксу (`core/api/policy.py`): новый маршрут записи в `/web`, `/nodes`, `/daemon` защищён сразу.
- `GET /storage`: `can_use_system` `false`.
- `GET /monitor` показывает пулы только этого runtime.
- Runtime выгружается через `core.tenant_idle_seconds` (по умолчанию 60 с) без клиентов и без работы (запись камер, задание); новое обращение к брокеру открывает его заново с новым токеном. Каталог данных, который держит другое ядро (программа без службы), даёт `data_locked`.
- Параметры службы (раздел `[core]` системного `config.conf`, правятся вручную): `broker_enabled` (по умолчанию да), `max_tenants` (16), `tenant_idle_seconds` (60).

Брокер: Linux - unix-сокет `/run/dno-tool/broker.sock` (`RuntimeDirectory=dno-tool`, права 0666, клиент опознаётся по `SO_PEERCRED`; служебные учётные записи и `uid` ниже `UID_MIN` не обслуживаются; root (программа администратора через pkexec или sudo) может передать поле `uid` запроса и получает токен администратора runtime этого пользователя, `machine_rights: true`), Windows - именованный канал `\\.\pipe\dno-core-broker` (`PIPE_REJECT_REMOTE_CLIENTS`, клиент опознаётся имперсонацией, служебные и гостевые SID отклоняются; клиент открывает канал с `SECURITY_IMPERSONATION`). `DNO_BROKER_ENDPOINT` переопределяет точку входа (тесты), `DNO_BROKER=0` отключает брокер.

Протокол 1: одна строка JSON (UTF-8, до 4 КиБ) на запрос и на ответ, одно соединение - один запрос. О личности клиента поля запроса ничего не значат, кроме `uid` от root (Linux).

| Запрос | Ответ |
|---|---|
| `{"v": 1, "op": "connect", "uid"?}` | `{"v": 1, "ok": true, "state": "starting", "retry_ms": 250}`: runtime открывается, повторить запрос. `state: "ready"`: `user`, `storage`, `base` (каталог данных), `endpoint` (`host`, `port` API службы), `token`, `instance_id`, `api_version`, `service_version`, `runtime` (`mode`, `storage`, `user`, `machine_rights`). Запрос идемпотентен. |
| `{"v": 1, "op": "status"}` | то же без открытия runtime; `state: "none"`, если его нет |
| `{"v": 1, "op": "release"}` | `{"v": 1, "ok": true}`: runtime выгрузится по простою |

Ошибка: `{"v": 1, "ok": false, "error": {"code": "...", "message": "..."}}`. Коды: `bad_request`, `unsupported_version` (в `supported` - версии службы), `not_allowed`, `rate_limited`, `limit` (открыто `max_tenants` runtime), `data_locked`, `failed`. Клиент, получивший отказ или не нашедший брокер, работает со своим ядром (portable).

Токен пользователя - Bearer-токен тех же маршрутов API и потока событий (`/events`); у каждого runtime свой `instance_id`, номера событий и буфер досылки.

## Система

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /health` (без токена) | | `Health`: `status`, `api_version`, `version`, `instance_id`, `mode` (`service` - служба, `owned` - ядро программы на время её работы, `standalone` - запущено вручную), `storage` (`user`, `system`), `machine_rights` (можно ли этому клиенту менять параметры машины, веб, ноды и службу; у пользователя службы `false`). С токеном пользователя службы отвечает его runtime |
| `GET /system/info` | | `SystemInfo`: версия, `pid`, `data_dir`, `started_at`, `capabilities`, `clients`, `principal` (`admin` или `user`) |
| `POST /system/shutdown` | | 202 `{"accepted": true}`, затем ядро завершается |

## Дерево хостов

Узел дерева: папка `{"kind": "folder", "name": str, "children": [...]}` или хост `{"kind": "host", "host": {...}}`. Хост: обязательные `iid` (назначает ядро), `name`, `host`; необязательные `port` (SSH, 1..65535), `credential_iid` (учётные данные области `hosts`; нет записи - 422 «Учётные данные не найдены», нет поля - учётные данные по умолчанию), `mac_address` (`XX:XX:XX:XX:XX:XX` или через `-`), `vnc_port` (1..65535), `thumbnail_backend` (`veyon`, `vnc`), `use_sudo` (bool), `locale` (строка). Других полей нет (`HOST_FIELD_ORDER`, `protocol/hosts.py::validate_host`): неизвестное поле или неверный тип - 422, `null` равносилен отсутствию поля. Поля отдаются в порядке `HOST_FIELD_ORDER`. Путь папки - список имён от корня; имена в пределах родителя уникальны.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /hosts` | | `{"revision", "tree"}` |
| `GET /hosts/{iid}` | | `{"revision", "host"}` |
| `POST /hosts` | `{"folder": [путь], "host": {...}, "expected_revision"?}` | 201 `{"revision", "host"}` |
| `PATCH /hosts/{iid}` | `{"fields": {...}, "expected_revision"?}`; `null` удаляет необязательное поле | `{"revision", "host"}` |
| `POST /hosts/{iid}/move` | `{"folder": [путь], "expected_revision"?}` | `{"revision", "host"}` |
| `DELETE /hosts/{iid}?expected_revision=` | | `{"revision"}` |
| `PUT /hosts/tree` | `{"tree": [узлы], "expected_revision"?}` | `{"revision"}` |
| `POST /folders` | `{"path": [путь новой папки], "expected_revision"?}` | 201 `{"revision"}` |
| `PATCH /folders` | `{"path": [путь], "name": новое имя, "expected_revision"?}` | `{"revision"}` |
| `DELETE /folders?path=A&path=B&recursive=true&expected_revision=` | | `{"revision"}`; непустая папка без `recursive` - 422 |

## Статусы

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /status` | | `{"items": [{"iid", "online": true/false/null, "checked_at"}]}` |
| `POST /status/check` | `{"iids": [...] или null}` (null - все) | `{"scheduled": число}` |

`online: null` - статус ещё не известен (новый хост или сменился адрес).

| Метод и путь | Тело | Ответ |
|---|---|---|
| `PUT /subscriptions/host-info` | `{"enabled", "fields"?}`, заголовок `X-Client-Id` | `{"enabled"}`; нужны ли программе сведения о хостах при пинге, `fields` - её живые поля подсказки (их запрашивают у нод и показывает веб; без подписок - user, login_time, uptime, vnc); подписка снимается с потоком событий клиента, без потока - 409 |
| `PUT /subscriptions/status` | `{"iids": [...]}`, заголовок `X-Client-Id` | `{"count"}`; без открытого потока событий этого клиента - 409 |
| `PUT /subscriptions/thumbnails` | `{"iids": [...], "icon_width"}`, заголовок `X-Client-Id` | `{"count"}`; хосты списка и ширина плитки для миниатюр (кадр - ширина × `scale`, высота 16:9); пустой список - режим выключен; без потока событий - 409. Клиент отправляет подписки по очереди: ядро обрабатывает запросы в разных потоках |

Проверяются только хосты из подписок клиентов (отмеченные в дереве). Подписка снимается, когда поток событий клиента закрыт.

## Настройки и учётные данные

Параметры - разделы файла `config.conf` каталога данных (INI, `core/storage/configfile.py`): запись идёт чтением-изменением-записью, пишутся только изменённые разделы, чужие разделы и поля сохраняются.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /settings` | | разделы окна «Конфигурация»: `ssh` (`port`, `strict_host_checking`, `command_timeout`, `connect_timeout`, `locale`), `network` (`thread_count`, `ping_interval`, `ping_timeout`), `execution.thread_count`, `log` (`level` - уровень файла `logs/core.log`, `journal_level` - уровень stderr, у службы systemd это journald, по умолчанию `WARNING`; уровни `DEBUG`, `INFO`, `WARNING`, `ERROR`; `repeat_limit` 0..1000 - сколько записей с одним шаблоном выводится за минуту, 0 - без ограничения; раздел машинный, применяется сразу). Раздела `display` нет. Внешний вид и выбор пользователя (`tooltip_fields` - поля подсказки хоста, `query_info_on_ping`, `theme`, `icon_theme`, `kaomoji_enabled`, `expand`, подписи хостов `host_captions`, `host_caption_order`, `user_mode`, `group_order`, `tooltip_info_on_ping`) нужен только приложению: ядро его не хранит и не принимает (422), клиент держит его у пользователя в `config.conf`, раздел `[ui.settings]` |
| `PATCH /settings` | те же ключи, любая часть; неизвестный ключ или значение вне диапазона - 422 | новые настройки (как `GET`) |
| `GET /custom-toolbar` | | `{"panels": [{"iid", "name", "buttons": [{"iid", "name", "task_iid", "icon"}], "icon_size", "show_name"}]}` - свои панели (таблицы `toolbar_panels`, `toolbar_buttons`; `icon_size` 16..64) |
| `PUT /custom-toolbar` | `{"panels": [...]}` | то же; кнопка без `task_iid` или с задачей, которой нет в базе, - 422; событие `settings.changed` с `keys: ["custom_toolbar"]` (оно же - когда удаление задачи убрало её кнопки) |
| `GET /credentials?scope=hosts\|cameras` | | `{"scope", "default_iid", "items": [{"iid", "name", "login", "has_secret", "secret_length"}]}` (по умолчанию `scope=hosts`; неизвестная область - 422); секреты не отдаются |
| `PUT /credentials?scope=...` | `CredentialsUpdate`: `{"items"?: [{"iid"?, "name", "login", "secret"?}], "default_iid"?: str \| null}` | как `GET`; `items` заменяет набор области целиком (запись без `iid` - новая, повтор iid или iid другой области - 422), `default_iid` - запись по умолчанию (`""` - снять, нет такой записи - 422), отсутствующее поле не меняется |

Чтение: число верного типа вне диапазона отдаётся как есть (поле окна само ограничит показ), неверный тип - значение по умолчанию.

Учётные данные - записи таблицы `credentials` с областью (`hosts` - хосты, `cameras` - камеры) и запись по умолчанию области (`credential_defaults`). Секрет: `"********"` или его отсутствие - оставить прежний, пустая строка - очистить, иначе новый (в базе защищён `core.secrets`, назначение `credential.secret`). Удалённые записи очищают ссылки хостов и камер (`credential_iid` становится пустым, берутся учётные данные по умолчанию); если у хостов были ссылки - событие `hosts.changed` с `action: "credentials_removed"` и `iids` этих хостов. После записи - событие `credentials.changed {scope}`. Хост берёт логин и секрет так: своя запись, иначе запись по умолчанию области `hosts`, иначе без учётных данных.

## Файл списка хостов и comp-cab-setup

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /hosts-file` | | `{"data": [формат hosts.json], "text": "готовый файл, отступ 4"}` |
| `POST /hosts-file` | `{"content": "текст JSON", "expected_revision"?}` | `{"revision", "count", "warnings"}`; дерево заменяется целиком; поля хоста вне схемы и ссылки на несуществующие учётные данные отбрасываются, `warnings` - что отброшено |
| `GET /comp-cab/defaults` | | `{"files": [пути]}` - найденные файлы comp-cab-setup |
| `POST /comp-cab/import` | `{"content": "текст файла"}` | `{"revision", "added", "skipped": [имена без адреса], "count", "warnings"}`; добавляются только хосты с новыми адресами, папки - по кабинетам |

## SSH-ключи оператора и known_hosts

Источник ключей один и его знает ядро: у ядра пользовательских данных - каталог `~/.ssh` (для тестов `DNO_SSH_DIR`), у ядра системных данных - хранилище ядра (см. «Ключи SSH ядра и служба»). Маршруты работают с текущим источником одинаково. Закрытый ключ ядро отдаёт только в архиве экспорта по явному действию оператора; принимает - содержимым (`POST /ssh/keys/content`) или файлом на своей машине (`import`). Любое изменение набора публикует событие `core_keys.changed`.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /ssh/keys` | | `{"ssh_dir", "source": "files" \| "core_store", "core_store", "keys": [{"name", "type", "has_priv", "has_pub", "pair_match", "is_default", "fingerprint"}]}` |
| `POST /ssh/keys` | `{"key_type": "ed25519" \| "rsa" \| "ecdsa"}` | `{"name"}`; занятое имя - `имя.dno_N` |
| `DELETE /ssh/keys/{name}` | | `{"removed": число файлов}` |
| `POST /ssh/keys/import` | `{"path", "name"?}` | `{"name"}` или `need_name`; файл на машине ядра (у службы это root: клиент пользуется `content`) |
| `POST /ssh/keys/content` | `{"private", "name"?}` | `{"name", "fingerprint", "type"}`; без имени - по типу ключа (`id_ed25519`, занятое другим ключом - `имя.dno_N`, тот же ключ - прежнее имя); ключ с паролем и неверное имя - 422 |
| `POST /ssh/keys/{name}/export` | `{}` или `{"path": "файл .zip"}` | без пути `{"filename", "data": base64 ZIP}` (файл сохраняет клиент), с путём `{"path"}` (запись от имени пользователя) |
| `GET /ssh/keys/{name}/public` | | `{"public": строка, "fingerprint"}` - открытый ключ для хостов |
| `POST /ssh/keys/{name}/public` | | `{"path"}` - извлечённый `.pub` (только файлы) |
| `GET /ssh/known-hosts` | | `{"path", "entries": [{"host", "type", "key"}]}` |
| `PUT /ssh/known-hosts` | `{"entries": [...]}` | `{"count"}`; файл переписывается целиком |

## Задачи и задания (этап B)

Задачи хранятся в таблицах `task_folders`, `tasks`, `task_steps`, `task_params`, `task_ansible_links`; формат дерева в API и файле - формат commands.json. Поля задачи: `iid`, `name`, `commands` (шаги `{type: ssh|sftp|local, text, background?, desktop_session?}`), `description`, `timeout`, `session`, `params`, поля Ansible (`ansible_source`, `ansible_name`, `ansible_play`, `ansible_handler`, `ansible_notify`, `ansible_listen`); `desktop_session` задачи принимается и переходит в её SSH-шаги; других полей нет. Задачам без iid и дублям iid ядро выдаёт новый. Пока задачи в базе не прочитаны (`error`), запись поверх них отключена до замены импортом. Текст файла экспорта - `indent=4, sort_keys=True`.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /commands` | | `{"revision", "tasks": [...], "error": текст или null}` |
| `PUT /commands` | `{"tasks": [...], "expected_revision"?}` | `{"revision"}`; дерево проверяется целиком, поле задачи или шага вне схемы - 422 «Поле X не поддерживается (задача «...»[, шаг N])»; строка шага прежнего вида становится `{"type", "text"}`, `desktop_session` задачи переходит в её SSH-шаги; запись в таблицы задач сразу (редактор задач) |
| `GET /commands-file` | | `{"text", "count", "message"}`: готовый текст файла задач (`indent=4`, ключи по алфавиту) для «Экспортировать задачи…» |
| `POST /commands/save` | | `{"message"}`: «Сохранить задачи» записывает задачи из памяти в базу |
| `POST /commands/import-preview` | `CommandsImport` | `{"stats", "local_count", "conflicts"}`: превью импорта; с `existing` - для черновика редактора |
| `POST /commands/import` | `CommandsImport`: `content`, `mode` (`merge`/`replace`), `resolution`, `existing`, `source` | без `existing`: задачи ядра меняются в памяти (в базу - «Сохранить задачи» или редактор), `{"message", "stats", "warnings"}`; с `existing`: `{"tasks", "message", "stats", "warnings"}` - новое дерево черновика, ядро не меняется. Поля задачи и шага вне схемы отбрасываются, `warnings` (и строки `message` после первой) - что отброшено |
| `POST /commands/download` | | `{"success", "message", "data", "error"}`: набор задач с сервера (GitHub, репозиторий задач) |
| `POST /commands/ansible-parse` | `{"text", "base_dir"?, "options"?: AnsibleOptions}` | `{"tasks", "warnings", "info", "skipped", "errors", "stats", "options"}`; сбой разбора - строка в `errors`, а не отказ. `base_dir` - каталог локальных файлов (copy src и т. п.) на машине клиента |
| `POST /text/highlight` | `{"language", "text"}` | `{"language", "lines": [[[начало, длина, роль], ...], ...]}`: отрезки подсветки по строкам в единицах UTF-16; языки Python, JSON, YAML, PHP, HTML, CSS, JavaScript, SQL, INI, Conf, Env (Bash клиент размечает сам); неизвестный язык - 422 |
| `POST /jobs` | `{"task": {...}, "hosts": [iid], "params"?: {"param1": "..."}, "job_id"?}` | `201 {"job_id"}`; задача целиком (из списка, своя команда, панель); `job_id` задаёт клиент, события могут прийти раньше ответа. Неверная задача - 422, уже идёт задание - 409 `busy` |
| `GET /jobs/current` | | `{"job": null}` или `{"job": {"job_id", "name", "running", "cancelled", "started_at", "hosts": [{"iid", "state", "success", "output", "truncated", "started_at", "finished_at"}]}}` |
| `POST /jobs/{job_id}/cancel` | | `{"cancelled": bool}` |
| `POST /jobs/{job_id}/input` | `{"iid", "text"}` | `{"sent": bool}`; перевод строки добавляет ядро |
| `GET /jobs/{job_id}/output/{iid}` | | `{"output"}` - полный итог хоста (до 16 Ми символов) |

Одновременно выполняется одно задание. Пул - ровно `execution.thread_count` потоков. Состояния хоста: `pending`, `executing`, `input_wait`, `done`.

## Миниатюры и VNC (этап C)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /thumbnails/settings` | | `{"settings", "backends": {"vnc", "veyon"}, "hosts": {"vnc", "veyon"}, "available", "veyon_transport"}`: раздел `thumbnails` со значениями по умолчанию (группы `resources` и лимиты подключений источников `vnc`, `veyon`), готовность источников, число хостов по источнику (свой источник хоста или источник по умолчанию), способ связи Veyon (`native`, `webapi`, `cli`: при `native` на миниатюры Veyon действуют лимиты группы `veyon`, иначе лимит WebAPI Veyon) |
| `PUT /thumbnails/settings` | `{"changes": {...}}` | то же; частичное изменение, группы тоже частично, связи (ширина и макс. сторона, сеансы каждого источника и записи реестра, ожидания) проверяются на полном снимке; неверное - 422; событие `settings.changed` с `thumbnails` |
| `GET /vnc/settings` | | `{"vnc_port", "vnc_password", "vnc_password_login", "kmsvnc_version"}`: общие порт и пароль VNC (раздел `vnc` в `config.conf`: ключи `port`, `password`, `password_login`; `vnc_password_login` - вход по паролю у kmsvnc для других программ VNC, по умолчанию true, false - мастер ставит kmsvnc с `--tls-only`; пароль защищён `core.secrets`, назначение `vnc.password`, здесь - открытый). Пароль отдаётся своему клиенту на этой машине: окно «Настройки VNC» показывает его кнопкой «Показать» |
| `PUT /vnc/settings` | `{"vnc_port"?, "vnc_password"?, "vnc_password_login"?}` | то же; отсутствующее поле не меняется, пустой пароль - без пароля. Какой сервер VNC стоит на хосте, ядро не хранит: его определяют на самом хосте диагностика и `/hosts/{iid}/vnc/*` |
| `GET /hosts/{iid}/vnc` | | `{"iid", "name", "host", "port", "password", "tunnel": true, "source": "screen"}`: подключение окна VNC (порт хоста `vnc_port`, иначе общий; общий пароль - для сервера без TLS); окно подключается туннелем `WS /hosts/{iid}/vnc/tunnel`; хост ручного сеанса Recovery тоже; нет хоста - 404. Хост ноды (`<iid>@<нода>`): значения ноды (адрес и порт с её стороны, её пароль) и `"tunnel": true`, `"node"` (имя записи ноды); окно подключается через `WS /hosts/{iid}/vnc/tunnel`; нода не подключена или хоста нет - 404, нода не ответила - 422. `?source=veyon` - экран через Veyon Server своего хоста: `{"iid", "name", "host", "port": veyon.server_port, "password": "", "tunnel": true, "source": "veyon"}`, окно подключается через туннель с тем же параметром; другой источник - 422 |
| `WS /hosts/{iid}/vnc/tunnel` | заголовок `Authorization: Bearer` | свой хост (без `source` или `?source=screen`): экран на порту VNC хоста (kmsvnc системы, консоль DNO Recovery или установщик ISO, что сейчас на хосте): ядро подключается по TLS 1.3 с ключом ядра (экран без пароля, тип безопасности None), сервер без TLS - заново без TLS (пароль вводит окно; хост в сеансе Recovery - только TLS), отдаёт окну прочитанное приветствие RFB, дальше поток как есть; что на хосте, окно узнаёт по имени экрана (`DNO Recovery`, `DNO Install`, иначе система); отказ - 4404 (хоста нет), 4503 (с причиной и `адрес:порт`). Хост ноды: поток RFB двоичными сообщениями как есть, через сервер ноды (`/api/node/vnc/{iid}/tunnel`) до сервера VNC хоста; протокол VNC ведёт окно. Отказ до начала потока - закрытие с кодом и причиной для человека: 4001 (нет токена ядра), 4404 (не хост ноды, хоста или ноды нет), 4401/4403 (нода не приняла сессию, копия заблокирована), 4503 (нода недоступна, порт VNC закрыт, сервер не ответил); сервер VNC закрыл соединение - 1000. `?source=veyon` (свой хост): ядро выполняет рукопожатие Veyon (ключ `veyon.key_name`, имя пользователя программы по `X-Client-Uid` - для правил доступа и окна подтверждения), отдаёт окну вход RFB 3.8 без пароля и ServerInit сервера, дальше поток как есть; поток окна идёт через фильтр прокси Veyon (буфер обмена и другие сообщения, которые прокси не принимает, отбрасываются), сообщения сервера 41 окно пропускает само. Отказ: 4403 (ключ не принят, доступ запрещён на хосте, с причиной), 4503 (нет связи с Veyon Server), 4404 (хоста нет) |
| `POST /hosts/{iid}/vnc/screens` | `{"width", "height"}` (1..65535) | `{"screens": [[x, y, w, h], ...]}`: мониторы хоста по SSH от пользователя сеанса (`xrandr --listmonitors`, затем `kscreen-doctor -j`); пусто, если мониторов меньше двух или они не покрывают кадр заданного размера |
| `POST /hosts/{iid}/vnc/password` | `{"password"}` (1..1024 символов) | `{"ok", "error", "detail"}`: сервер на хосте определяется по SSH (служба kmsvnc, затем x11vnc, затем KRFB), пароль записывается в формате сервера, служба перезапускается; `detail` - вывод хоста для подсказки |
| `POST /hosts/{iid}/vnc/restart` | | `{"ok", "error", "detail"}`: перезапуск найденного сервера. У хоста ноды `screens`, `password` и `restart` выполняет нода (по SSH со своей стороны), `detail` пустой |

## Veyon и функции хостов (этап C)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /veyon/status?refresh=` | | `{"installed", "cli", "service", "transport", "available"}`: `installed` - Veyon оператора готов (найден veyon-cli и запущена служба: `running`, `stopped`, `unknown`; кэш 30 с, `refresh=true` сбрасывает его); `available` - Veyon можно использовать выбранным способом `transport` (`native` - найден закрытый ключ `veyon.key_name`, иначе `installed`) |
| `GET /hosts/{iid}/terminal` | | `{"command", "argv", "wrapper"}`: строка ssh для cmd и Windows Terminal (логин учётных данных хоста, порт хоста или `ssh.port`, `StrictHostKeyChecking` по `ssh.strict_host_checking`, `-i` с ключом, только если это существующий файл, который загружается; ключ хранилища ядра (системные данные) не передаётся), те же аргументы списком и обёртка bash для эмуляторов Linux (окно не закрывается при ошибке ssh). Пароль в команду не входит |
| `POST /hosts/{iid}/veyon/remote-access` | `{"mode": "view" | "control"}`, заголовок `X-Client-Id` | `{"ok", "error", "detail", "viewer"?}`: при `veyon.transport = native` - `viewer: "tunnel"`, окно открывает клиент (окно VNC программы, `GET /hosts/{iid}/vnc?source=veyon` и туннель `?source=veyon`); иначе окно Veyon (`veyon-wcli remoteaccess`, у службы - команда `launch` для клиента); окна клиента закрываются, когда закрывается его поток событий |
| `POST /features/run` | `{"feature", "iids": [...], "args": {...}, "batch_id"?}`, заголовок `X-Client-Id` | 202 `{"batch_id", "total"}`: функция запускается на найденных хостах в пуле ядра (`execution.thread_count` и резерв `max(1, n // 8)`), итог каждого - событие `feature.result`. Неизвестная функция или нет параметра - 422, нет хостов - 404, без потока событий - 409 |

Окно «Настройки Veyon»:

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /veyon/settings` | | `{"webapi_url", "key_name", "transport", "webapi_connection_limit", "server_port"}` из раздела `veyon`; `transport` - способ связи с Veyon Server хостов: `native` (по умолчанию, напрямую), `webapi`, `cli` |
| `PUT /veyon/settings` | `{"webapi_url"?, "key_name"?, "transport"?, "webapi_connection_limit"?}` | то же; отсутствующее поле не меняется; событие `settings.changed` с `veyon` |
| `GET /veyon/config` | | `{"cli", "keys_detailed": [{name, type, pair_id, group}], "keys", "webapi_enabled", "port", "conn_limit", "service_status", "auth_method"}` - чтение veyon-cli (несколько вызовов) |
| `GET /veyon/groups` | | `{"groups": [...]}` - локальные и доменные группы пользователей |
| `POST /veyon/diagnostics` | `{"webapi_url", "port", "key_name"}` | `{"lines": [{ok, label, text}]}`: veyon-cli, ключ, WebAPI, служба |
| `POST /veyon/admin` | `{"op", "name"?, "type"?, "path"?, "group"?, "enabled"?, "port"?, "limit"?, "persist"?}` | `{"ok", "error", "detail", "permission"}`; операции `webapi_enabled`, `webapi_port`, `connection_limit` (32..1024, степень двойки; при успехе и `persist` (по умолчанию `true`; `false` - черновик мастера) лимит пишется и в раздел `veyon`), `auth_key_file`, `service_start`, `service_stop`, `service_restart`, `service_register`, `service_unregister`, `key_create`, `key_delete`, `key_export`, `key_import`, `key_extract`, `key_group`. Без прав администратора запись идёт через запрос UAC (pkexec в Linux), итог проверяется фактическим состоянием; `permission` - ошибка прав |

Функции Veyon: `lock`, `unlock`, `lock_input`, `unlock_input`, `logoff_webapi`, `login` (`username`, `password`), `website` (`url`), `start_app` (`command`), `message` (`text`), `restart_service` (по SSH).

Функции «Управления» (этап D): `ssh_lock`, `ssh_unlock`, `ssh_lock_input`, `ssh_unlock_input` (скрипт `core/hosts/remote_session_lock.py` во временных службах systemd хоста), `login_ssh` (`password`, необязательный `username`; DBus org.mos.auth экрана входа SDDM), `logoff` (выход из графических сеансов: KDE штатно через DBus, остальные - `loginctl terminate-session`), `reboot`, `powerdown` (`systemctl --no-block`; обрыв SSH после отправки - успех), `power_on` (необязательный `mac`, иначе MAC-адрес хоста; magic packet на broadcast каждого IPv4-интерфейса, порт 9). Вход не под root - через sudo; после питания, выхода и входа соединения Veyon WebAPI хоста закрываются. Функции Veyon при `veyon.transport = native` идут напрямую на Veyon Server хоста (короткое соединение, подтверждение - ответ на Ping; если соединение не открылось и есть veyon-cli - через него, неподтверждённая функция не повторяется). При `webapi` блокировки, сайт, программа и сообщение идут через WebAPI, если у хоста открыто соединение WebAPI; иначе, а также вход и выход и при `cli` - через `veyon-cli feature`. Перед вызовом проверяется порт Veyon Server хоста (`veyon.server_port`).

Кадры снимает ядро по таймеру на пару клиент-хост: первый через 0..`stagger_sec`, дальше интервал ±10% после ответа, при `require_online` только у хостов в сети. Источник VNC - RFB только для чтения с расширением миниатюр kmsvnc (сервер уменьшает кадр сам); источник Veyon - при `native` RFB к Veyon Server хоста с рукопожатием Veyon (кадр уменьшает ядро), иначе WebAPI.

## Диагностика (этап F)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /diagnostics/runs` | заголовок `X-Client-Id`; `{iids, components, run_id?}` | 202 `{"run_id"}`; без потока событий - 409, неизвестный хост - 404, нет компонентов - 422 |
| `POST /diagnostics/runs/{id}/cancel` | | `{"cancelled"}`; закрываются сетевые соединения и очередь только этого запуска |

Компоненты: `ssh` (ping, port, auth, echo, sudo), `veyon` (server_port, service, autostart, handshake), `vnc`
(backend, port, rfb, activity, autostart, auth). Хосты проверяются параллельно, не больше `network.thread_count`
и не больше 16 одновременно; на хост одно SSH-соединение. Номер запуска может задать окно: события, пришедшие
раньше ответа, не теряются. События (у всех `client_id` и `run_id`): `diagnostics.results` `{results: [{iid, key,
state, state_text, icon, text, detail, duration, timestamp}]}` (порции не чаще раза в 50 мс; state - pending,
running, success, warning, error, unavailable, skipped, cancelled), `diagnostics.progress` `{completed, active,
waiting}` (при изменении), `diagnostics.message` `{host, component, message}`, `diagnostics.error` `{message}`,
`diagnostics.finished` `{failed}` (после последней порции). Запуски клиента отменяются с его потоком событий.

Порядок событий: номер события и постановка в очередь подписчика идут под одной блокировкой, поэтому события
из разных потоков ядра приходят по возрастанию номеров (клиент отбрасывает меньший номер как повтор).

## Снимки ФС и папки пользователей

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /snapshots/runs` | заголовок `X-Client-Id`; `{run_id, action, items, options}` | 202 `{"run_id", "hosts"}`; без потока событий - 409, хост уже в операции этого ядра - 409 (`busy`, имена хостов), неизвестный хост - 404, неверные данные - 422 |
| `POST /snapshots/runs/{id}/cancel` | заголовок `X-Client-Id` | `{"cancelled"}` |
| `GET /snapshots/archives?directory=` | | `{items: [{path, host, host_iid, user, created, archive_bytes, source_bytes, skip_cache}]}` - архивы папок каталога на компьютере ядра, новые первыми; нет каталога - пустой список, относительный путь - 422 |
| `POST /snapshots/archives/delete` | `{paths}` | `{"deleted"}`; архив и его описание `.json`; не `.tar.gz` - 422 |

Действия (`action`) и пункты (`items`):

- `scan` - `[{iid}]`: тома, снимки и пользователи хоста;
- `create` - `[{iid}]`, `options {targets: ["root", "home"], name (до 100), comment (до 500)}`;
- `delete`, `restore` - `[{iid, root?: id, home?: id}]` (пункты без снимков пропускаются), у `restore` `options {reboot, logout}` (`logout` - перед восстановлением `/home` завершить сеансы пользователей за компьютером);
- `backup` - `[{iid, users: ["*"] | [имя, ...]}]`, `options {directory (полный путь на компьютере ядра), skip_cache}`;
- `deploy` - `[{iid}]`, `options {archive, user (по умолчанию из описания архива), mode: replace|merge, force, logout}`;
- `skel` - `[{iid}]`, `options {archive, mode}`: архив в `/etc/skel`.

Хосты обрабатываются параллельно в пуле размера `execution.thread_count` (своём у каждого запуска). Номер
запуска задаёт окно. События (у всех `client_id` и `run_id`): `snapshots.hosts` `{items: [{iid, state, phase,
percent, cancellable, error, warnings, scan?, saved?}]}` (порции не чаще раза в 50 мс, поля только изменённые;
state - queued, connecting, running, done, failed, cancelled, lost; `scan` - ответ поиска, `saved` - пути
созданных архивов), `snapshots.log` `{entries: [{iid, host, message}]}`, `snapshots.finished` `{aborted, ok,
failed}` (после последней порции).

Ответ поиска `scan`: `{boot_id, active, users: [{name, uid, gid, home, logged_in}], targets: [{target (root, home),
path, fstype, backend, method, store, device, subvol, separate, supported, reason, warnings, pending_reboot,
last_restore, size, used, free, snapshots: [{id, name, comment, created, kind (manual, pre-restore), restored_from,
mounted, bytes}]}]}`. `backend`: `btrfs` - именованный том (fstab `subvol=`, для корня `rootflags=subvol=`),
восстановление подменой тома после перезагрузки; `btrfs-copy` - снимок тома, в котором лежит цель (верхний том,
`/home` внутри тома `/`, монтирование по `subvolid=`), восстановление копированием rsync; `rsync` - ext4, ext3,
ext2, xfs: копии с жёсткими ссылками на прошлый снимок. `method` - способ словами, `store` - где лежат снимки.

Операция со снимками на хосте - временная служба systemd (`dno-snapshot-<op>`), ход - файл
`/run/dno-tool/snapshots/<op>.json`, ядро читает его раз в секунду; обрыв связи - переподключение до 60 с.
Отмена: поиск и передача архивов закрывают соединения, создание и удаление получают отмену на хосте,
восстановление после начала изменений (`cancellable: false`) доводится до конца. С `reboot` ядро после
восстановления ждёт хост до 10 минут (этапы «Перезагрузка хоста», «Ожидание хоста после перезагрузки»), по смене
`boot_id` и `last_restore` целей подтверждает итог (`done`) или сообщает ошибку. Закрытие потока событий окна
прекращает наблюдение без `snapshots.finished`, операции на хостах продолжаются.

Папки пользователей передаются потоком по SSH (tar.gz, ход - строки скрипта в stderr или отправленные байты).
Архив - `<directory>/<хост>/<пользователь>_<ГГГГММДД-ЧЧММСС>.tar.gz` и описание `.json` рядом, файлы создаются от
имени пользователя программы (`X-Client-Uid`). `deploy` с `replace` распаковывает рядом и подменяет папку,
`merge` - поверх; файлы получают владельца - пользователя хоста; вошедший пользователь: `logout` - его сеансы за компьютером завершаются перед распаковкой (остался сеанс SSH - отказ), `force` - распаковка без завершения, без обоих - отказ хоста.

Завершение сеансов (скрипт хоста, `end_sessions`): графические и консольные сеансы logind пользователей (uid от `UID_MIN`); Plasma выходит штатно через `org.kde.Shutdown`, остальные и не вышедшие за 20 с - `loginctl terminate-session`, затем SIGKILL; сеансы SSH и сеанс самого скрипта не трогаются (остался SSH - предупреждение); службы `systemd --user` без сеансов останавливаются, у пользователя с linger - нет (предупреждение). Не закрылся сеанс - ошибка, восстановление и развёртывание не выполняются. `users[].logged_in` поиска - есть сеанс logind, кроме входа самого ядра по SSH.

## Клонирование разделов

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /clone/runs` | заголовок `X-Client-Id`; `{run_id, action, items?, source, partitions, targets, pins, allow_reboot, recovery_job?, disk?, options}` | 202 `{"run_id", "hosts", "op"}`; без потока событий - 409, хост уже в клонировании или в режиме обслуживания - 409 (`busy`), анализ не обновлялся 30 минут (срок продлевается каждым обращением) или план не совпал - 409 (`stale`, у устаревшего анализа поле `hosts` - все такие хосты, окно анализирует заново только их), неизвестный хост - 404, хост ноды и неверные данные - 422 |
| `POST /clone/plan` | `{source, partitions, targets, pins, allow_reboot, recovery_job?, disk?}` | `{plan_hash, targets: [{iid, rows, ok_rows, reason, recovery_job?, disk?}]}`; нет свежего анализа - 409 (`stale`) |
| `GET /clone/images/store?items=true&isos=false` | - | `{directory, exists, iso_directory, iso_exists, items?, isos?}` - хранилище образов ядра (параметр `images.directory`, машинный; пусто - `<данные ядра>/images`): образы `.dnoimg` папки и вложенных папок (до 4 уровней), новые сверху: `{path, rel, name, file_size, created, source, bytes, partitions: [{key, path, fstype, label, mount, size, used, role, bytes, method}], error}`; `items=false` - только папка; `isos=true` - образы ISO папки `images.iso_directory` (пусто - `<папка образов>/iso`) для установки с консоли Recovery: `{iso, name, path, modified, label, size, live_size, error}` |
| `POST /clone/images/check` | `{path}` | `{ok, exists, image, reason}` - годится ли путь для файла нового образа: файла нет (папки создаются) или там прежний образ (`image: true`, заменяется после сохранения); папка и другой существующий файл - `ok: false` |
| `POST /clone/images/open` | `{path}` | `{id, path, name, created, source: {name, host, hostname}, partitions, bytes, inspect}` - файл образа становится источником `id` (`image:<...>`) для плана и запуска, `inspect` - его разметка в виде анализа; нет файла - 404, не образ, обрезанный файл, повреждённое описание или нет потока раздела - 422 |
| `POST /clone/runs/{id}/cancel` | заголовок `X-Client-Id` | `{"cancelled"}` |
| `GET /clone/runs/{id}` | заголовок `X-Client-Id` | `{run_id, action, items}` - последнее состояние хостов (после переподключения); чужой или неизвестный запуск - 404 |

Действия (`action`):

- `inspect` - `items: [{iid}]`: разметка хостов (диски, таблицы, разделы, свободные области, инструменты, sshd); ответ в событии `clone.hosts` (`inspect`), ядро помнит его 30 минут с последнего обращения для плана и запуска;
- `dry_run` - свежий анализ целей, сверка с планом и `prepare` без изменений: точные команды разметки - в журнал;
- `clone` - перенос; нужны `options.confirm: true` и `options.plan_hash`, равный текущему плану;
- `save_image` - `{source, partitions, image: {path}, options: {compression}}` или `{source, disk, image, options}` (`disk` - путь диска источника или список путей, при нём `partitions` - ещё и отдельные разделы других дисков: все разделы диска с данными, раздел загрузчика BIOS - образом раздела, описание диска с `whole: true` хранит и разделы без данных): потоки выбранных разделов источника-хоста в один файл образа на компьютере ядра (`path` - файл, создаётся и пишется от имени пользователя программы; имя образа - имя файла без расширения). Состояние источника в `clone.hosts` (`bytes_done`, `partitions`, в конце `image` - путь). У `save_image` всегда `parallel` 1, `transport` `relay`, `screen` `false`.

Образ - один файл (`.dnoimg`), архив tar (GNU): по члену на раздел (`NN-<раздел>.<tar|btrfs|img>[.zst|.gz]`: тот же поток, что источник отдаёт целям) и последним членом описание `dno-image.json` (`{kind: "dno-clone-image", format: 1, created, source, disks: [{path, model, size, table, table_id, partitions: [{key, number, start, size, fstype, label, uuid, partuuid, fstab_mount, role, used, btrfs, swap, stream: {file, format, compression, bytes, sha256}}]}]}`, `file` - имя члена). Любой tar-архиватор показывает и достаёт потоки. Запись идёт во временный `<файл>.part` и переименовывается в конце; сбой или отмена удаляют его (и папки, созданные запуском), прежний образ с тем же именем остаётся. Источник `image:<...>` в `plan`, `dry_run` и `clone`: потоки читаются из файла через ядро (`direct` не применяется), контрольная сумма сверяется в конце потока (несовпадение - ошибка целей), источник не занимается (из одного образа можно разворачивать несколько запусков), цели без распаковщика потока (zstd, gzip) или без btrfs-progs для потока btrfs получают строку `none` с причиной.

Диск целиком (с хоста или из образа): `disk: {image: диск источника (хоста или образа), target: диск цели, targets?: {iid: диск цели} (у этих целей диск другой), align?: keep|last|spread, sizes?: {ключ раздела образа: байты}, skip?: [ключи разделов образа], offline?: false}` (`align` - что делать с лишним местом, если диск цели больше нужного: оставить свободным (по умолчанию), растянуть последний раздел или распределить место между разделами с заново создаваемой ФС пропорционально; EFI, /boot, подкачка и образы разделов не растягиваются; `sizes` - размеры таких разделов вручную, от данных раздела до места диска, следующие разделы сдвигаются, `align` раздаёт оставшееся; `skip` - разделы образа, которые не восстанавливаются: раздел создаётся пустым; `offline: true` - только `plan`: план для задания DNO Recovery, подключённые сейчас разделы не мешают, `clone` с ним - 422) в `plan`, `dry_run` и `clone` (источник - хост или открытый образ, целей сколько угодно, у каждой своя раскладка; `partitions` и `pins` не нужны: переносятся все разделы диска с данными и подкачка, раздел загрузчика BIOS диска хоста - образом раздела). Цель с причиной в `disk.reason` - запуск 422 с именем цели. Строки плана - `free` с выбором `disk:<диск цели>`, у цели поле `disk`: `{image, target, table, label_id, size, end, remove: [разделы цели, которые удаляются], layout: [{number, start, size, type, name, partuuid, key, image_key, fstype, label, swap, image, fs_uuid, path, skipped, min_size, max_size, resizable}], reason, recovery, warnings}` (`key` пустой - раздел без данных в образе или пропущенный (`skipped`), создаётся пустым; `image_key` - ключ раздела образа и у пропущенного; `min_size`/`max_size`/`resizable` - пределы размера для окна); `reason` - восстановить нельзя (диск занят: подключённые разделы, подкачка, LVM; диск меньше разделов образа; нет инструментов), запуск с ним - 422; `recovery: true` - единственная причина в том, что диск занят: восстановить можно заданием DNO Recovery (`recovery_job` с `restore`), раскладка при этом в ответе есть. Разметка - шаг `layout` скрипта цели: прежняя таблица сохраняется (`sfdisk --dump`), новая пишется одной командой sfdisk (номера, места, типы, имена, PARTUUID, идентификатор диска), ФС и подкачка создаются с UUID образа; сбой разметки возвращает прежнюю таблицу. fstab цели не правится: система из образа ссылается на те же UUID. UUID и PARTUUID, которые уже есть на других дисках цели, и идентификатор таблицы другого диска не повторяются (новые, с предупреждением).

Раздел из образа (источник `image:<...>`) в свободном месте или на месте сжатия получает UUID ФС раздела образа (`fs_uuid` строки) и, на диске GPT, его PARTUUID (`partuuid`), если на цели нет раздела с таким же: на них ссылаются fstab и загрузчик восстановленной системы. Заменяемый раздел получает UUID образа, только если образ снят с того же диска (тот же `table_id`), иначе сохраняет прежний UUID цели (`keep_uuid`).

Выбор: `source` - iid источника, `partitions: [{key, swap?}]` (ключ - путь раздела из анализа; `swap: true` - создать на целях swap того же размера), `targets` - iid целей, `pins: {iid цели: {ключ: выбор, "mount:" + ключ: точка подключения}}` - правка плана в ячейках, `allow_reboot` - можно выбирать действия с перезагрузкой цели (без него они выключены с причиной). Параметры запуска (`options`) ядро не хранит: `transport` - `relay` (поток через ядро) или `direct` (источник отдаёт поток целям сам), `parallel` - целей одновременно, от 1 до 32 (по умолчанию 4), `screen` - ход на экране целей (по умолчанию `false`: `screen-on` скрипта цели после замка переключает её экран на консоль tty9 (tty10, если экран уже на tty9), этапы, приём и ошибки команд операции пишутся туда, `screen-off` в конце пишет итог и через 20 с возвращает прежнюю консоль; нет консоли - запись в журнале), `compression` - `auto` (zstd, если он есть на источнике и всех целях волны, иначе gzip) или `off`.

Анализ раздела: `{key, path, number, start, size, used, avail, fstype, label, partlabel, uuid, type, mountpoints, fstab_mount, role (system, efi, data), system, available, reason, method, warnings, swap, can_shrink_online, shrink_reason, users, sessions, btrfs}` (`btrfs`: `{subvolumes, default, skipped, ids: {номер: путь}, readonly, compress}` - подтома (снимки `.dno-snapshots` пропускаются), подтом по умолчанию, номера подтомов, подтома только для чтения, сжатие из параметров подключения или fstab) (`users` - программы, которые держат смонтированный раздел, отключаемый на лету, `sessions` - их пользователи за компьютером; при отключении они завершаются). Доступны ext2/3/4, xfs, btrfs и vfat: несмонтированные монтируются только для чтения (`ro-mount`), смонтированные только для чтения читаются как есть (`mounted-ro`), btrfs на записи копируется с временного снимка (`snapshot`), ext4/xfs на записи - вживую с предупреждением (`live`, без /proc, /sys, /run, /tmp, /dev); остальные ФС (NTFS, exFAT, LUKS, неизвестная) копируются образом раздела (`image`: размер копии не меньше раздела, смонтированный на запись недоступен). Недоступны с причиной: расширенный раздел, LVM, RAID, btrfs на нескольких устройствах, раздел загрузчика BIOS. Диск: `{path, size, model, table (gpt, dos, none), table_id, usable, reason, new_table, primary, extended, free: [{start, size}], partitions}` (свободные области выровнены по 1 МиБ, не меньше 8 МиБ; съёмные, только для чтения, loop и zram - `usable: false`).

Строка плана: `{key, kind (fs, swap), fstype, label, min_size, desired, action, choice, choices, device, disk, start, size, mount, target_mount, target_fstype, old_uuid, new_table, shrink, shrink_to, shrink_fstype, shrink_unmount, unmount, hide, reboot, offline, image, part_type, keep_uuid, warnings, reason, swap}`. `action`: `replace` (раздел цели: несмонтированный, смонтированный с отключением на лету (`unmount` - его точки) или с перезагрузкой (`reboot`, `hide` - точки, которые не подключатся при загрузке)), `free` (свободная область), `merge` (копирование файлов в существующую ФС раздела цели `device` (`target_fstype`) без очистки: файлы источника добавляются, совпадающие по имени заменяются, остальные данные раздела остаются; fstab цели и копии, подтом по умолчанию и загрузчик не меняются, при сбое раздел не стирается и не возвращается; смонтированный раздел подключается второй раз в каталог операции; раздел работающей системы (`/`, `/usr`, `/var`, `/tmp`), только для чтения и не прочитанный анализом недоступен, btrfs с подтомами - только в btrfs; план его сам не выбирает), `shrink` (место у любого раздела ext2/3/4 или btrfs цели: btrfs уменьшается на лету, ext2/3/4 - сразу (смонтированный отключается от `shrink_unmount`, держащие его программы завершаются, после сжатия подключается обратно) или при перезагрузке, если он системный или в `/`, `/usr`, `/var`, `/tmp` (`offline`)), `skip`, `none` (места нет, `reason`). `choices: [{value, text, enabled, reason}]` - варианты ячейки: `replace:<раздел>`, `replace_live:<раздел>` (смонтирован не в `/`, `/usr`, `/var`, `/tmp` и не внутри них: сеансы пользователей раздела и держащие его программы завершаются; для такого раздела варианта с перезагрузкой нет), `replace_reboot:<раздел>` (смонтирован, точка из fstab цели, не корень, не `/usr` и не загрузчик), `free:<диск>:<начало>`, `shrink:<раздел>`, `merge:<раздел>` (текст «Скопировать файлы в ...»), `shrink_reboot:<раздел>` (ext2/3/4 системный или в точке, которую нельзя отключить на лету, на цели есть dracut, e2fsck, resize2fs и образ initramfs с местом в `/boot`: анализ `offline {ok, reason, kernels}`), `skip`. Сам план выбирает: замену совпавшего по метке или точке раздела (несмонтированного, на лету, затем с перезагрузкой), свободное место, сжатие без отключения (btrfs, несмонтированный ext), сжатие ext с перезагрузкой; сжатие с отключением раздела - только выбором в ячейке. Копия образом (`image`): тип раздела `part_type` - `raw:<тип>` источника, если таблицы одного вида, точка подключения не задаётся. Замена раздела EFI цели разделом vfat (`keep_uuid`): серийный номер прежнего раздела сохраняется (`mkfs.vfat -i`), а в файлах `*.cfg`, `*.conf` копии UUID разделов источника заменяются на UUID разделов цели той же роли (efi, boot, system, swap). Копия раздела меньше исходного допускается, если данные помещаются (`min_size`); UUID новые (кроме `keep_uuid`), fstab внутри копии переписывается на них, загрузчик и NVRAM не трогаются; новые разделы попадают в fstab цели с `nofail` и подключаются сразу.

Поток раздела (`format`, выбирается на волну): `image` (образ раздела), `tar` или `send` - кадры btrfs (источник btrfs с подтомами, читаемый со снимков или без монтирования, у источника и всех целей волны есть btrfs-progs, копирование файлов - только в btrfs): каждый подтом - `btrfs send` целиком (общие данные внутри подтома остаются общими), верхний том - tar; цель принимает подтома `btrfs receive` во временный каталог тома и ставит снимком на место, флаг «только для чтения» возвращается в конце. Новый btrfs цели монтируется со сжатием источника (`compress`), новые строки fstab цели получают его же. В fstab копии `subvolid=N` переводится в `subvol=/путь` по номерам подтомов источника (номера на цели другие), в fstab цели - по номерам прежнего btrfs заменённого раздела; при смене ФС заменённого раздела параметры строки fstab цели сбрасываются в `defaults` (`nofail`, `noauto`, `x-dno-clone=` сохраняются).

Цели идут волнами по `parallel`: в волне каждая цель подключается, берёт замок хоста, повторяет анализ (разметка изменилась - ошибка цели), при действиях с перезагрузкой перезагружается (ниже), выполняет `prepare` (сначала отключаются все разделы с `unmount`, только потом что-либо стирается; разделы до 2 ГиБ перед очисткой копируются образом в `/root/.dno-clone-backup/<op>` и при сбое `prepare` или в `undo` возвращаются (`restored` ответа `undo`, их fstab не меняется), `finalize` копии удаляет; раздел загрузки без возможности копии не заменяется; при отключении сначала завершаются сеансы пользователей и их `user@<uid>.service` (без ожидания, зависший через 20 с - SIGKILL), затем держащим раздел процессам SIGTERM и SIGKILL; не отключился - отказ, отключённое подключается обратно; команды цели выполняются из `/`, чтобы сеанс SSH не держал раздел); затем каждый раздел источника читается один раз и раздаётся всем целям волны (медленная цель без приёма 120 с выбывает, остальные продолжают); затем `finalize` (fstab цели с копией прежнего, точки заменённых и новых разделов подключаются). При сбое созданные разделы удаляются, заменённые затираются (`wipefs`), их строки fstab получают `nofail`, сжатие не откатывается.

Перезагрузка цели (`reboot`): `offline-prepare` скрипта хоста делает временный initramfs (dracut цели для каждого ядра с образом в `/boot`, прежний образ - `<образ>.dno-clone-<op>`) с хуком pre-mount, который до проверки и монтирования корня выполняет `e2fsck -f`, `resize2fs`, `sfdisk -N` и `partx -u` для раздела по UUID, и отмечает строки fstab заменяемых точек `noauto,x-dno-clone=<op>`; таймер-страховка `dno-clone-guard-<op>` через 30 минут после загрузки возвращает образы и fstab, если ядро не вернулось. Затем перезагрузка, ожидание хоста с новым `boot_id` до 20 минут (состояние `rebooting`), `offline-restore` (прежние образы на место, итоги хука; сжатие не выполнено - ошибка цели и возврат fstab), повторный анализ и обычный перенос. После замены точек с `hide` цель перезагружается ещё раз: службы видят новые данные. `dry_run` выдаёт команды подготовки без перезагрузки. `direct`: временный ключ ed25519 в authorized_keys root цели (`restrict`, `from=` адреса источника, `expiry-time`, принудительная команда приёма, параметры приёма берутся из файла на цели), ключ снимается после волны, при отмене и таймером на цели; цель, где вход root по ключу запрещён или к которой источник не подключился, получает поток через ядро.

События (у всех `client_id` и `run_id`, порции не чаще раза в 50 мс, поля только изменённые): `clone.hosts` `{items: [{iid, role (source, target, inspect), state, phase, percent, bytes_done, bytes_total, rate, error, warnings, inspect?, partitions?: [{key, state, percent, device}], transport?}]}` (state - queued, connecting, inspecting, preparing, rebooting, waiting, transferring, finalizing, done, failed, cancelled), `clone.log` `{entries: [{iid, host, message}]}`, `clone.finished` `{action, aborted, ok, failed}` (последним). Закрытие потока событий окна прерывает анализ сразу, а перенос - если поток не вернулся за 60 с.

## DNO Recovery

Запуск с установленного ESP использует `POST /partitions/runs` с `action=agent_enter`, `method=recovery` и `confirm=true`. Ядро запрашивает сетевой профиль у хоста через SSH, готовит одноразовый вход BootNext и до 10 минут пробует подключиться по адресу из карточки хоста. Адрес в событии `partitions.agent` после входа соответствует фактическому адресу агента. Выход выполняет `agent_leave`, выключение - `agent_poweroff`.

`POST /recovery` требует заголовок `X-Client-Id` и открытый поток событий. Общие поля тела `iid`, `run_id`, `action`. Для всех действий, кроме `recovery_status` и `recovery_connect`, требуется `confirm=true`. Ответ 202 содержит `run_id`, `iid`, `action`. Ход и результат приходят в событиях `partitions.state`, `partitions.step`, `partitions.finished`. Действуют блокировки редактора и клонирования.

| action | Вход и результат |
|---|---|
| recovery_status | В `notes` сведения об ESP, Secure Boot, проверке файла и записях Boot. В `target` результат проверки для массовой установки |
| recovery_install | Без `path` или при `null` берётся штатный UKI из `assets/setup/recovery.efi` со сверкой SHA-256. Непустой `path` выбирает другой UKI на машине ядра. Только для штатного образа можно передать `esp_partuuid` из проверки. Обновление сохраняет предыдущий образ |
| recovery_rollback | Вернуть предыдущую версию после проверки SHA-256 |
| recovery_remove | Удалить файлы и запись DNO Recovery |
| recovery_connect | Прямое подключение к IP выбранного хоста по TCP 8810, ожидание статуса до 4 секунд. При успехе запускается чтение разметки |
| recovery_pair | Устарело: программа действие больше не вызывает (ядро всегда слушает общий порт, Recovery подключается сам), оставлено для старых клиентов. Обратное подключение: ядро само выбирает локальный IPv4 по маршруту к хосту и сообщает адрес и порт в `phase`. В обоих направлениях используется взаимная проверка сертификатов по TLS 1.3 |
| recovery_iso | path к ISO МОС на машине ядра. Нужен активный сеанс Recovery с `screen_tls: true` в ответе агента. При ответе экрана результат содержит `vnc: {address, port, source: "screen"}` без пароля (`port` - порт VNC хоста; ответ Recovery `screen_port` обязателен, иначе «обновите образ DNO Recovery») |

Экран сетевой установки через Recovery открывается окном VNC хоста (`WS /hosts/{iid}/vnc/tunnel`) с авторизацией ядра. Двоичные сообщения содержат поток RFB. Ядро берёт адрес хоста из сеанса Recovery или карточки, подключается к порту VNC хоста (тот же порт у консоли Recovery и kmsvnc системы) и проверяет сертификат Recovery. LiveOS проверяет сертификат ядра из профиля Recovery. При ошибке подключения туннель закрывается. Повторное открытие не запускает установку и не требует активного задания.

Для массовой установки клиент запускает отдельный `recovery_status` на каждый хост. При успехе в `partitions.finished.target` приходят `device`, `partuuid`, `fstype`, `free` и `required` (байты, включая резерв 8 МиБ при записи образа), `current` (совпадают SHA-256 образа, сертификат и адрес ядра в recovery.conf, активная запись есть в BootOrder), `boot_only` (достаточно обновить recovery.conf и запись UEFI), `reason` (причина пропуска или пустая строка). Отсутствие единственного смонтированного ESP FAT и ошибки подключения возвращаются в `partitions.finished.error`.

После подтверждения для подходящих хостов с `current=false` клиент передаёт `esp_partuuid=target.partuuid` и `boot_only=target.boot_only` в `recovery_install`. Хост повторно проверяет раздел, ФС и состояние Secure Boot. При `boot_only=true` обязательны `esp_partuuid` и совпадение SHA-256 установленного образа со штатным, `required=0`. Иначе проверяются доступность записи и место, затем передаётся образ с событиями `partitions.install` (`stage=write`, `done` и `total` в байтах). Обе ветви установки записывают рядом с EFI файл `recovery.conf` с публичным сертификатом ядра и профилем подключения. Массовая установка включает запись Recovery и при отсутствии её в BootOrder добавляет в конец. BootNext не меняется.

Перенос на цели заданием DNO Recovery: `recovery_job: true` в `plan`, `dry_run` и `clone` (не вместе с `recovery`). План строится по разметке цели без подключённых разделов и подкачки (заменяются и корень, и занятые разделы, перезагрузка `allow_reboot` не нужна), `transport` - всегда `relay`, `screen` - всегда false. `dry_run` проверяет разметку цели и DNO Recovery на ней (нет или устарел - задание поставит его само), на цели ничего не меняется. `clone` для каждой цели волны: задание DNO Recovery (как `recovery_job` разделов, вид `image` с `restore.transfer: "clone"`; отпечаток - разметка, по которой строился план), перезагрузка в Recovery, ожидание до 60 минут его запроса `job_restore`; запрос принимает запуск клонирования: план по разметке Recovery (пути этой загрузки) сверяется с подтверждённым (строки или раскладка диска целиком), затем обычный перенос через канал Recovery. Итог переноса Recovery получает ответом `<id>:done`: успех - возврат в систему, ошибка или отмена до переноса - Recovery остаётся оператору. Окно должно оставаться открытым: без потока событий запуск прерывается через 60 с, как любой перенос.

Для сохранения и восстановления раздела через готовый сеанс Recovery клиент передаёт `recovery: true` в теле `POST /clone/runs`. Поддерживаются `save_image` и `clone` из открытого образа на один хост без перезагрузки. Передача идёт по существующему TLS-соединению. Если сеанс недоступен или занят, ядро возвращает 409. Переход на SSH исключён. Агент без поддержки потока образов отклоняется до изменения разделов.

При `recovery_iso` поле `partitions.state.phase` сообщает о расчёте контрольных сумм, передаче файлов и ожидании VNC. Во время чтения и передачи каждого файла `partitions.state.percent` содержит целое число от 0 до 100 для текущего этапа и файла. При ожидании поле отсутствует. Сообщения с префиксом «Хост» подтверждают этапы dracut, если их поддерживает запущенный EFI. После отправки LiveOS ядро продолжает принимать отчёты до ответа RFB, ошибки или тайм-аута. При тайм-ауте `partitions.finished.error` содержит последний известный этап.

Ядро не хранит сеансы Recovery. При любом виде загрузки Recovery сам набирает ядро на общем порту (`recovery.listen_port`) и рядом принимает прямое подключение ядра; канал ядра берёт соединение хоста, а без него подключается сам, поэтому связь работает, если она открыта хотя бы в одну сторону. После перезапуска ядра Recovery подключается снова (раз в 5, затем в 15 секунд), ядро узнаёт хост по номеру задания или признакам машины (MAC, DMI `product_uuid`, `machine_id`: они запоминаются при каждом анализе в системе и из ответа на `agent_enter` способом `recovery`), и сеанс снова у хоста: в `GET /partitions/agents` и `partitions.agent` `state=ready`, `boot` из Recovery (`operator` остаётся сеансом оператора). Прежние операции записи не возобновляются автоматически. Если общий приём в ядре выключен, сеанс после перезапуска ядра возвращает только `recovery_connect`.

При потере связи установленный сеанс переходит в `state=waiting`. Чтение разметки и изменения блокируются до автоматического возврата в `ready`: ядро повторяет прямое подключение и принимает набор Recovery. Новый вход заменяет только потерянное соединение. Одновременные запросы анализа редакторов ожидают один ответ Recovery.

Ошибки входных параметров дают 422, занятый хост даёт 409. Ошибки после приёма запуска приходят в `partitions.finished.error`. Правила размещения, сборки и сетевого доступа описаны в [Recovery](RECOVERY.md).

### Ключ TLS ядра

Одним ключом Ed25519 ядро подтверждает себя экрану хоста (kmsvnc, установщик ISO) и DNO Recovery; из него же и iid выводится ключ экрана каждого хоста (`core/hosts/screen.py`). По умолчанию действует встроенный ключ сборки, свой ключ - поле `private_key` машинного раздела `[tls]` файла `config.conf` (защищён `core.secrets`). Действует только один ключ: хосты, настроенные прежним, ядро не принимают до повторной настройки. Ключ, который не раскрывается, - ошибка в `error`, а не возврат к встроенному. Самого ключа в ответах нет, кроме файла экспорта.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /tls-key` | | `{custom, fingerprint, builtin_fingerprint, error}`; отпечаток - SHA-256 сертификата ядра (DER) |
| `POST /tls-key/generate` | | то же; новый случайный ключ |
| `POST /tls-key/import` | `TlsKeyImport`: `content` (PEM PKCS8, Ed25519), `password` (если файл защищён) | то же; другой тип ключа, неверный пароль - 422; встроенный ключ в файле - ядро возвращается к нему |
| `POST /tls-key/export` | `TlsKeyExport`: `password` (обязателен) | `{name, content}` - действующий ключ в PEM под паролем |
| `POST /tls-key/reset` | | как `GET`; снова встроенный ключ |
| `GET /tls-key/recovery-conf` | | `{name, content, address}` - профиль `recovery.conf` для флешки с сертификатом действующего ключа и портом приёма; `address` заполнен, только если у машины один адрес IPv4 |

Все `POST` требуют прав на параметры машины (403). Смена ключа - событие `settings.changed` с `keys: ["tls"]` и перезапуск приёма подключений Recovery; пока на хостах открыт DNO Recovery, идёт его задание или установка системы - 409 с именами хостов.

## Редактор разделов

Разметка дисков одного хоста по SSH (окно «Диски и резервные копии», вариант «Редактор разделов»). Операции копятся в очереди окна; ядро проверяет её на разметке, которую оставили предыдущие операции, и показывает результат (`preview`), а на хосте выполняет только по `apply`. Подключение и отключение раздела выполняются сразу. «Восстановить из образа» окна - запуск клонирования из образа (`/clone/images/open`, `/clone/plan` и `/clone/runs` с одной целью, выбор раздела закреплён в `pins`): анализ `inspect` хоста в системе или DNO Recovery служит и анализом для клонирования. «Сохранить в образ» окна - запуск `save_image` (`/clone/runs`) с одним разделом хоста в системе или DNO Recovery.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /partitions/runs` | заголовок `X-Client-Id`; `{run_id, action, iid, operations?, fingerprint?, confirm?, device?, point?, force?, method?, install_kexec?, desired?, iso?, via?, target?, lang?, reboot?, ram?}` | 202 `{run_id, iid, action}`; без `X-Client-Id` - 422, без потока событий - 409, с разметкой хоста уже работает другой запуск, хост в клонировании или перезагружается в режим обслуживания и обратно - 409 (`busy`), `agent_enter` хоста уже в режиме обслуживания, `agent_leave` хоста не в нём и `agent_poweroff` хоста не в DNO Recovery - 422, Recovery загружен вручную - только `inspect`, `efi_inspect`, `recovery_status`, `agent_leave`, `agent_poweroff`, остальное - 422, анализ устарел или отпечаток разметки не совпал - 409 (`stale`), операция очереди с ошибкой - 422 «Операция N: ...», неизвестный хост - 404, хост ноды - 422 |
| `POST /partitions/preview` | `{iid, operations, mode?}` | `{ok, mode, operations, disks, formats, types, flags, label_max, fs_min, fingerprint, iid, offline_ok, recovery_reason, recovery_checked, recovery_install}`; `mode` - `system` (по умолчанию: очередь на работающей системе) или `recovery` (очередь заданием DNO Recovery: подключённых разделов нет, раздел EFI с Recovery недоступен для изменений, предупреждение «изменяется в DNO Recovery» у раздела, который в системе подключён); `offline_ok` - очередь, которая не проходит на системе, пройдёт заданием; `recovery_reason` - почему задание сейчас недоступно (пусто - доступно); `recovery_checked` - для хоста уже был `recovery_status` (без него задание недоступно); `recovery_install` - DNO Recovery на хосте нет или он устарел, `recovery_job` сначала поставит штатный образ (или обновит настройки и запись UEFI); анализа нет или он старше 30 минут - 409 (`stale`) |
| `POST /partitions/efi/plan` | `{iid, desired}` | `{ok, lines, warnings, errors: [{key, text}], changed, fingerprint, iid}` - проверка изменений записей загрузки EFI; записи не читались или старше 30 минут - 409 (`stale`), неверное состояние - 422 |
| `POST /partitions/efi/rebuild` | `{iid, desired}` | `{entries, notes, changed, iid}` - состояние окна, дополненное по загрузчикам на разделах EFI; 409 (`stale`), как у `plan` |
| `POST /partitions/runs/{id}/cancel` | заголовок `X-Client-Id` | `{"cancelled"}` - прерываются только анализ и установка с ISO (запись образа, ожидание установщика): шаг разметки посередине не останавливается |
| `GET /partitions/runs/{id}` | заголовок `X-Client-Id` | `{run_id, iid, action, state, steps, finished, install, reboot}` (`install` - последнее событие `partitions.install` запуска: `{stage, done?, total?, address?, port?, source?}`); чужой или неизвестный запуск - 404 |
| `POST /partitions/runs/attach` | заголовок `X-Client-Id`; `{iid}` | `{run: null}` или `{run}` (как ответ `GET /partitions/runs/{id}`) - идущая установка с ISO хоста переходит к этому клиенту: события запуска дальше идут ему, прервать её (`/cancel`) может он. Так снова открытое окно установки подключается к установке, начатой раньше. Запуска нет, а на хосте отвечает экран установщика (TLS на порту VNC адреса прежней установки этого ядра или адреса хоста из списка, имя экрана `DNO Install`: до перезагрузки там же отвечает kmsvnc) - `{run: null, installer: {address, port, source: "screen", remembered}}`: экран открывается туннелем ядра без пароля, `remembered` - установку запускало это ядро; без потока событий - 409 |
| `GET /partitions/jobs` | `?iid=&active=` | `{items: [{id, iid, created, author, state, total, step, failed_step, error, finished, acknowledged, boot_before, machine_id, steps: [{index, text, state: pending|running|done|failed, error}]}]}` - задания DNO Recovery от новых к старым (модель `protocol.recovery.RecoveryJob`); `state`: идущие `scheduled`, `rebooting`, `running`, итоги `done`, `failed`, `interrupted` (питание пропало посреди задания), `expired` (хост загрузил систему, а не Recovery), `cancelled`; `active=1` - идущие и итоги без отметки «просмотрено» (их показывает отметка хоста главного окна). Ядро хранит 20 последних заданий хоста (таблицы инструмента `recovery`), они удаляются вместе с хостом |
| `GET /partitions/jobs/{id}/log` | `?since=` | `{job, lines: [{seq, at, text}], next}` - журнал задания (до 5000 строк); после возврата хоста в систему журнал заменяется полным файлом `job.log` с раздела EFI, кроме случая, когда журнал ядра начинается строками файла и длиннее его (последние строки Recovery пишет в файл не всегда); `text` - строка Recovery как есть (своё время `HH:MM:SS`, отступ); неизвестное задание - 404 |
| `POST /partitions/jobs/{id}/ack` | - | запись задания - итог просмотрен (`acknowledged`); у идущего задания - отказ от ожидания: запись становится `cancelled`, ядро перестаёт следить за хостом |
| `GET /partitions/recovery-logs/{iid}` | `?name=` | `{items: [{name, size, mtime, current?}]}` или `{name, text}` - журналы сеансов DNO Recovery на разделе EFI хоста (`EFI/DNO/logs`, по файлу на загрузку, 10 последних; файл больше 2 МиБ - его конец, первая строка отмечает пропуск): хост в системе - по SSH, в Recovery на связи - по его каналу, иначе 409 |
| `POST /partitions/jobs/clean` | `{iid, ids: [...], confirm: true}` | `{removed: [...], kept: [...]}` - удалить записи законченных заданий хоста с шагами и журналами; `kept` - остались: идущие, чужого хоста и задание, о котором ещё сообщает сеанс Recovery. Непросмотренный итог сначала отмечается (событие `partitions.job` с `acknowledged`), после удаления событий нет. Без `confirm` или с пустым `ids` - 422 |
| `GET /partitions/recovery-storage/{iid}` | - | `{logs: [{name, size, mtime, current?}], previous: {id, size} \| null, grub: [{system, name, id, time, title, size}], esp_reason, grub_reason, clean_reason}` - что DNO Recovery хранит на хосте: журналы сеансов (`current` - журнал идущего сеанса, его удалить нельзя), предыдущая версия образа и настроек, копии настроек GRUB (`system` - пусто для хоста в системе, в Recovery - UUID и подтом системы; незаконченная копия тоже в списке); `esp_reason`, `grub_reason` - почему нет списка раздела EFI или копий, `clean_reason` - почему удалить это сейчас нельзя (Recovery загружен вручную, идёт задание, Recovery прежней сборки: тогда известны только журналы). Доступ к хосту - как у `recovery-logs`, ошибка связи - 422 |
| `POST /partitions/recovery-storage/{iid}` | `{logs?: [имя], previous?: id, grub?: [{system, id}], confirm: true}` | то же без `clean_reason`, плюс `removed: {logs, previous, grub}` и `errors: [...]` - удалить названное: раздел EFI и каждая система обрабатываются отдельно, ошибка одного не мешает другим; чего уже нет, ошибкой не считается; предыдущая версия, сменившаяся после чтения списка, не удаляется. На время удаления хост занят: 409 (`busy`), если с его разметкой уже работает другой запуск, он в клонировании, на нём идёт задание или Recovery загружен вручную; без `confirm` или без выбранного - 422 |
| `GET /partitions/agents` | - | `{items: [{iid, state, phase, method, address, since, error, note, manual, boot, activity, leaving, job, matched, console_screen, poweroff}], listener: {enabled, listen_port, running, port, error, conflict, suggested_port} \| null, console_password}` - хосты в режиме обслуживания (и переходящие в него); `manual` - Recovery загружен на хосте вручную и подключился сам (диски ведёт его консоль, перезагрузить и выключить может и программа; хост списка узнаётся по признакам машины: MAC, DMI product_uuid, machine-id системы, тогда `matched: true` и iid хоста, иначе iid `recovery-<boot_id>`); `boot` - вид загрузки Recovery (`manual`, `operator`, `job`); `activity` - что Recovery делает (`menu`, `locked`, `operator`, `job`, `install`, `images`, `disks`, `efi`, `grub`, `smart`, `network`, `cleanup`); `leaving` - Recovery уходит (`reboot`, `poweroff`, `iso`); `console_screen` - консоль Recovery отдаёт экран на порту VNC хоста; `poweroff` - эта сборка Recovery умеет `agent_poweroff`; `job` - ход задания в Recovery `{id, state: scheduled|rebooting|checking|running|done|failed|interrupted, step, total, text, error}` (`step` с нуля, -1 - шаг не начат); `listener` - постоянный приём подключений Recovery (раздел `[recovery]`, событие `partitions.recovery_server`); `console_password` - задан ли пароль консоли Recovery (`PATCH /settings {recovery: {console_password}}`: строка пароля, ядро хранит хэш scrypt и кладёт его в recovery.conf хостов; `********` - оставить прежний, пусто - без пароля; сам хэш ядро не отдаёт) |

Действия (`action`):

- `inspect` - разметка хоста (тот же анализ, что у клонирования), событие `partitions.inspect {inspect, fingerprint}`; ядро помнит её 30 минут;
- `apply` - очередь `operations` на хосте; нужны `confirm: true` и `fingerprint` анализа, по которому окно составило очередь. Ядро читает разметку заново и отказывает, если она изменилась (`stale` в итоге), проверяет очередь ещё раз, берёт замок хоста (общий с клонированием, отказ при операции «Снимков ФС»), скрипт хоста перед каждым шагом сверяет номер, начало и размер раздела. Первая ошибка останавливает очередь, выполненные шаги остаются; в конце - новый анализ;
- `recovery_job` с `restore: {image: файл образа на компьютере ядра, disk: {image, target, align?, sizes?, skip?}}` вместо `operations` - диск образа целиком заданием DNO Recovery (диск занят на работающей системе): ядро открывает образ от имени пользователя программы, проверяет план с `offline` и передаёт хосту задание вида `image` (диск по признакам, отпечаток разметки; путь к образу хосту не передаётся, он остаётся у ядра в памяти). Recovery задания сверяет диск, подключается к ядру и просит перенос запросом консоли `job_restore {job, target}`: ядро строит план по разметке Recovery, сверяет раскладку с подтверждённой и запускает клонирование из образа в этом сеансе; итог переноса - итог задания (успех - возврат в систему, ошибка - Recovery остаётся оператору). Ядро, перезапущенное после передачи задания, образ не передаёт: задание завершается ошибкой. Ход виден на экране консоли Recovery (VNC).
- `recovery_job` - очередь `operations` заданием DNO Recovery (третий вид загрузки Recovery): нужны `confirm: true` и `fingerprint`. Ядро проверяет, что хост в системе, задания у него нет, Recovery на хосте проверен (`recovery_status`) и годится (образ штатный, Secure Boot выключен), разметка не изменилась, очередь проходит в Recovery (`preview` с `mode=recovery`). Затем по SSH пишет на раздел EFI `EFI/DNO/job.json` (операции, отпечаток разметки без точек подключения и с дисками по признакам, номер записи загрузки системы) и `[session] mode=job` в recovery.conf (окно загрузки 30 минут), ставит BootNext и перезагружает хост; итог запуска - задание передано. Recovery выполняет очередь сам, без связи с ядром: переименовывает `job.json` в `job.running.json` (задание выполняется не больше одного раза), читает разметку заново, сопоставляет диски, сверяет отпечаток и очередь, выполняет её, после каждого шага пишет `job.log` и `job.result.json` на раздел EFI и при успехе возвращается в систему (BootNext на прежнюю запись). При ошибке Recovery остаётся, подключается к ядру и становится обычным сеансом оператора (`boot: operator`), через 30 минут без связи и без операции перезагружается в систему. Ход - поле `job` сеанса (`partitions.agent`) и события `partitions.job`; после возврата хоста ядро забирает по SSH `job.result.json` и `job.log` и удаляет файлы задания (`job.running.json` без итога - `interrupted`, хост загрузил систему без Recovery - `expired`). Пока задание идёт, запуски записи на хосте и клонирование - 409 `busy`;
- `mount` - `{device, point?}`: по строке /etc/fstab или в каталог `point` (создаётся), подкачка - `swapon`;
- `unmount` - `{device, force?}`: `force` завершает сеансы и процессы, которые держат раздел; точки `/`, `/usr`, `/var`, `/tmp` не отключаются;
- `efi_inspect` - записи загрузки UEFI (окно «Загрузка EFI» редактора разделов), событие `partitions.efi {efi, fingerprint}`; ядро помнит их 30 минут. `efi`: `{supported, reason, writable, write_reason, arch, hostname, current, next, timeout, order, entries, esps}`; запись - `{num, label, active, attributes, kind (file - раздел и файл, hd, other - привод, сеть, встроенное ПО), file, path_text, args, args_binary, hd: {number, signature, table}, device, disk, stale (раздела нет на хосте), in_order, missing (файла нет на разделе), edit_reason}`; раздел EFI - `{device, disk, number, partuuid, uuid, label, fstype, size, esp (тип раздела EFI), mountpoints, files: [{path, size}], truncated, error}` (несмонтированный раздел подключается только для чтения на время чтения, файлов не больше 4000). Записи и порядок читаются из efivarfs, хост без UEFI - `supported: false` с причиной, без efibootmgr - `writable: false`;
- `agent_enter` - `{confirm: true, method?: "kexec"|"grub"|"recovery", install_kexec?}`: режим обслуживания. Хост перезапускается в среду из памяти (своё ядро и initramfs, который собирает dracut хоста: сеть, sshd, python3, программы работы с дисками), корень системы там не монтируется, поэтому свободны все разделы. Ядро проверяет хост (`agent_support` анализа), создаёт временную пару ключей ed25519 (только в памяти ядра; в образе - открытый ключ в authorized_keys root с `restrict` и `from=` адреса ядра, ключи сервера SSH - те же, что у системы), собирает образ, входит в него (по умолчанию одноразовый пункт GRUB `custom.cfg` + `next_entry`: перезагрузка через прошивку сбрасывает оборудование; `kexec` - когда пункт GRUB невозможен или выбран явно, `install_kexec` сначала ставит пакет kexec-tools; хост, загрузившийся после kexec обратно в систему, ядро замечает по новому boot_id и входит повторно через пункт GRUB, если он возможен) и ждёт агента до 15 минут на прежнем адресе, затем анализ. Дальше все действия с хостом (`inspect`, `apply`, `mount`, `efi_*`) идут через агент; /etc/fstab системы агент подключает только на время чтения и правки. Без SSH-сеанса и без операции 30 минут (или через 6 часов) агент сам перезагружается в систему; ядро замечает это при следующем запуске и заканчивает сеанс (`note`). В режиме обслуживания клонирование возвращает 409 `busy`, кроме работы с образом через `recovery: true`;
- `agent_leave` - перезагрузка агента в систему, ожидание системы до 15 минут, уборка следов входа (образ в /boot, пункт GRUB, загруженное ядро kexec), затем анализ. Хост в DNO Recovery: при любом виде загрузки (`boot`) и режиме консоли, отказ Recovery «Диск занят» (идёт запись) - итог с ошибкой, сеанс остаётся; хост снова загрузился в Recovery - итог с ошибкой сразу; хост вне списка (`recovery-<boot_id>`) - без ожидания системы и анализа;
- `agent_poweroff` - `{confirm: true}`: выключить хост, который сейчас в DNO Recovery (`poweroff: true` в `partitions.agent`, у прежней сборки - 422). Условия те же, что у `agent_leave`; после согласия Recovery сеанс заканчивается (`state: off`, `leaving: poweroff`), ожидания и анализа нет;
- `efi_apply` - `{desired, fingerprint, confirm: true}`: ядро читает записи заново (изменились - `stale`), собирает шаги (`efibootmgr -C` новой и изменённой записи, включение и отключение, удаление, `BootOrder`, `BootNext`, `Timeout`), берёт замок хоста и выполняет их по одному (`partitions.step`); изменённая запись создаётся заново с новым номером, прежняя удаляется после создания. Первая ошибка останавливает шаги, в конце записи читаются заново.

Желаемое состояние записей (`desired`): `{entries: [{key, num, label, device, file, args, active, in_order}], next, timeout}` - записи в порядке загрузки (порядок `BootOrder` - записи с `in_order` в порядке списка), у существующей записи `key` = `num`, у новой `num` пустой и свой `key`; запись, которой нет в списке, удаляется; `next` - ключ записи для загрузки один раз или `""`; `timeout` - секунды или `null` (не менять). Записи `kind` не `file` можно включать, отключать, перемещать и удалять. Восстановление (`rebuild`): запись на раздел, которого нет, переходит на раздел EFI с тем же файлом, запись на отсутствующий файл - на загрузчик той же папки (shim, GRUB, systemd-boot, rEFInd), загрузчик ОС без записи (эти же и Windows Boot Manager; `\EFI\BOOT` и прочие файлы не считаются) получает новую запись в конце порядка загрузки.

Операции очереди (размеры и смещения - целые байты, начало кратно 1 МиБ, конец - тоже или граница свободного места; раздел - `part`: путь `/dev/...` или `new:<id>` раздела, созданного раньше в этой же очереди):

- `{op: "table", disk, label: "gpt"|"dos"}` - новая пустая таблица (все разделы диска удаляются);
- `{op: "create", id, disk, start, size, fstype, label?, name?, type?}` - новый раздел в свободном месте, `fstype` из `formats` (пусто - без ФС), `type` - ключ из `types` или `raw:<код>`;
- `{op: "delete", part}` - строки /etc/fstab раздела комментируются;
- `{op: "resize", part, start, size}` - размер и место: уменьшение (ext2/3/4 и NTFS отключёнными, btrfs на лету), увеличение, перемещение (`sfdisk --move-data`, раздел отключён);
- `{op: "format", part, fstype, label?}` - новая ФС; UUID раздела из /etc/fstab сохраняется, тип в строке fstab меняется;
- `{op: "label", part, label}`, `{op: "uuid", part}` - метка и новый UUID ФС, строки `LABEL=`/`UUID=` в /etc/fstab следуют за ними;
- `{op: "check", part}` - проверка и исправление ФС (отключённой);
- `{op: "name", part, name}` (GPT), `{op: "type", part, type}`, `{op: "flags", part, flags}` - имя, тип и флаги в таблице (`flags` - ключи из `flags` ответа: GPT `required`, `legacy_boot`, `no_automount`; MBR `boot`);
- `{op: "move", part, point, remove_old?}` - перенос папки `point` на раздел: только в режиме обслуживания, раздел отключён, ФС ext2/3/4, xfs или btrfs, без строки /etc/fstab; раздел получает строку /etc/fstab с этой точкой; прежняя папка остаётся как `<папка>.dno-old`, с `remove_old` удаляется после проверки копии.

Ответ `preview`: `operations: [{index, text, error, warnings, keys}]` (после первой ошибки остальные - «Не проверена: выше ошибка»), `disks` - разметка после очереди: `[{path, model, size, sector, table, removable, ro, fstype, holders, partitions, free, first, last, table_reason, reason}]` (`table` может быть `none`), у раздела `key`, `path`, `start`, `end`, `size`, `fstype`, `label`, `name`, `uuid`, `mountpoints`, `used`, `flags`, `type_name`, `type_key`, `min_size`, `new`, `pending` (тексты операций очереди над ним) и `actions` - причина, по которой действие недоступно (пусто - доступно): `delete`, `format`, `resize` (и `resize_info {min_start, max_end, min_size, max_size, move, grow, shrink}`), `label`, `uuid`, `check`, `name`, `type`, `flags`, `move`, `mount`, `unmount`; у свободного места `{key: "free:<диск>:<начало>", start, size, create}`. `formats` - ФС, для которых на хосте есть mkfs.

События (все с `client_id`, `run_id`, `iid`): `partitions.state {state, phase}` (state - connecting, preparing, inspecting, applying, rebooting, done, failed), `partitions.step {index, state: running|done|failed, text}` (шаги `apply` и `efi_apply`, у `apply` `index` - номер операции очереди), `partitions.inspect {inspect, fingerprint}`, `partitions.efi {efi, fingerprint}`, `partitions.install_support {support}`, `partitions.install {stage: write|ready|rebooting|vnc, done?, total?, address?, port?, source?}`, `partitions.note {text}` (итог этапа `install` сразу по его завершении; те же строки - в `notes` итога, снимок запуска `/partitions/runs/attach` несёт их в `notes`), `partitions.finished {action, ok, error, done, notes, stale, vnc?}` (последним). Всем программам, без `client_id` и `run_id`: `partitions.agent {iid, state: preparing|rebooting|ready|waiting|leaving|off|failed, phase, method, address, since, error, note, manual, boot, activity, leaving, job, matched, console_screen, poweroff}` - режим обслуживания хоста и DNO Recovery (поля - как в `GET /partitions/agents`); `partitions.job {job, lines, replace?}` - запись задания DNO Recovery (как в `GET /partitions/jobs`) при каждом изменении и новые строки журнала (`replace` - журнал заменён файлом с раздела EFI).

Анализ (`inspect`) несёт и `agent` (`{op, method, since, boot_id}`, если скрипт работает в агенте) и `agent_support` - `{ok, reason, method (kexec, grub или пусто), kexec: {ok, reason, installable, locked}, grub: {ok, reason}, install ("kexec-tools", если kexec нет, а менеджер пакетов есть), network: {ok, reason, dev, mac, address, prefix, gateway}, kernel, active}`. Сеть агента - та же проводная карта (по MAC) и тот же адрес IPv4, по которым хост виден ядру; Wi-Fi, bond, мост, VLAN и туннели не поддерживаются (причина в `reason`). Пункт GRUB недоступен, когда настройки GRUB на btrfs, ZFS, LVM, RAID или шифрованном томе: GRUB там не сбросит одноразовый пункт.

## Установка системы с ISO

Установка системы на хост с образа ISO компьютера ядра (окно «Диски и резервные копии», вариант «Установка с ISO»). Образ целиком пишется в раздел хоста, ядро и initrd пункта установки копируются с него в `/boot/dno-install-<op>`, одноразовый пункт GRUB (`custom.cfg` + `next_entry`, как у режима обслуживания) грузит их с корнем установщика на этом разделе (`root=live:UUID=` или `inst.stage2=hd:UUID=`). Экран установщика (Anaconda) - без пароля VNC: свой initrd `dno-install.img` ставит Xvnc на локальном сокете хоста и службу `dno-screen`, которая принимает только ядро по TLS 1.3 на порту VNC хоста (тот же порт, что у kmsvnc системы; Xvnc с именем экрана `DNO Install`; ключ экрана хоста ядро выводит из своего ключа Recovery и iid хоста, сертификат ядра хост проверяет); окно VNC хоста (`WS /hosts/{iid}/vnc/tunnel`) после перезагрузки само переподключается к установщику. Установщик выходит в сеть тем же адресом и картой (по MAC), что система. Дальше установку ведёт человек в окне экрана установщика.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /install/iso` | `{path}` | `{path, name, size, label, uuid, installer, error, entries, live_size}` - образ читается от имени пользователя программы; `installer`: `{title, config, kernel, initrd: [пути], args, kernel_size, initrd_size}` (пункт загрузки установщика из `grub.cfg` или `isolinux.cfg` образа; графический пункт предпочтительнее проверки носителя и текстового режима) или `null`, `error` - почему с образа нельзя установить (нет пункта установки, ядра или initrd); `entries` - имена в корне образа, `live_size` - размер корня живого образа (`root=live:`, `LiveOS/squashfs.img`), 0 - образ не живой. Файла нет - 404, не ISO 9660 - 422 |
| `POST /install/targets` | `{iid, size?, uuid?}` | `{iid, need, disks, items, fingerprint}` - места для образа размера `size` по анализу хоста (без `size` или с 0 - только места `written`, файл ISO для них не нужен): `need` - размер нового раздела (образ, выровненный по 1 МиБ), `disks` - разметка, как `disks` ответа `preview`, `items: [{key, kind: written|free|shrink|partition, disk, device, start, size, end?, new_size?, offline?, points?, last?, text, reason, warning}]` (`written:<раздел>` - раздел ISO 9660 с образом, записанным раньше: его нашёл анализ хоста (`install-images`, поле `images` ответа `install_inspect`) или его UUID равен `uuid`; такие места идут первыми, есть `label`, `live_size`, `installer`; окно выбирает такое место само, только если файл ISO не выбран: образ не записывается заново, раздел не меняется, хост сверяет UUID образа перед пунктом загрузки; у свободного места два места: `free:<диск>:<начало>` - раздел образа в начале области, `free_end:<диск>:<начало>` (`end: true`, `start` - начало раздела образа) - в её конце; `shrink:<раздел>` - конец раздела, который уменьшается до `new_size` на размер образа с сохранением данных: так выбирается и подключённый системный btrfs; подключённый ext2/3/4 вне `/`, `/usr`, `/var`, `/tmp` со строкой /etc/fstab уменьшается отключённым (`offline`, `points` - его точки: на время уменьшения сеансы его пользователей завершаются, затем раздел подключается обратно), `last` - последний раздел диска (окно выбирает его само, если свободного места нет); не уменьшаются EFI, /boot, подкачка, раздел без ФС, раздел, которому после уменьшения не останется 1 ГиБ сверх занятого) (`reason` непустой - место недоступно: подключён, подкачка, LVM, RAID, раздел системы, EFI или /boot, точка /etc/fstab, нужная загрузке, меньше образа, нет таблицы разделов; `warning` - данные раздела пропадут). Анализа нет или он старше 30 минут - 409 (`stale`) |

Действия `POST /partitions/runs`:

- `install_inspect` - анализ разметки (`partitions.inspect`) и проверка хоста `partitions.install_support {support}`: `{ok, reason, memory, network: {ok, reason, dev, mac, address, prefix, gateway}, grub: {ok, reason}, boot_free, uefi, secure_boot, hostname, warnings, pending}` (Wi-Fi, bond, мост, VLAN, туннели установщик не поднимает; GRUB - условия одноразового пункта: как у режима обслуживания, но настройки GRUB на btrfs, zfs, LVM или RAID (туда GRUB не пишет и `next_entry` не сбросит) установке не мешают, если есть раздел EFI с vfat (`/boot/efi` или `/efi`): отметка «один раз» хранится в файле окружения GRUB `EFI/dno/grubenv` на нём, пункт в custom.cfg снимает её (`save_env`) и становится пунктом по умолчанию, только если снятая отметка прочиталась обратно (иначе грузится обычная система), `warnings` об этом говорит; `pending` - на хосте остались файлы прежнего запуска). Хост в режиме обслуживания: анализ выполняется, `support` приходит с `ok: false` и причиной;
- `screen?: boolean` (по умолчанию true) у `install` обоих способов: `false` - прямая загрузка ISO без экрана dno-tool (к initrd не добавляются службы экрана и ключи, `vnc` в итоге нет, событие `partitions.install {stage: "direct"}` вместо `rebooting`/`vnc`; Recovery после передачи образа считает запуск сделанным, экран не ждёт); установку ведёт человек за хостом.
- `install` с `via: "recovery"` - `{via, iso, lang?, screen?, confirm: true}`: установка через DNO Recovery, без записи на диск хоста (место, `ram`, `reboot` и `fingerprint` не нужны: образ всегда загружается в память; образ должен быть живым, иначе 422). Хост в системе: проверка памяти (`install-support`, памяти меньше `live_size` + 2 ГиБ - ошибка), вход в Recovery как `agent_enter` с `method: "recovery"` (BootNext, ожидание до 10 минут), затем то же, что `recovery_iso` (ядро, initrd и LiveOS по HTTPS, `lang` передаётся установщику). Хост уже в сеансе Recovery (`ready`) - сразу `recovery_iso`; с другим сеансом режима обслуживания - 422. Итог и событие `partitions.install {stage: "vnc"}` несут `vnc: {address, port, source: "screen"}` без пароля; экран - `WS /hosts/{iid}/vnc/tunnel`. Окно, открытое заново, получает `installer` с `source: "screen"` в ответе `/partitions/runs/attach`, пока служба экрана хоста отвечает.
- `install` - `{iso?, target: {key}, lang: ru_RU|en_US, reboot: true|false, ram: true|false, fingerprint, confirm: true}`: `ram` - живой образ копируется в память при загрузке (`rd.live.ram=1`; памяти хоста нужно больше `live_size` на 2 ГиБ, иначе ошибка; к initrd образа добавляется свой `dno-install.img` с хуком dracut, который поднимает предел /run initrd с 20% до 90% памяти (иначе образ в /run не помещается и загрузка встаёт), и хуком pre-pivot, который после полной копии отключает раздел образа от /run/initramfs/live: anaconda не предлагает для установки диск смонтированного там раздела, а так диск с образом доступен, кроме самого раздела ISO 9660). С `ram` раздел образа установщику после загрузки больше не нужен, и диск с ним можно стереть целиком (полная переустановка). Без `ram` установщик диск с разделом образа для установки не предлагает, а сам раздел образа в установщике трогать нельзя. `ram` с образом, который не живой (`live_size` 0), - 422. `fingerprint` - анализа, по которому выбрано место (иначе 409 `stale`). Ядро читает разметку заново, проверяет хост, берёт замок хоста; свободное место получает новый раздел (GPT-имя `dno-install`, без ФС), `shrink` - раздел сначала уменьшается, новый раздел встаёт в его конец, раздел перезаписывается целиком (`wipefs`), `written` - ни раздел, ни образ не меняются (`iso` не нужен: пункт установки и размер живого образа ядро берёт из анализа раздела); образ идёт потоком с ядра (`partitions.install {stage: "write", done, total}`), SHA-256 записанного сверяется с файлом, раздел должен читаться как ISO 9660; затем ядро и initrd в /boot (по UUID образа) и пункт GRUB. Свой initrd `dno-install.img` есть всегда: хук pre-pivot (параметр `dno.log=<UUID ФС /boot>:<каталог>`) ставит в установщик службу, которая сохраняет состояние сети, сообщения ядра и журнал в `/boot/dno-installer-log/installer.log` хоста (каждые 15 с, 12 проходов, и ещё раз при выключении; на каждом проходе строка истории: ответ шлюза, счётчики пакетов, соседи; шлюз не ответил - служба отключает разгрузку карты (`ethtool -K`: контрольные суммы, TSO, GSO, GRO), при следующем отказе один раз перезапускает связь; раздел, уже подключённый установщиком, не трогает); после возврата хоста в систему `install-support` отдаёт `installer_log: {path, time, size}`. Без `reboot` - `partitions.install {stage: "ready", address, port, source}` и конец; с `reboot` - перезагрузка (`rebooting`) и ожидание экрана установщика (TLS на порту VNC `address`, имя экрана `DNO Install`) до 20 минут (`vnc`). Итог `partitions.finished` несёт `vnc: {address, port, source: "screen"}`. Отмена (`/cancel`) прерывает запись образа и ожидание установщика; закрытие окна установку не прерывает (окно подключается к ней снова: `/partitions/runs/attach`). Хост, который `INSTALL_STALL` (120 с) не принимает поток образа, считается потерянным: ошибка, хост освобождается. Ожидание установщика после перезагрузки хост не занимает (уборка, редактор разделов и новая установка не получают `busy`; новая `install` прерывает прежнюю, которая только ждёт экран); пока идёт установка, другой запуск на хосте получает `busy` «На хосте уже идёт установка с образа (<этап>)»;
- `install_cleanup` - убрать пункт установщика из `custom.cfg`, его `next_entry` и файлы `/boot/dno-install-*`; итог в `notes`, затем хост проверяется заново (`partitions.install_support`).

`install` и `install_cleanup` хоста в режиме обслуживания - 422.

## Пингер (этап F)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /pinger/settings` | | `{"hosts", "checked", "colors"}` - список из таблицы `pinger_hosts` (пустые строки и чужие отметки отброшены, цвета `#RRGGBB`, без хостов - `["8.8.8.8"]`) |
| `PUT /pinger/settings` | `{hosts, checked, colors}` | сохранённый список (неверные типы - 422) |
| `POST /pinger/sessions` | заголовок `X-Client-Id` | 202 `{"session_id"}`; без потока событий - 409 |
| `DELETE /pinger/sessions/{id}` | | `{"closed"}`; опрос останавливается |
| `POST /pinger/sessions/{id}/start` | `{host, worker}` | `{"worker", "started"}`; хост уже опрашивается - прежний номер и `started: false`; неверный адрес - 422 |
| `POST /pinger/sessions/{id}/stop` | `{host}` | `{"stopped"}` |

Опрос - системный ping раз в секунду (ожидание 1 с, процесс не дольше 3 с). События (у всех `client_id`,
`session_id`, `host`, `worker`): `pinger.result` `{delay, upper_bound}` (delay -1 - нет ответа), `pinger.error`
`{message}` (ping не запустился, поток завершён), `pinger.finished`. Номер потока задаёт окно и отбрасывает
события заменённого потока. Сеансы клиента закрываются с его потоком событий.

## Сканер хостов (этап F)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /scanner/settings` | | `{"thread_count", "ping_timeout_ms", "ping_backend", "port_scan_timeout", "ports": [[порт, включён], ...], "default_subnet", "icmplib": {"available", "reason"}}` из раздела `network`; порты - список пар в порядке таблицы `scanner_ports`, подсеть - машины оператора |
| `PUT /scanner/settings` | `{"thread_count"?, "ping_timeout_ms"?, "ping_backend"?, "ports"?}` | `{thread_count, ping_timeout_ms, ping_backend, port_scan_timeout, ports}` (без подсети и `icmplib`); `thread_count` - степень двойки 1..128, неизвестный ключ - 422; снимок пишется одной транзакцией, неверное значение - 422 целиком; порты - таблица `scanner_ports`; событие `settings.changed` с `scanner` |
| `GET /scanner/range?text=` | | `{"first", "last", "count"}` - разбор диапазона, как при скане (подсеть, `a.b.c.d-N`, `a.b.c.d-a.b.c.d`, адрес, не больше 65536 адресов); ошибка - 422 с текстом |
| `POST /scanner/scans` | `{"range", "mode": "icmp" \| "tcp" \| "combined", "resolve_names", "resolve_mac", "classify", "port_signatures", "udp_probes", "threads"?, "ping_timeout_ms"?, "ping_backend"?, "ports"?, "streams"?, "stream_credential_iid"?}`, заголовок `X-Client-Id` | 202 `{"scan_id", "total"}`; отсутствующие параметры - из настроек. `streams` (по умолчанию `false`; задаёт только сканер окна «Настройки камер ЕЦХД») - после хостов искать у них видеопотоки, `stream_credential_iid` - учётные данные области `cameras` для входа (пусто - без входа, не найдены - 422). Неверный диапазон или нет портов для TCP - 422, другой скан идёт - 409, без потока событий - 409 |
| `POST /scanner/scans/{scan_id}/cancel` | | `{"cancelled"}` |
| `GET /scanner/scans/current` | | `{"scan": {"scan_id", "client_id"} \| null}` |

Одновременно идёт один скан. Итоги хостов - события `scan.results` порциями (до 64 за 50 мс), ход этапов - `scan.phase`, завершение - `scan.finished`. Скан отключившегося клиента отменяется; пул потоков сканера освобождается после каждого скана.

Поиск видеопотоков (`streams`, `core/cameras/streams.py`) - последний этап скана, итоги - события `scan.streams`. У хоста в сети проверяются порты RTSP (554, 8554, 10554), HTTP (80, 8080, 81, 8081, 8888: MJPEG и HLS) и RTMP (1935), затем известные пути; первый найденный поток - итог хоста. Найденным хостам пароль открытым текстом (Basic) не отправляется, вход пробуется один раз на хост, а веб-серверу, который просит вход на любой странице, - ни разу. В режимах `tcp` и `combined` к выбранным портам добавляются 554 и 8554.

## Обмен файлами и терминал окна (этап D)

Все запросы - с заголовком `X-Client-Id`; сеанс принадлежит клиенту и закрывается вместе с его потоком событий.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /sftp/sessions` | `{"session_id", "iid"}` | 202 `{"session_id"}`: сеанс создан, SSH и SFTP подключаются в фоне, итог - событие `sftp.connected` `{"ok", "home", "error"}`. Локальная панель работает сразу. Без потока событий - 409, занятый идентификатор - 409 |
| `DELETE /sftp/sessions/{id}` | | `{"closed"}`: отмена операции, листингов, подключения и терминала, соединение закрывается после них |
| `POST /sftp/sessions/{id}/list` | `{"path", "remote", "panel"}` | `{"ok", "path", "entries": [{name, mode, size, mtime}]}` или `{"ok": false, "cancelled", "error"}`; новый листинг той же панели отменяет прежний. Локальная панель - каталог этой машины |
| `POST /sftp/sessions/{id}/operations` | `{"op_id", "kind", "options"}` | 202 `{"op_id", "badge", "description"}`. Виды: `transfer` (`items`: `[{source, destination, is_dir}]`, `upload`, `local`), `delete` (`paths`: `[[путь, каталог]]`, `remote`), `file` (`operation`: mkdir, create, rename, move, stat, chmod, chown; `paths`: `[[источник, цель]]`, `remote`, `mode`; `chown` только на хосте: `owner` и `group` - имя из `/etc/passwd`, `/etc/group` хоста или число, `null` оставляет прежнее, не заданы оба - ошибка), `archive` (`operation`: pack, unpack; `path`, `archive_path`, `remote`). Одна операция за раз (409) |
| `POST /sftp/sessions/{id}/operations/{op}/cancel` | | `{"cancelled"}` |
| `POST /sftp/sessions/{id}/conflicts/{conflict_id}` | `{"decision": "replace" \| "skip" \| "cancel", "apply_all"}` | `{"answered"}` |
| `POST /sftp/sessions/{id}/text/load` | `{"path"}` | `{"ok", "data"}` (base64, не больше 10 МБ) или `{"ok": false, "error"}` |
| `POST /sftp/sessions/{id}/text/save` | `{"path", "data", "baseline", "force"}` | `{"ok", "result": "saved", "sha256"}`, `{"ok", "result": "conflict", "message"}` (файл на сервере изменён или удалён с загрузки) или `{"ok": false, "error"}` |
| `POST /sftp/sessions/{id}/terminal` | | `{"terminal_id"}`: оболочка с PTY xterm-256color; уже запущена - 409 |
| `POST /sftp/sessions/{id}/terminal/input` | `{"data"}` | `{"ok"}` |
| `POST /sftp/sessions/{id}/terminal/resize` | `{"cols", "rows"}` | `{"ok"}`; до готовности оболочки размер запоминается |
| `DELETE /sftp/sessions/{id}/terminal` | | `{"ok"}` |

События (все с `client_id` и `session_id`): `sftp.progress` `{op_id, percent, message}` (без досылки; -1 - подготовка), `sftp.log` `{op_id, message}`, `sftp.conflict` `{op_id, conflict_id, source, destination, is_dir}`, `sftp.finished` `{op_id, kind, operation, result: {completed, skipped, failed, errors, cancelled, success, message}, attributes: {mode, uid, gid, owner, group, users, groups} | null}` (после `stat`; для файла хоста: `uid`/`gid` - числа, `owner`/`group` - имена из `/etc/passwd` и `/etc/group` хоста или `null`, `users`/`groups` - `[[имя, номер]]` оттуда же; для локального файла только `mode`), `terminal.output` `{terminal_id, data}`, `terminal.closed` `{terminal_id, message}`.

## Сведения о хостах (этап D)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /hosts-info` | | `{"items": {iid: {user, user_full, hostname, login_time, uptime, boot_time, os, load, memory, sessions, vnc, recording, fetched_at}}, "fetching": [iid]}` - кэш сведений и хосты, по которым идёт сбор; `recording` - идущие на хосте удалённая запись и трансляция («идёт запись»), пусто - нет: программа ставит точку перед подписью хоста (трансляция - цветом текста, запись - красную) и строку в подсказке при любых выбранных полях, у нод это поле запрашивается всегда |
| `POST /hosts/{iid}/info/request` | `{"force"?, "max_age"?}` | `{"started", "info"}`; без `force` хост должен быть «в сети» по статусам ядра, свежий кэш (60 с или `max_age`) не обновляется; неизвестный хост - 404 |

Сбор запускает ядро само: пока хотя бы одна программа подписана (`PUT /subscriptions/host-info`), каждый пинг «в сети» обновляет сведения (возраст - интервал пинга минус 1 с), хост не в сети их теряет; первая подписка сразу опрашивает хосты в сети. Параметр «Запрашивать сведения при пинге» хранит программа у пользователя, ядро его не хранит и не принимает (`PATCH /settings` с `display.query_info_on_ping` - 422). Событие `host_info.updated` `{iid, fetching, info | null, error}`: начало первого сбора (`fetching: true`, сведений ещё нет), итог (сведения или прежний кэш при ошибке) и сброс (`info: null`).

## Удалённая запись (этап D)

Сеанс на окно: ядро держит координатор процесса на хосте (запуск, опрос раз в 2 с, остановка) и рабочие потоки окна.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /hosts/{iid}/recording/sessions` | заголовок `X-Client-Id` | 202 `{"session_id", "state"}`; без потока событий - 409 |
| `GET /recording/sessions/{id}` | | состояние |
| `DELETE /recording/sessions/{id}` | | `{"closed"}`; сеанс отсоединяется (процесс на хосте продолжает работу, если не идёт остановка `shutdown`) и забывается после `recording.drained` |
| `POST /recording/sessions/{id}/{действие}` | см. ниже | ответ действия и `state`; занятый сеанс - 409 `busy`, неверные параметры - 422 |

Действия: `check_ssh`, `scan` `{monitors}`, `install_gstreamer`, `start` `{mode: stream|record, settings, device_entry?,
monitor?, directory?, filename?, protect?}` (ответ `{"output"}`: файл записи на хосте; формат камеры «Авто» и обрезку
монитора выбирает ядро; `protect` - пароль на поток GStreamer RTSP, логин и пароль входят в `url`), `stop`, `poll`,
`shutdown` (закрытие окна с остановкой), `detach` (закрытие окна без остановки: процесс работает на хосте),
`discover` (найти на хосте сессию, запущенную раньше, и подключиться к ней; событие `recording.attached`),
`abandon` (закрыть без подтверждения остановки), `download` `{target}` (локальный файл, без замены существующего),
`cancel_download`, `local_start` `{directory}` (записывать идущую трансляцию на этот компьютер, ответ `{"local"}` -
элемент записи; трансляция не запущена - 409, запись этого хоста уже идёт - 409, путь не полный - 422), `local_stop`
(ответ `{"stopped"}`). Сессия на хосте не зависит от окна и ядра: уход клиента и завершение ядра её не останавливают.

Запись трансляции на этот компьютер (`core/hosts/recording/local.py`) принимает поток RTSP, TCP или HTTP той же
библиотекой PyAV, что запись камер, и пишет MKV без перекодирования в выбранную папку (файл `<хост>_<дата>_<время>.mkv`
от имени пользователя программы). Записью владеет ядро: закрытие окна её не останавливает, пока идёт запись, ядро не
завершается по простою; остановка трансляции окном (`stop`, `shutdown`) останавливает и запись. Обрыв до 15 с
продолжает тот же файл, дольше - новое подключение в новый файл (паузы 2, 4, 8, 15 с), без данных 120 с - `error`.
Поток FFmpeg TCP и HTTP принимает одного зрителя: пока идёт запись, плеер к нему не подключится (RTSP GStreamer - без
ограничения).

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /recording/local` | | `{"items": [элемент]}` |
| `DELETE /hosts/{iid}/recording/local` | | `{"stopped"}` |

Элемент: `iid`, `name`, `status` (starting, recording, reconnecting, stopping, error), `active` (идёт запись: starting,
recording, reconnecting), `directory`, `path` (текущий файл), `size`, `started` (время начала, с эпохи), `elapsed`,
`error`, `files` (записанные файлы). Адрес потока не отдаётся. Событие `recording.local` `{items}` (без `client_id`,
всем программам) - при смене состояния и раз в секунду во время записи. Хост с идущей записью (удалённой или на этот
компьютер) программа отмечает в списке красной точкой перед подписью, с трансляцией - точкой цвета текста.

Состояние: `revision`, `state` (подпись), `code` (preparing, starting, running, restarting, stopping, completed, error,
lost), `active`, `mode`, `url` (с логином и паролем при `protected`), `protected`, `created`, `viewers` (зрители
трансляции или null), `restarts`, `output`, `operation`, `stopping`, `stop_unconfirmed`, `closing`, `drained`,
`downloadable`, `workers`, `checking`, `scanning`, `installing`, `discovering`, `downloading`.

События (у всех `client_id` и `session_id`): `recording.state` `{state}`, `recording.log` `{line, mode}`,
`recording.snapshot` `{size, viewers, restarts}`, `recording.attached` `{mode, output, created, remote_state}`, `recording.ssh_checked` `{ok, message}`, `recording.scanned` `{video, audio, monitors,
error}` (у камер `format_order` - порядок форматов), `recording.gst_installed` `{ok, message}`, `recording.download`
`{percent}`, `recording.downloaded` `{output, error}`, `recording.drained`. Кэш сканирования (5 минут) держит клиент.

## Настройки KDE (этап D)

Сеанс на окно: ядро держит снимок файла и черновик правок, окно отправляет действия по одному.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /kde/catalog` | | `{"entries": [...]}` - сверка исторического каталога (название, группа, ключ, статус, источники) |
| `POST /hosts/{iid}/kde/sessions` | заголовок `X-Client-Id` | 202 `{"session_id", "state"}`; без потока событий - 409 |
| `GET /kde/sessions/{id}` | | состояние |
| `DELETE /kde/sessions/{id}` | | `{"closed"}`; отменяет операцию сеанса |
| `POST /kde/sessions/{id}/{действие}` | см. ниже | `{"started", "state"}`; занятый сеанс - 409 `busy` |

Действия: `discover` (пользователи из NSS), `load` `{username, uid, filename}`, `clear`, `set` `{group, name, value|null}`
(ошибка значения остаётся в черновике), `discard`, `save` (при ошибках значений - `{"started": false, "error"}`),
`backups`, `preview` `{backup_id}`, `restore` `{backup_id}`, `compare`, `resolve` `{keep_local: [{group, name}]}`,
`cancel`, `export` `{draft}` (ответ `{"raw"}` в base64).

Состояние: `revision` (растёт с каждым видом, старое окно отбрасывает), `snapshot_seq` (номер прочитанного файла),
`busy`, `operation`, `ready`, `dirty`, `message`, `error_code`, `error_details`, `profiles`, `ssh_username`, `version`, `backups`,
`invalid` `[{group, name, label, error}]`, `snapshot` (путь, профиль, источники, исходный текст и черновик, `diff`,
`changes` с подписями «было/станет») и `rows` (параметры файла: подписи, тип, варианты, локальное и действующее
значение, источник, блокировка, доступность правки).

События (у всех `client_id` и `session_id`): `kde.state` `{state}`, `kde.error` `{code, message}`, `kde.saved`,
`kde.preview` `{backup_id, exists, diff, host, username, path}`, `kde.conflict` `{username, path, original, remote, draft, conflicts: [{group, name, label, remote_locked}]}`.

## Редактор политик Polkit (этап D)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /polkit/permissions` | | `{"values": [[значение, подпись]]}` |
| `POST /hosts/{iid}/polkit/load` | заголовок `X-Client-Id` | 202 `{"load_id"}`; без потока событий - 409 |
| `POST /polkit/{load_id}/cancel` | | `{"cancelled"}` |
| `POST /hosts/{iid}/polkit/save` | `{"action", "source_file", "defaults", "expected"}` | `{"ok", "message"}`; запись скриптом на хосте через sudo (без пароля - только NOPASSWD), не дольше 30 с |
| `POST /polkit/command` | `{"action", "source_file", "defaults", "expected"}` | `{"command"}` - та же запись для терминала (`sudo -- python3 -c ...`) |

События (у обоих `client_id` и `load_id`): `polkit.progress` `{percent, message}`, `polkit.loaded` `{policies: {action: {description, message, defaults, annotations, vendor, vendor_url, icon, _source_file}}, warning}`.

## Карточка устройства (этап D)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /device-info/catalog` | | `{"groups": [[группа, [разделы]]], "icons": {раздел: ключ}, "columns": {раздел: [колонки]}, "full": [...], "brief": [...]}` |
| `GET /hosts/{iid}/device-info` | | `{"snapshot": снимок \| null, "fresh", "endpoint"}` - кэш для текущих настроек подключения хоста |
| `POST /hosts/{iid}/device-info` | `{"profile": "full" \| "brief" \| "section", "names"?}`, заголовок `X-Client-Id` | 202 `{"request_id", "snapshot"}`; одинаковые запросы делят один сбор; без потока событий - 409, неизвестный хост - 404 |
| `POST /device-info/{request_id}/release` | заголовок `X-Client-Id` | `{"released"}`; сбор отменяется, когда от него отказались все окна |
| `GET /device-info/snapshots` | | `{"snapshots": [...]}` - снимки кэша (для сравнения) |
| `POST /device-info/report` | `{"snapshot", "format": "txt" \| "json" \| "csv" \| "tsv", "names"?, "path"}` | `{"path"}`; файл заменяется атомарно, CSV/TSV - один раздел |
| `POST /device-info/compare` | `{"previous", "current"}` | `{"rows": [[раздел, поле, раньше, сейчас, изменение]]}` |

Снимок - формат snapshot_data (без сырого вывода команд). События (у всех `request_id` и `iid`): `device_info.progress` `{done, total, message}`, `device_info.category` `{name, category}`, `device_info.finished` `{snapshot}`.

## Мастер настройки (этап E)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /setup/status` | | `{"hosts_file", "commands_file", "first_run"}`: есть ли в базе хосты и задачи; первый запуск - нет ни тех, ни других |
| `GET /setup/snapshot` | | `{"hosts_revision", "hosts", "commands_revision", "commands", "credentials": как `GET /credentials?scope=hosts`, "veyon": {key_name, webapi_url, transport, webapi_connection_limit, server_port}, "vnc", "fingerprint", "default_key_path", "packages": {"extra", "dependencies"}, ...status}`; `fingerprint` - отпечаток разделов ssh, veyon, vnc и учётных данных хостов |
| `POST /setup/ssh-public` | `{"name"}` (пусто - ключ по умолчанию) | `{"ok", "path", "public_key", "error"}`; недостающий открытый файл создаётся из закрытого |
| `POST /setup/prepare/check` | `{"prepare", "credentials", "hosts"}` | `{"ok", "error", "warnings": [текст]}`: проверка шага «Подготовка» по правилам установщика |
| `GET /setup/local-packages` | | `{"packages"}`: пакеты KRFB, которых нет на машине оператора (Windows - пусто) |
| `POST /setup/install` | план (ниже), заголовок `X-Client-Id` | 202 `{"install_id"}`; неверный план - 422 с причиной, своя установка уже идёт - 409, без потока событий - 409 |
| `POST /setup/install/{install_id}/cancel` | | `{"cancelled"}` |
| `POST /setup/commit` | `{"fingerprint", "hosts_revision", "commands_revision", "hosts", "commands", "credentials": {default_iid, items: [{iid, name, login, secret?}]}, "veyon"?, "vnc"?: {server, port, password}, "credential_assignments": {iid хоста: iid учётных данных}, "after_default_credential"?}` | `{"hosts_revision", "commands_revision"}`; изменённые с открытия разделы подключения - 422, списки - 409; учётные данные заменяют набор области `hosts`; `after_default_credential` становится записью по умолчанию, и подготовленные хосты с ней наследуют её; хосты и задачи проверяются строго (поле вне схемы - 422); всё проверяется до записи, при сбое записанное возвращается |

Учётные данные черновика (`credentials` плана и проверки «Подготовки»): `{default_iid, items: [{iid, login, secret}]}`, секрет `"********"` или его отсутствие - сохранённый. План установки: `{"hosts": [{iid, name, host, port?, vnc_port?, credential_iid?, use_sudo?}], "services": {prepare, ssh, packages, veyon, vnc, agent}, "credentials", "ssh_public_key", "ssh_private_key_path", "veyon_key_name", "veyon_server_port", "vnc_server", "vnc_port", "vnc_password", "vnc_password_login"?, "extra_packages", "local_packages", "prepare"?}`. Поле `vnc_password_login` (bool) задаёт вход по паролю для kmsvnc из черновика мастера. Если поле пропущено, ядро использует сохранённую настройку VNC. Подготовка: `{"connect_credential_iid", "after_credential_iid", "accounts": [{login, password | secret_from_credential (iid учётных данных черновика, чей секрет подставить), admin, nopasswd}], "root_password", "key_names" (пары из каталога SSH), "key_users", "permit_root", "revoke_admin", "after_as_default"}`.

События установки (все с `client_id` и `install_id`): `setup.install.status` `{message}` (подготовка на машине оператора), `setup.install.result` `{iid, service, code, output}` (код: 0 успех, 1 неудача, 2 пропуск, 3 отмена, 4 ожидает готовности; у каждой ячейки ровно один итог), `setup.install.log` `{host, service, message}`, `setup.install.error` `{message}`, `setup.install.finished` `{aborted}`. Установка клиента прерывается, когда закрывается его поток событий. Сервис `agent` (агент хоста) требует запущенного сервера агентов (иначе 422) и прав машины; на хост передаётся пакет RPM `dno-agent` из состава ядра и ставится dnf (без репозитория - `rpm -U`); пакет той же или новее версии не переставляется, более старый обновляется, регистрация - тикетом этого хоста, проверка - первый отчёт агента до 30 с.

## Мониторинг ресурсов (этап H)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /monitor` | | `{"pools": [{key, title, stats: {label, max_workers, active, pending, submitted, completed, failed, cancelled, total_tasks, limit_unit?}, tasks: [{task_id, label, target, source, state, duration}]}], "threads", "thread_breakdown", "source_labels", "thumbnails": метрики фасада миниатюр (с лимитами и `backends`), "thumbnail_sources", "veyon": {relevant, connections, status?, limit?, stats?: {pid, rss_mb, commit_mb, threads, handles, webapi_established, webapi_close_wait}}}`; сведения о процессе Veyon обновляются в фоне не чаще раза в 5 с |
| `POST /monitor/veyon-restart` | | `{"ok", "error"}`: перезапуск локальной службы Veyon (запрос прав - на машине ядра) |

## Веб-сервер управления (этап H)

Веб-сервер работает с данными своего ядра (служба, ядро администратора или ядро программы пользователя). Если порт занят, запуск не удаётся: `status.error` называет владельца, `status.conflict` - `{kind: dno-web | dno-node | other | "", storage, user, service, pid, process, text, port}`, `status.suggested_port` - ближайший свободный порт (считается при каждом показе, 0 - нет). Порт меняет человек (`PUT /web/settings {port}`, затем `POST /web/start`). Сведения для соседних ядер: `GET /api/instance` на порту веб-сервера (только с loopback, без входа) - `{app: "dno-tool", role: "web", storage, service, user}`.

Сервер браузера работает в процессе ядра на своём порту (параметры - раздел `web` файла config.conf, пользователи - таблица `web_users` с хэшем пароля); маршруты ниже - API ядра для окна.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /web` | | `{"settings": раздел web (пароли - маска «********» или пусто), "status": {running, starting, url, error, conflict, suggested_port}, "default_names": имена и адреса машины для сертификата}` |
| `PUT /web/settings` | поля раздела `web`: `enabled`, `host`, `port`, `public_url`, `tls_mode` (off, generated, custom), `tls_cert_path`, `tls_key_path`, `tls_names`, `rfb_thread_count`, `job_ttl_minutes`, `users` [{username, password}], `ldap` {...} | как `GET /web`; маска пароля оставляет прежний, неизвестные поля раздела сохраняются; порт приёма нод - 422; сессии браузера с изменённой учётной записью отзываются |
| `POST /web/start`, `/web/stop`, `/web/restart` | | `{"ok", "status"}`; запуск ждёт сервер до 30 с; без пользователей и LDAP запуск - отказ с причиной в `status.error` |
| `POST /web/tls/inspect` | `{"mode", "cert_path"?, "key_path"?}` | `{"ok", "message", "expired"?, "not_after"? (Unix-время), "names"?, "fingerprint"?, "cert_path"}` |
| `POST /web/tls/generate` | `{"names": "имена через пробел, запятую или новую строку"}` | как `inspect` для выпущенного сертификата (ECDSA P-256, 825 дней, `<каталог данных>/web-tls/`) |
| `POST /web/ldap/check` | `{"ldap": {...}, "username", "password"}` | `{"ok", "message"}`; настройки из окна без сохранения, маска пароля служебной записи - сохранённый |
| `POST /web/viewer-link` | `{"iid", "view"?}` | `{"url"}` - одноразовая ссылка (60 с) `<адрес сервера>/api/session/ticket/<билет>`: вход от имени первого локального пользователя веб-доступа и переход на `/vnc.html?iid=&backend=krfb&view=0` (`view=1` - просмотр) `&name=<адрес хоста>` («Открыть в браузере»); нет локальных пользователей или сервер не запущен - 422, нет хоста - 404 |

Событие `web.state` - `{running, starting, url, error, conflict, suggested_port}` при каждом изменении.

Браузер (порт веб-сервера): `POST /api/login` {username, password} - cookie сессии `dno_session`; `POST /api/logout`; `GET /api/session` - {username}; `GET /api/session/ticket/{билет}` - вход по ссылке `/web/viewer-link` (303 на страницу билета с cookie; устаревший, использованный билет или сменившийся пароль - 303 на `/login.html`); `GET /api/version`. Изменяющие запросы - с заголовком `X-Dno-Request: 1` и своим Origin. Файлы интерфейса до входа: только `login.html`, `login.js`, `favicon.ico`. Ошибка - `{"detail": "текст"}` (ошибка проверки тела - 422 со списком `{"detail": [{msg, ...}]}`). Хост браузер знает только по `iid`: адрес, порт и учётные данные остаются в ядре.

| Группа | Маршруты |
|---|---|
| Деревья и выбор | `GET /api/hosts` (у хоста только iid, name, host), `GET /api/commands`, `GET`/`POST /api/session/hosts` {hosts: [iid]} - выбор переживает обновление страницы |
| Статусы и вид | `POST /api/hosts/probe` {iids, thumbnail?} - SSE `{iid, online, ...}` и `event: done`; `GET /api/thumbnail/{iid}?width=&height=`, `GET /api/icon/{iid}`, `GET /api/icon-set`, `GET /api/veyon/icon-set`, `GET /api/tools/icons`, `GET /api/veyon/status`, `GET /api/host_info/{iid}`; WebSocket `/ws/live` - статусы выбранных хостов: страница шлёт `{"type": "status", "iids"}` и `{"type": "ping"}`, ответы `{"type": "status", "items": [{iid, online}], "full"}`, `{"type": "hosts"}` (дерево изменилось), `{"type": "pong"}`; нет сессии, выход или смена пароля - закрытие 4401; `POST /api/hosts/probe` (SSE) - для миниатюр |
| Экран | `GET /api/vnc/available`, `/api/krfb/available`, `/api/veyon/available` (?iid=), `GET /api/vnc/password`, `/api/krfb/password` (?iid=); WebSocket `/ws/vnc/{iid}?mode=` (vnc, krfb или veyon; подпротокол binary, мост RFB) |
| Функции | `POST /api/veyon/feature` {iid, feature, arguments?} - функции `POST /features/run`; `POST /api/host/power` {iid, action: reboot, powerdown, logoff} |
| Задания | WebSocket `/ws/execute` (`{"action": "execute", task_iid, hosts, params, uploads?}`, повтор `?job_id=&last_seq=`); `GET /api/jobs/active`, `/api/jobs/recent`, `GET /api/jobs/{id}/events?since=`, `POST /api/jobs/{id}/abort` (чужое задание - 403); `POST /api/task-uploads?task_iid=&key=&filename=` (тело - файл), `DELETE /api/task-uploads/{token}`; `POST /api/tools/command-highlight` {commands: [{text, type}]} |
| Терминал | WebSocket `/ws/terminal/{iid}?cols=&rows=`: бинарные кадры ввода и вывода, `{"type": "resize", cols, rows}`, итог `{"type": "closed", "error"?}`; коды закрытия 4401 - нет сессии, 4403 - не HTTPS, 4404 - нет хоста, 4429 - лимит терминалов |
| Файлы | Только HTTPS, этот же компьютер или заданный `public_url` (иначе 403). `GET /api/tools/files/{iid}/list?path=` - {path, parent, truncated, entries: [{name, type: dir, file, link, other, size, modified}]} (пустой путь - домашний каталог); `GET .../stat?path=` - {exists, type?, size?}; `POST .../mkdir` {path}, `POST .../rename` {source, destination} (существующая цель - 409); `POST .../delete` {paths} - {removed, errors}; `POST .../upload?directory=&name=&replace=` (тело - содержимое, запись во временный файл и публикация целиком) - {success, size, path}; `POST .../download-ticket` {path} - {ticket}; `GET /api/tools/files/download/{ticket}` - файл (билет одноразовый, 60 с). До 4 передач и 16 SSH-соединений (простой 60 с) |
| Карточка устройства | `POST /api/tools/device-info/{iid}` {profile: brief, full} - SSE `start` {request_id, name, expected}, `progress`, `category`, `done` (снимок с подписями состояний) или `error`; отключение браузера отменяет сбор; до 4 сборов. `GET /api/tools/device-info/report/{request_id}?format=&category=` (txt, json, csv или tsv) - отчёт по снимку своего пользователя (30 мин) |
| Сканер | `GET /api/tools/scanner/config` - порты, потоки, ожидание и способ пинга из настроек сканера, интерфейс и сеть сервера; `POST /api/tools/scanner/run` {target, mode: icmp, tcp, icmp_tcp, ports, threads, timeout, ping_backend, resolve_names, resolve_mac, classify_enabled, use_port_signatures, udp_probes} - SSE `start`, `phase`, `host`, `done` {status, error}; один запуск за раз (409). `POST /api/tools/scanner/import` {scan_id, hosts, folder} - {added, skipped, errors, devices, existing, folder, message}: папка верхнего уровня создаётся при отсутствии, хост с тем же адресом не добавляется и не переносится, итоги скана - только своего пользователя (30 мин) |
| Сервер | `POST /api/tools/ping` {target (IPv4 или имя), timeout} - одна проба ICMP; `GET /api/tools/resources` - CPU, память, пулы и задачи ядра, миниатюры, Veyon; `POST /api/tools/veyon/restart` - только если ядро запущено с правами администратора (иначе 409) |
| Задания агентов | `GET /api/tools/agent-jobs/runs` - {items: запуски `GET /agents/runs` с полем hosts (полные пути хостов «Папка / Имя» по алфавиту), now (время ядра)}; `GET /api/tools/agent-jobs/runs/{run_id}` - запуск `GET /agents/runs/{id}` (у заданий ещё `host_path`) и now; `GET /api/tools/agent-jobs/jobs/{job_id}/output?since=` - {seq, text, truncated, status}; `POST /api/tools/agent-jobs/runs/{run_id}/cancel` - {cancelled}; `POST /api/tools/agent-jobs/runs/{run_id}/retry` {only_failed} - новый запуск на тех же агентах {run_id, started, skipped}; `GET /api/tools/agent-jobs/schedules` - {items: `GET /agents/schedules` (у хостов ещё `path`), now}; `POST /api/tools/agent-jobs/schedules/{id}/run` - как `POST /agents/schedules/{id}/run`; `POST /api/tools/agent-jobs/schedules/{id}/enabled` {enabled} - запись расписания. Новые запуски, расписания и разрешение выполнять задачи - только в программе |
| Камеры | `GET /api/tools/cameras` - {cameras: [{iid, name, address, cabinet, host, endpoint}]}; `GET /api/tools/cameras/state` - {ready, records: [{iid, status, online, active, elapsed}]}; `POST /api/tools/cameras/recording` {action: start, stop_all, iids} - то же и results [{iid, success, message?}]; `POST /api/tools/cameras/preview` {iids, до 16} - SSE `state` {iid, message} и `frame` {iid, jpeg (base64)} |

## Ноды (этап H)

Ноды работают с данными своего ядра в обоих режимах. Занятый порт сервера ноды - как у веб-сервера: `server.conflict`, `server.suggested_port` в `GET /nodes`, `PUT /nodes/settings` и событии `nodes.server`; смена порта - `PUT /nodes/settings {listen_port, listen_enabled: true}`. `GET /api/node/instance` на порту ноды (только с loopback) - `{app: "dno-tool", role: "node", storage, service, user}`.

Параметры ноды - раздел `nodes` файла config.conf (`core/nodes/config.py`: `private_key`, `access_secret` защищены `core.secrets`), записи удалённых нод - таблица `nodes` (`core/nodes/tables.py`, `secret` защищён). Хост ноды - те же поля схемы, что у своих хостов (`credential_iid`). Сервер ноды запускается при старте ядра, если `nodes.listen_enabled` (переменная `DNO_NO_NODE_SERVER=1` отключает автозапуск: тесты, снимки).

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /nodes` | | `{"settings": {listen_enabled, listen_port, show_in_tree, poll_interval_sec}, "server": {running, port, error, conflict, suggested_port}, "fingerprint", "master": {supported, loaded}, "banned", "load_error", "nodes": [{iid, name, host, port, fingerprint, autoconnect, has_secret, diagnostics}]}` |
| `PUT /nodes/settings` | `{listen_enabled?, listen_port?, show_in_tree?, restart?}` | как `GET /nodes`; смена приёма или порта перезапускает сервер ноды (`restart: true` - и без изменений, «Применить настройки сервера»); порт веб-сервера - 422 |
| `POST /nodes/server/{start,stop,restart}` | | `{"ok", "server"}` |
| `GET /nodes/access-key`, `POST /nodes/access-key/regenerate` | | `{"access_key", "fingerprint"}`; новый ключ отзывает сессии и ссылки экрана, выданные по старому |
| `POST /nodes/master-key` | `{"text"}` | `{"ok", "message"}` - служебный ключ в памяти ядра до выхода; `DELETE /nodes/master-key` - забыть |
| `POST /nodes/ban/lift` | `{"text"?}` | `{"ok", "message"}` - снять блокировку копии ключом из текста или загруженным |
| `POST /nodes/probe-master` | `{"host", "port"}` | `{"ok", "message", "pubkey"}` - подключение мастер-ключом без ключа доступа |
| `POST /nodes` | `{"name", "host", "port", "access_key"?, "pubkey"?}` | `{"ok", "message", "node"}` |
| `PUT /nodes/{iid}` | `{name?, host?, port?, access_key?, autoconnect?}` | `{"ok", "message"}` |
| `DELETE /nodes/{iid}` | | `{"ok", "message"}` |
| `POST /nodes/{iid}/check` | | `{"ok", "message", "info": {name, version, fingerprint, capabilities, thumbnail_backends}, "diagnostics"}` - рукопожатие без сохранения токена |
| `POST /nodes/{iid}/{block,unblock,wipe}` | | `{"ok", "message"}` - служебные команды удалённой ноде (снять блокировку - только мастер-ключом) |

События: `nodes.changed` {type, iid?} (added, updated, deleted, listen_settings {port, enabled}, show_in_tree {show}, access_key_regenerated, master_key, ban); `nodes.server` {running, port, error, conflict, suggested_port}.

Подключения к удалённым нодам (оператор, `core/nodes/client.py`): по потоку на включённую запись при показе нод в дереве; обрыв - переподключение через 2, 4, 8, 16, 30 с.

Хост удалённой ноды в API оператора - составной идентификатор `<iid хоста>@<iid ноды>` (`protocol.hosts.node_host_ref`). Его принимают обычные маршруты: `PUT /subscriptions/status` и `/subscriptions/thumbnails` (подписку передаёт ноде ядро, объединяя клиентов), `POST /jobs` (хосты ноды выполняет одно задание на ноде, события `job.*` те же; связь с нодой потеряна дольше 2 минут - итог «Связь с нодой потеряна»), `POST /jobs/{id}/input`, `POST /features/run`, `POST /hosts/{iid}/info/request` (поля - выбор клиента), `GET|POST /hosts/{iid}/device-info` и `POST /device-info/{request_id}/release` (карточку собирает нода, владелец снимка - имя записи ноды, готовый снимок попадает в `GET /device-info/snapshots`). Ответы приходят обычными событиями с составным iid: `status.changed` (нода недоступна - `online: null`), `thumbnail.frame`, `job.*`, `feature.result`, `host_info.updated`, `device_info.*`; `GET /status` включает статусы хостов нод.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /nodes/hosts` | | `{"nodes": [{iid, title, online, error, name, version, revision, tree}]}` - подключённые ноды и деревья их хостов (без учётных данных, iid хостов - на ноде); `title` - подпись секции (имя записи или адрес), `name` - имя, которое сообщила нода |
| `POST /nodes/{iid}/hosts` | `{"op": "update", "iid", "device"}` или `{"op": "delete", "iid"}` | ответ ноды `{ok, message, device?}`; нода не подключена - 404, другая операция - 422, нода не ответила - `{ok: false, message}` |
| `POST /hosts/{ref}/node-viewer` | `{view?}` | `{ok, url}` - `vnc.html` веб-сервера ноды с токеном `vt`; хост или нода не найдены - 404, нода недоступна - `{ok: false, error}` |

События оператора: `nodes.state` {iid, online, error, name, version}, `nodes.hosts` {iid, revision} (новое дерево, `revision` -1 - нода отключена).

Протокол нод 2 (`core/nodes/server.py`; с dno-tool не совместим - решение пользователя): TLS 1.3; сертификат ноды детерминирован из её ключа Ed25519, клиент получает его один раз, сверяет открытый ключ с ключом доступа и дальше доверяет только ему (проверка OpenSSL до любых данных). Рукопожатие `GET /api/node/hello` ({protocol: 2, pubkey, fingerprint, name, version, capabilities, thumbnail_backends}; другая версия - понятный отказ) -> `POST /api/node/challenge` -> `POST /api/node/verify` (`proof` - HMAC секрета ключа доступа, привязанный к ключу сервера, или `master_signature`), дальше `Authorization: Node <токен>` (12 ч).

Поток `WS /api/node/stream?since=` - поток событий ядра ноды от имени клиента `node:<сессия>`: `hello` {seq, hosts_revision}, `resync`, `hosts.changed` {revision}, `status.changed` {items} (только подписанные хосты), `thumbnail.frame`, `host_info.updated`, `device_info.*` (только сборы этой сессии), `job` {job_id, ...событие задания}. Клиент шлёт `{"type": "status", "iids"}` (сразу приходят уже известные статусы), `{"type": "thumbnails", "iids", "width"}`, `{"type": "job", "job_id", "since"}` (пропущенное и живые события без повторов), `{"type": "ping"}` (ответ `{"type": "pong"}`). Подписки снимаются при отключении; отзыв ключа доступа закрывает поток кодом 4403, неверный токен - 4401, переполнение - 4008.

REST ноды: `GET /api/node/hosts` ({revision, tree}), `POST /api/node/hosts` (add, update, delete), `POST /api/node/execute` -> {job_id}, `/api/node/execute/{id}/abort`, `/input`, `POST /api/node/veyon`, `GET /api/node/host_info/{iid}?fields=`, `GET|POST /api/node/device-info/{iid}` (кэш и адрес SSH; запуск сбора {profile, names} -> {request_id, snapshot}), `POST /api/node/device-info/{request_id}/release`, `GET /api/node/vnc/{iid}?view=` (адрес `vnc.html` веб-сервера ноды с токеном `vt` этого хоста на 15 минут), `GET /api/node/vnc/{iid}/params` ({name, host, port, password} для окна VNC оператора), `POST /api/node/vnc/{iid}/screens` ({width, height} -> {screens}), WebSocket `/api/node/vnc/{iid}/tunnel` (поток RFB к серверу VNC хоста, коды закрытия как у `/hosts/{iid}/vnc/tunnel`; отзыв ключа доступа закрывает туннели сессии кодом 4403), `/api/node/killswitch` ({"confirm": "WIPE"}), `/api/node/block`, `/api/node/unblock` (только сессия мастер-ключа). Тело запроса - до 2 МиБ, строгие схемы `core/nodes/models.py`. Заблокированная копия отказывает в командах, функциях, вводе, параметрах VNC и мониторах (403), туннель VNC закрывает кодом 4403.

Веб-сервер и токен `vt`: `vnc.html?iid=&vt=` открывается без входа и ставит cookie зрителя `dno_viewer` (только файлы страницы экрана); `/api/vnc|krfb|veyon/available`, `/api/vnc|krfb/password`, `/api/host/power`, `/api/veyon/feature` и `/ws/vnc/{iid}` принимают `?vt=` вместо сессии - только для хоста токена.

## Агенты хостов

Агент хоста (`core/agents/`) - скрипт Python 3.8 только со стандартной библиотекой и служба `dno-agent.service` на хосте. Он сам раз в такт (`agents.interval_sec`, по умолчанию 60 с) присылает ядру отчёт только с признаками машины (имя, версия, интерфейсы с MAC и адресами). Ядро помнит время последней связи и, если у привязки отмечено `update_host` (вкладка «Агент» свойств хоста; привязка тикетом мастера включает её и `allow_jobs`, ручная - нет), обновляет по отчёту адрес и MAC записи хоста. Сервер агентов - объект системного runtime, как веб и ноды: tenant службы видит его состояние, запись (все маршруты записи `/agents*`) и чтение `GET /agents/enroll-key`, `GET /agents/script`, `GET /agents/package` - только с правами машины (403). Занятый порт - `server.conflict`, `server.suggested_port`, как у веб-сервера. Автозапуск по `agents.listen_enabled` отключает `DNO_NO_AGENT_SERVER=1`.

Параметры - раздел `agents` config.conf (машинный, `core/agents/config.py`): `listen_enabled` (false), `listen_port` (8802), `interval_sec` (10..3600), `public_address` (адрес ядра для агентов; пусто - мастер берёт адрес, по которому подключился к хосту, ключ ручной установки - адреса машины); секреты `private_key` (ключ Ed25519 сертификата сервера) и `enroll_secret` защищены `core.secrets`. Записи - таблицы `agents` (`host_iid` UNIQUE, ON DELETE SET NULL; `state` pending, approved, rejected; хэш токена `sha256$`) и `agent_interfaces` (`core/agents/tables.py`; `update_host` - отметка привязки, сбрасывается при отвязке и новой привязке, `last_seen` - последняя связь).

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /agents` | | `{"settings": {listen_enabled, listen_port, interval_sec, public_address}, "server": {running, port, error, conflict, suggested_port}, "fingerprint" (SHA-256 сертификата), "load_error", "now", "items": [{agent_id, state, origin, host_iid, host_name, host_address, hostname, version, outdated, update_host, allow_jobs, address, route_mac, interfaces: [{name, mac, address}], last_seen, online, note, host_removed, suggestions?: [{iid, name, host, reason: mac|address|name}]}]}`; `online` - отчёт не старше трёх тактов, `suggestions` - у неодобренных: хосты без агента с тем же MAC, адресом, именем |
| `GET /agents/by-host` | | `{"items": {iid хоста: {agent_id, online, last_seen, version}}}` |
| `PATCH /agents/settings` | ключи раздела | как `GET /agents`; неизвестный ключ или неверное значение - 422, порт веб-сервера или нод - 422; смена приёма или порта перезапускает сервер (выключение останавливает) |
| `POST /agents/server/{start,stop,restart}` | | `{"ok", "server"}` |
| `GET /agents/enroll-key`, `POST /agents/enroll-key/regenerate` | | `{"enroll_key", "addresses", "port", "fingerprint"}`: ключ ручной установки `dnoagent1.<base64url JSON {a: адреса, p: порт, f: отпечаток, s: секрет}>`; новый ключ отменяет прежний для новых регистраций |
| `GET /agents/script` | | `{"script", "script_hash", "unit", ...enroll-key}`: готовый скрипт агента (команды сбора встроены) и юнит пакета |
| `GET /agents/package` | | `{"file_name", "data"}`: пакет RPM `dno-agent-<версия>-1.noarch.rpm` из состава ядра (тот же ставит мастер), `data` - base64 |
| `POST /agents/tickets` | `{"host_iid"}` | `{"ticket", "expires_in", "command", "addresses", "port", "fingerprint"}`: одноразовый тикет на 15 минут; агент, зарегистрированный им, сразу привязан к хосту |
| `POST /agents/{id}/approve` | `{"host_iid"}` или `{"create_host": {"name", "folder": [имена]}}`, `replace?` | `{"agent_id", "host_iid"}`; у хоста уже есть агент - 409 `agent_host_taken` (`replace: true` переводит прежнего в ожидающие) |
| `PATCH /agents/{id}` | `{"update_host"?: bool, "allow_jobs"?: bool}` | `{"ok"}`: `update_host` - агент обновляет адрес и MAC записи своего хоста, `allow_jobs` - агент выполняет задачи оператора (выключено по умолчанию, сбрасывается при отвязке); включить можно только у привязанного агента (422), другие поля - 422 |
| `GET /agents/runs` | | `{"items": [{run_id, task_iid, task_name, author, schedule_id, created, state: queued|running|done|failed|cancelled, total, counts: {статус: число}}]}` - запуски задач на агентах, новые выше, последние 200 и все более старые с активными заданиями; `schedule_id` - расписание, создавшее запуск (иначе null), автор такого запуска - «по расписанию» или «по расписанию (вручную)» |
| `POST /agents/runs` | `{"task_iid", "agent_ids": [...], "params"?: {"param1": "..."}, "wait_min"?: 0..1440}` | `{"run_id", "started", "skipped": [{agent_id, host_name, reason}]}`: задача из редактора задач; значения всех `param1..N` обязательны (пустое - 422 со списком), параметр `file:...` и шаги не SSH агентам не подходят (422); берутся только агенты с `allow_jobs`; `wait_min` - сколько минут задание ждёт агента в очереди (0 или пропущенное поле при создании - без ограничения) |
| `GET /agents/schedules` | | `{"items": [{schedule_id, task_iid, task_name, enabled, kind: once|interval|weekly, run_at, every_min, at_time: "HH:MM", weekdays: [1..7], wait_min, host_iids, hosts: [{iid, name}], params, next_run, last_run_id, last_run, last_state, last_error, last_skipped, created}], "now"}` - запланированные задачи: один раз (`run_at`), через интервал (`every_min`, от 5 минут до 30 суток, отсчёт от правки) или по дням недели (`at_time` по времени компьютера ядра, `weekdays`: 1 - понедельник); `next_run` - следующий срок (0 - выключено), `task_name` пусто - задачи нет |
| `POST /agents/schedules` | `{"task_iid", "host_iids", "params"?, "kind", "run_at" | "every_min" | "at_time" и "weekdays", "wait_min"?, "enabled"?}` | запись как в списке; параметры проверяются, как у запуска; время `once` в прошлом - 422; неизвестное поле - 422 |
| `PATCH /agents/schedules/{id}` | те же поля, любые | запись; смена правила или включение отсчитывают сроки заново |
| `DELETE /agents/schedules/{id}` | | `{"ok"}`: запуски расписания остаются |
| `POST /agents/schedules/{id}/run` | | как `POST /agents/runs`: запуск на агентах хостов расписания сейчас, сроки не меняются (запланированное один раз выполняется и удаляется) |
| `GET /agents/runs/{id}` | | запуск: `{run_id, task_name, steps, state, counts, jobs: [{job_id, agent_id, host_iid, host_name, status: queued|sent|running|done|failed|error|cancelled|expired, exit_code, error, created, started, finished, truncated, expires, deadline_issue}]}`. Поле `expires` задаёт срок получения в секундах Unix, 0 означает отсутствие ограничения. Поле `deadline_issue` содержит `clock_skew` при преждевременном отказе агента по времени, `expired` при истечении срока, иначе пустую строку |
| `GET /agents/jobs/{job_id}/output?since=N` | | `{"seq", "text", "truncated", "status"}`: порции вывода после номера `since` (клиент дочитывает по `seq`); хранится первый мегабайт |
| `PATCH /agents/runs/{id}/hosts` | `{"add"?: [agent_id], "remove"?: [job_id]}` | `{"added", "removed", "skipped": [{agent_id, host_name, reason}]}`: правка хостов запуска; новые хосты получают те же шаги в очередь, убранное выполняющееся задание агент прерывает (на следующую порцию вывода ядро отвечает 404); агент, уже стоящий в запуске, пропускается; убрать все хосты нельзя (422, для этого - удаление запуска), чужое задание - 404 |
| `POST /agents/runs/{id}/cancel` | | `{"cancelled": число}`: невзятые задания снимаются, выполняемые прерываются при следующей порции вывода |
| `POST /agents/runs/{id}/retry` | `{"only_failed"?: true}` | как `POST /agents/runs`: новый запуск тех же шагов на агентах с неудачей |
| `DELETE /agents/runs/{id}` | | `{"ok"}`: запуск и вывод удаляются (идущий - 422); завершённые старше 30 дней убираются сами |
| `POST /agents/{id}/unbind` | | `{"ok"}`: отвязать от хоста, агент снова ждёт одобрения (вкладка «Агент» свойств хоста) |
| `POST /agents/{id}/reject` | | `{"ok"}`: отчёты принимаются, базу не меняют |
| `POST /agents/{id}/uninstall` | | `{"ok"}`: удаление агента с хоста по SSH (учётные данные хоста), затем запись забывается |
| `DELETE /agents/{id}` | | `{"ok"}`: запись удалена, токен агента перестаёт действовать (401) |

Задания агентов (`core/agents/jobs.py`): задание получает только агент с `allow_jobs`, в ответе на отчёт (`jobs`, не больше одного; такт такого агента не больше 10 с). Ядро подписывает его ключом Ed25519 сервера агентов: сообщение `dno-job1\n<agent_id>\n<job_id>\n<срок>\n<таймаут>\n<sha256 шагов>`, шаги склеены через NUL; агент проверяет подпись открытым ключом из закреплённого сертификата, срок выданной копии и номер агента, и только потом запускает шаги по одному от root (`sh -c`, остановка на первой ошибке). Итог и вывод - `POST /api/agent/v1/jobs/{job_id}` `{seq, output, done, code?, error?}`, ответ `{cancel}`; повтор порции (`seq`) отбрасывается, вывод до 1 МиБ на задание. Задание без вестей от агента 3 минуты - `error`. Таблицы `agent_runs`, `agent_run_steps`, `agent_jobs`, `agent_job_output`.

Встроенная задача **Обновить агент** имеет зарезервированный `task_iid: "system:agent-update"` в запросах запуска и расписания. Параметров нет. Для неё `agent_schedules.task_iid` хранит NULL, пользовательская задача не требуется. Запуск фиксирует версию и хеш скрипта из поставки ядра. Повтор и новый запуск расписания берут текущую поставку. Совпадение обоих полей в свежем отчёте завершает задание без установки. В остальных случаях подписанный шаг содержит SHA-256 RPM и адрес получения пакета с номером задания. Для обновления `steps` в отчёте содержит описание операции. Вывод скрывает эхо скрипта установки, сохраняя ошибки RPM. Завершающая порция с отдельным `seq` показывает результат и подтверждённую версию, если установка успешна. Код 0 шага оставляет статус `running`, до отчёта с ожидаемыми версией и хешем следующие задания агенту не выдаются. Ошибка RPM или отсутствие подтверждения в течение трёх минут дают `error`. Отмена после начала установки не прерывает транзакцию RPM.

У запуска и расписания `wait_min=0` по умолчанию. В этом режиме очередь хранит задание до получения или отмены. Пропущенный во время простоя срок расписания обрабатывается при запуске ядра, из нескольких сроков берётся только последний. В протоколе агента v1 каждая выдача бессрочного задания получает отдельный срок для подписанной копии. Он отсчитывается на 15 минут от текущего времени ядра или более позднего времени отчёта агента (`seq` в миллисекундах), максимум на сутки от времени ядра. При повторной выдаче копия подписывается заново. Для положительного `wait_min` срок фиксируется при постановке задания и совпадает со сроком в подписанной копии.

Запланированные задачи (`core/agents/schedules.py`, таблицы `agent_schedules`, `agent_schedule_hosts`, `agent_schedule_params`; удаление задачи удаляет расписание, удаление хоста убирает его из расписания): поток `agents-tick` раз в секунду создаёт запуск в срок. Агент хоста берётся в момент запуска; хост без агента или с незавершённым заданием прежнего запуска этого расписания пропускается (`last_skipped`). Задание ждёт агента `wait_min` минут от срока; при положительном значении на столько же может опоздать сам запуск, если ядро в срок не работало, пропущенный дольше срок не выполняется (`last_error`). Запланированное один раз после запуска удаляется (остаётся запуск), пропущенное - выключается с причиной.

События: `agents.jobs` {run_ids} (пачкой раз в секунду), `agents.schedules` {schedule_ids} (правка, удаление и запуск расписаний), `agents.changed` {agent_ids} (раз в секунду пачкой: регистрация, привязка, состояние, версия, переход на связь и обратно, не на каждый отчёт); `agents.server` {running, port, error, conflict, suggested_port}. Правка записи хоста агентом - обычное `hosts.changed`.

Протокол агента (`core/agents/server.py`, HTTPS на `0.0.0.0:agents.listen_port`): сертификат детерминирован из ключа Ed25519 (`core.nodes.transport`), агент сверяет SHA-256 сертификата с закреплённым до отправки данных. Тело до 8 МиБ, ошибки `{"error": {code, message}}`.
- `GET /api/agent/v1/hello` - `{protocol, version}`.
- `GET /api/agent/v1/jobs/{job_id}/package` с `Authorization: Agent <agent_id>:<token>` возвращает `{"rpm": "<base64>"}` и переводит задание обновления в `running`. Доступ только привязанному получателю активного задания с `allow_jobs`. При смене пакета ядра требуется новый запуск.
- `POST /api/agent/v1/enroll` `{ticket | enroll_secret, identity, protocol}` -> `{agent_id, token, config: {interval_sec}}`; без тикета или секрета - 401. `identity`: `machine_id`, `product_uuid` (DMI, мусорные значения отбрасываются), `hostname`, `version`, `script_hash`, `interfaces` [{name, mac, addresses}], `route_mac`.
- `POST /api/agent/v1/report` с `Authorization: Agent <agent_id>:<token>`, `{seq (мс, строго растёт), identity}` -> `{state, interval_sec, reassign?: {agent_id, token}}`; повтор или старый `seq` - 409, чаще половины такта - 429 с `Retry-After`, неизвестный агент или токен - 401.

Дубли: один агент на хост; повторная установка на тот же хост (тикет) берёт прежнюю запись (по хосту, затем по `product_uuid`/`machine_id`); копия машины (тот же токен, другие `product_uuid` или `machine_id`) получает новую запись в ожидающих и `reassign`, прежняя запись не меняется; удаление хоста переводит агента в ожидающие. Правка записи хоста (только при `update_host` привязки): `host` меняется, только если это IP, которого больше нет среди адресов агента, отправитель - один из адресов агента (без NAT) и адрес не занят другим хостом (иначе примечание агента); имя DNS в `host` и `name` не трогаются; MAC берётся у интерфейса адреса отправителя.

## Карта сети (этап F)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /topology/settings` | | `{"topology_threads", "topology_trace_threads", "topology_node_names"}`: размеры пулов скана из раздела `network` (повреждённые - по умолчанию 32 и 8) и подписи узлов из таблицы `topology_names`; остальные параметры карты (`topology_*`: подсети, режим, порты, таймауты, раскладка, стили) хранит клиент у пользователя (`[ui.settings]`), скан получает их в теле запроса |
| `PUT /topology/settings` | изменённые поля из `topology_threads` (1..128), `topology_trace_threads` (1..32), `topology_node_names` | все три поля; любое другое поле или значение вне диапазона - 422, запись не выполняется |
| `POST /topology/scans` | заголовок `X-Client-Id`; `{scan_id?, networks, known_networks?, ping_workers, trace_workers, max_hops, traceroute_timeout, trace_retries, scan_found_subnets, trace_exact_routes, discovery_mode, tcp_ports}` | 202 `{"scan_id"}`; неверные подсети или параметры - 422, скан клиента уже идёт или нет потока событий - 409 |
| `POST /topology/scans/{id}/cancel` | | `{"cancelled"}`; отмена доходит до дочерних процессов ping и tracert |
| `POST /topology/traces` | заголовок `X-Client-Id`; `{trace_id?, host, max_hops, traceroute_timeout, trace_retries}` | 202 `{"trace_id"}`; итог - событие `topology.trace` |
| `POST /topology/traces/{id}/cancel` | | `{"cancelled"}` |

`topology.batch` {client_id, scan_id, items} - события скана по порядку, раз в 50 мс, до 512 в пачке: `status {text}`, `progress {current, total}`, `phase {phase}` (ping, trace, identify, dns, idle), `host {network, ip, hostname}`, `route {network, ip, route, shared}` (`route` - измерение: destination, source, method, started_at, hops [{hop, ip, hostname, terminal}], reached, reason, measurement_id, attempts, provenance, diagnostic, run_id), `probe {ip, alive, device?}`, `name {ip, name, device}`, `device {ip, device}` (`device` - {type, known, reason, icon, hostname, mac, ttl, open_ports, probes}: классификатор остаётся в ядре и пересчитывает тип при новом имени), `error {message}`, затем `phase idle` и `finished`. `topology.trace` {client_id, trace_id, host, route}. Сканы и трассировки клиента отменяются с его потоком событий.

## Камеры ЕЦХД (этап G)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /cameras` | | `{"settings", "load_error", "state"}`: параметры раздела `camera` и камеры из таблицы `cameras`: `cameras` (дерево объектом), `camera_ids` (`{"адрес::кабинет::камера": iid}`), `camera_credentials` (`{iid камеры: iid учётных данных}`; нет ссылки - учётные данные камер по умолчанию), `camera_tree` - то же дерево упорядоченным списком `[[адрес, [[кабинет, [[камера, адрес потока]]]]]]`. Адрес потока - `узел[:порт][/путь]` (RTSP, порт 554) или URL `rtsp://`, `rtsps://`, `http://`, `https://` (MJPEG, HLS), `rtmp://` без логина и пароля. Сами учётные данные камер - `GET/PUT /credentials?scope=cameras` |
| `PUT /cameras/settings` | `{"settings"}` (дерево - `camera_tree`, идентификаторы - `camera_ids`, ссылки - `camera_credentials`) | как `GET /cameras` без `state`; проверка ядра (`normalize_camera_config`) - 422 с причиной, ссылка не на учётные данные камер - 422 «Учётные данные не найдены», ошибка загрузки раздела блокирует запись. Камера без iid в `camera_ids` сохраняет прежний (по адресу, кабинету и имени), новая получает новый. Удаление учётных данных камер очищает ссылки камер (ON DELETE SET NULL) |
| `POST /cameras/{iid}/start` | | `state`; уже идёт, лимит одновременных записей, камера недоступна или учётные данные не найдены - 422 |
| `POST /cameras/{iid}/stop`, `POST /cameras/stop_all` | | `state` |
| `GET /cameras/{iid}/stream` | | `{"url", "caption"}`: адрес потока с учётными данными для просмотра и внешнего плеера |
| `GET /cameras/{iid}/record_dir` | | `{"path"}`: каталог текущего файла или куда пойдёт запись |
| `POST /cameras/recordings` | `{"iids"}` | `{"recordings": [{file, caption, started}]}`: завершённые файлы с начала работы ядра |
| `POST /cameras/probe` | заголовок `X-Client-Id`; `{name, ip_address, credential_iid, default_iid?, timeout}` (учётные данные камер; без `default_iid` - сохранённые по умолчанию) | 202 `{"probe_id"}`; итог - событие `cameras.probe` |
| `POST /cameras/probe/{id}/cancel` | | `{"cancelled"}` |
| `POST /cameras/discover` | заголовок `X-Client-Id`; `{discover_id?, cameras: [{iid, ip_address, credential_iid}], default_iid?, timeout?}` (`iid` - ключ строки окна, `discover_id` - 32 hex, задаёт окно; учётные данные как у `probe`; `timeout` 1..30 с на запрос, по умолчанию 5) | 202 `{"discover_id"}`; итог камеры - событие `cameras.discover`, конец - `cameras.discover_done` |
| `POST /cameras/discover/{id}/cancel` | | `{"cancelled"}` |
| `POST /cameras/preview_path` | `{output, path_mask, file_mask}` | `{"path", "error"}`: пример пути записи по несохранённым шаблонам |
| `GET /cameras/hardware` | | `{"gpu", "cpu"}`: названия для подписей способа декодирования |

`state`: `{"records": [{iid, address, cabinet, camera, caption, ip_address, credential_error, status (idle, starting, recording, stopping, reconnecting, error), online, active, recording, removed, path, size, error, elapsed}], "notice"}`. Событие `cameras.state` (то же) - при изменении, во время записи раз в секунду; `cameras.probe` `{client_id, probe_id, iid, ok, message}`; `cameras.discover` `{client_id, discover_id, iid, status, address, vendor, message}` (`status`: `found` - адрес найден (`address` - для колонки «Адрес потока»), `unchanged` - работает текущий, `auth` - вход отклонён или нужен (перебор камеры остановлен сразу: камеры блокируют вход после нескольких ошибок), `credentials` - учётные данные не найдены, `unreachable`, `not_found`, `error`); `cameras.discover_done` `{client_id, discover_id, cancelled}`. Поиск - запрос DESCRIBE по известным путям производителей (`core/cameras/discovery.py`), у адресов `http://` и `https://` - запрос GET по известным путям HTTP (`core/cameras/streams.py`), у `rtmp://` проверяется только ответ сервера; до 8 камер одновременно. Записью владеет ядро: пока идёт запись, ядро не завершается по простою.

## Медиадвижок (этап G)

| Метод и путь | Тело | Ответ |
|---|---|---|
| `POST /media/diagnostics` | заголовок `X-Client-Id`; `{"check_gpu"}` | 202 `{"run_id"}` |
| `POST /media/diagnostics/{id}/cancel` | | `{"cancelled"}` |

События (с `client_id` и `run_id`): `media.report` `{version, encoders, filters, formats}`, `media.encoder` `{codec, device, error}` (пустая ошибка - кодирование выполнено; `codec: "GPU"` - нет GPU-кодировщиков), `media.finished` `{error}`.

## Хранилище, данные инструментов, перенос (база SQLite)

Данные ядра - база `data.db` каталога данных. Схема ядра - `_CORE_SCHEMA` (`core/storage/db.py`): до первого релиза один шаг, он правится на месте (кода переноса старых раскладок базы нет), после релиза - только новые шаги. Правило хранения: параметры (одиночные значения раздела: порт, флаг, тема, список-значение) - раздел INI в `config.conf`, новый параметр схему не меняет; записи (однотипные элементы с идентичностью, на которые ссылаются или которые правят по одному) - таблицы с типизированными столбцами и внешними ключами; данные инструментов - `kv`, `host_data`, `t_<имя>_*`. Один факт - одно место: ни JSON внутри записей, ни вычисляемых копий. Секреты - поля разделов и столбцы таблиц из `core/storage/secret_fields.py` (`core/secrets.py`, ключ `core/secret.key` каталога данных, назначение поля - AAD), пароли пользователей веба - хэш `scrypt$...`. База, схема которой новее программы, открывается только для чтения (`error` в `GET /storage`). Файлы `settings.json`, `hosts.json`, `commands.json` dno-tool ядро не пишет и само не читает: их переносит «Миграция».

| Таблица | Назначение |
|---|---|
| `credentials`, `credential_defaults` | учётные данные: `iid`, `scope` (`hosts`, `cameras`), `position`, `name`, `login`, `secret` (защищён); запись по умолчанию области (удаляется вместе с записью) |
| `host_folders`, `hosts` | дерево хостов: папки (`parent_id`, `position`, `name`) и хосты (`iid`, `folder_id`, `position`, столбцы полей хоста, `credential_iid` ON DELETE SET NULL, `revision`, `updated_at`) |
| `task_folders`, `tasks`, `task_steps`, `task_params`, `task_ansible_links` | дерево задач, шаги (`type` ssh, sftp, local), параметры, связи Ansible (notify, listen); шаги, параметры и связи удаляются вместе с задачей |
| `toolbar_panels`, `toolbar_buttons` | свои панели и кнопки (`task_iid`): кнопка удаляется вместе с панелью и с задачей |
| `cameras` | камеры: `address`, `cabinet`, `name`, `rtsp_host`, `credential_iid` (область `cameras`, ON DELETE SET NULL) |
| `nodes` | записи удалённых нод: `name`, `host`, `port`, `pubkey`, `secret` (защищён), `autoconnect` |
| `web_users` | пользователи веб-сервера: `username`, `password_hash` |
| `pinger_hosts`, `scanner_ports`, `topology_names` | список пингера (`host`, `checked`, `color`), порты сканера (`port`, `enabled`), подписи узлов карты (`address`, `name`) |
| `ssh_keys` | ключи SSH ядра системных данных: `name`, `type`, `private_key` (защищён), `public_key`, `comment`, `is_default` (не больше одного), `created_at` |
| `kv`, `host_data`, `t_<имя>_*` | данные инструментов: ключ-значение, данные по хостам (удаляются вместе с хостом), свои таблицы |
| `schema`, `meta` | версии схем владельцев (`core`, `tool:<имя>`), служебные отметки |

Целостность держит база: удаление учётных данных очищает ссылки хостов и камер, удаление задачи - её кнопки, удаление хоста - его данные инструментов.

Место хранения выбирается при запуске (`core/storage/location.py`): `--service` и переносная сборка - системные (у переносной - папка программы); затем `--storage user|system`; затем явный выбор в `~/.dno-tool/config.conf` (`[core]` `storage`: `user`, `system` или путь к папке данных; путь к другой папке пока не поддерживается и не применяется); без выбора администратор - системные, иначе пользовательские (при `DNO_HOME` - пользовательские). Системные данные - только с правами администратора (`DNO_ASSUME_ADMIN=1` в тестах).

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /storage` | | `kind` (user/system), `path`, `database`, `size`, `has_data`, `error`, `user_dir`, `system_dir`, `portable` (переносная сборка Windows: выбора нет, `PUT /storage/mode` - 422), `can_use_system`, `choice` |
| `PUT /storage/mode` | `StorageMode`: `kind`, `transfer` (none, copy, replace) | `{kind, changed, report}`; при смене - событие `storage.mode_changed` и завершение ядра программы (служба не останавливается, runtime пользователя выгружается); `transfer: copy` в хранилище с данными - 409; «пользовательские» данные ядра от root - профиль клиента (`X-Client-Uid`), не `/root` |
| `POST /storage/export` | `StorageExport`: `sections` (`settings`, `hosts`, `commands`, `tools`; пусто - все), `password` (пусто - без секретов) | `{content_base64, name}` - архив `.dnodata` формата 1 (ниже); ключ TLS ядра - только с паролем и правами на параметры машины |
| `POST /storage/import/preview` | `StorageImport` (`content_base64`) | `{manifest, files}` |
| `POST /storage/import` | `StorageImport`: `content_base64`, `password`, `modes` (по разделам, `tools` - replace/skip), `resolution` | `{report}`; другой формат архива или неверный пароль экспорта - 422; поля хостов и задач вне схемы, ссылки на отсутствующие учётные данные и кнопки без задачи отбрасываются с записью в `report`; ключ TLS ядра из архива становится действующим (без прав на параметры машины пропускается, а если его нельзя сменить сейчас - 409 до записи данных), судьба ключа - строкой в `report`; затем событие `storage.reloaded` |
| `GET /storage/tools` | | `{namespaces}` |
| `GET /storage/tools/{имя}?prefix=` | | `{namespace, items}` |
| `PATCH /storage/tools/{имя}` | `ToolDataPatch`: `set` (объект), `delete` (ключи) | `{namespace, items}` |
| `DELETE /storage/tools/{имя}` | | `{deleted}` - удалены все данные инструмента: пары, данные по хостам, его таблицы и версия их схемы; событие `storage.changed` с `reloaded`; служебные имена - 404 |
| `GET\|PUT\|DELETE /storage/tools/{имя}/{ключ}` | PUT: `{value}` | `{key, value}` / `{deleted}`; нет ключа - 404; служебные имена (settings, hosts, ...) - 404 |
| `GET /storage/host-data/{имя}?key=` | | `{namespace, items: {iid: {ключ: значение}}}`; `key` - только этот ключ |
| `GET /storage/host-data/{имя}/{iid}?prefix=` | | `{namespace, iid, items}` |
| `PATCH /storage/host-data/{имя}/{iid}` | `ToolDataPatch` | `{namespace, iid, items}`; хоста нет (или хост ноды `iid@нода`) - 404 |
| `DELETE /storage/host-data/{имя}/{iid}` | | `{deleted}` - все данные инструмента у хоста |
| `GET /storage/inspect` | | `schemas` (владелец -> версия), `counts` (строк в kv, credentials, hosts, host_folders, host_data; `settings` - число разделов `config.conf`), `tools` (`namespace`, `keys`, `host_rows`, `hosts`, `schema_version`, `tables`: таблица -> строк), `read_only`, `error` |
| `GET /migration/defaults?home=` | `home` - домашний каталог клиента (нужен, когда ядро не знает пользователя клиента: служба Windows) | `source` (каталог dno-tool `~/.dno-tool` пользователя клиента, не зависит от места хранения и переносной сборки), `legacy_found`, `has_data` |
| `POST /migration/scan` | `MigrationScan`: `source` (каталог dno-tool, каталог данных или файл data.db) | `kind` (files/database), `source`, `items` (по видам: found, summary, error, file - путь файла dno-tool этого вида, пусто у базы и при отсутствии файла; окно удаляет отмеченные файлы само после переноса), `warnings`, `error` |
| `POST /migration/run` | `MigrationRun`: `source` (пусто - как у поиска, ~/.dno-tool), `modes` (settings, hosts, commands: replace/merge/missing/skip), `resolution` | `{report}`; источник - текущая база этой копии - 422 (`/migration/scan` только предупреждает в `warnings`); из файлов dno-tool учётные данные хостов и камер переходят в записи областей `hosts` и `cameras`, ссылка хоста - в `credential_iid`, свои панели - в таблицы панелей (вместе с задачами), записи нод, пользователи веба и списки окон - в свои таблицы; хосты с неверными полями пропускаются, поля хостов и задач вне схемы отбрасываются, всё с записью в отчёте; затем событие `storage.reloaded` |

Архив `.dnodata` (`core/storage/transfer.py`, `FORMAT = 1`, другие форматы не читаются) - zip:
- `manifest.json`: `format`, `version`, `created_at`, `sections`, `secrets` (есть ли секреты), `salt`, `warnings`;
- раздел `settings`: `settings.json` (параметры: раздел - объект; раздел `tls` - действующий ключ TLS ядра, в том числе встроенный, только в архиве с паролем), `credentials.json` (`{scope: {default_iid, items: [{iid, name, login, secret}]}}`), `cameras.json` (`[{iid, address, cabinet, name, rtsp_host, credential_iid?}]`), `nodes.json` (`[{iid, name, host, port, pubkey, secret, autoconnect}]`), `web_users.json` (`[{username, password_hash}]`), `lists.json` (`{pinger_hosts: [{host, checked, color}], scanner_ports: [{port, enabled}], topology_names: [{address, name}]}`), `ssh_keys.json` (`[{name, type, private_key, public_key, comment, is_default, created_at}]`, только в архиве с паролем);
- раздел `hosts`: `hosts.json` (дерево, хост - поля схемы, в том числе `credential_iid`);
- раздел `commands`: `commands.json` (дерево задач), `toolbar.json` (`[{iid, name, buttons: [{iid, name, task_iid, icon}], icon_size, show_name}]`);
- раздел `tools`: `tools/<имя>.json` (`kv`, `hosts`: iid - ключ - значение, `version`, `schema`, `rows`).

Без пароля экспорта секреты вырезаются (хэши паролей веба тоже, `ssh_keys.json` в архив не входит); с паролем они перешифровываются ключом из пароля, при импорте - ключом целевого хранилища. Импорт раздела `settings` заменяет и таблицы этого раздела (камеры, ноды, пользователи, списки; чего нет в архиве - очищается), ключи SSH ядра без `ssh_keys.json` и ключ TLS ядра без раздела `tls` не меняются. Учётные данные пишутся раньше хостов и камер, задачи - раньше панелей.

Секреты в значениях данных инструментов: запись `{"$secret": "<текст>"}` сохраняет текст защищённым, `{"$secret": true}` оставляет прежний секрет; ответы отдают вместо секрета `{"$secret": true}` (есть) или `{"$secret": false}`.

Данные хоста (`host_data`) и строки таблиц инструментов со столбцом `{host_ref}` удаляются вместе с хостом (внешний ключ на `hosts.iid`, каскад); отдельного события нет, о нём сообщает `hosts.changed`. Изменение и перенос хоста (в том числе `PUT /hosts/tree` с тем же iid) данные сохраняют. При импорте архива и копировании хранилища данные хостов, которых в цели нет, пропускаются с записью в отчёте; SQL схемы инструмента из архива выполняется только для CREATE TABLE / CREATE INDEX своих таблиц.

В ядре инструменту - `runtime.storage.tool("имя")` (`core/storage/tooldata.py`): ключ-значение, `set_secret/get_secret`, данные по хостам `tool.hosts` (`get`, `items`, `all`, `by_key`, `update`, `clear`, секреты), свои таблицы `define_tables` (имена `{t:таблица}`, ссылка на хост `{host_ref}`; `execute` меняет только свои таблицы, `query` только читает свои, `hosts` и `host_folders`), `with tool.transaction():` (одно событие), подписка на изменения (`StorageChange`, после импорта и переноса - `reloaded=True`). Клиент - `ToolData` (`client/src/core/tooldata.*`). Руководство для новых инструментов - `docs/TOOLS.md`, пример - `examples/tool_storage/`.

## Ключи SSH ядра и служба

У ядра пользовательских данных ключи - `~/.ssh` пользователя (`DNO_SSH_DIR`), ключ по умолчанию - параметр `default_key` раздела `[ssh]` в `config.conf`. У ядра системных данных - хранилище ключей ядра: таблица `ssh_keys` базы (закрытый ключ защищён `core.secrets`, назначение `ssh_keys.private_key`; экспорт - только с паролем, копирование хранилища перешифровывает), ключ по умолчанию - отметка `is_default`; путь `<данные>/keys/<имя>` - только обозначение для окон (в каталоге лежит лишь known_hosts ядра); файлы `~/.ssh` пользователя тогда читает и пишет клиент. Окно known_hosts тогда показывает и правит файл пользователя (`~/.ssh/known_hosts`), в ядро он не копируется. Без выбора - первый из id_ed25519, id_rsa, id_ecdsa.

| Метод и путь | Тело | Ответ |
|---|---|---|
| `GET /ssh/keys` | | `{ssh_dir, keys, core_store, source}` (`source`: `core_store` - хранилище ядра, `files` - каталог); у ключа `fingerprint` |
| `PUT /ssh/keys-default` | `{name}` | `{default}` - выбрать ключ по умолчанию текущего каталога ключей |
| `POST /ssh/key-info` | `{private?, public?}` | `type`, `fingerprint` (SHA256:...), `public`, `pair_match`, `encrypted`, `error` |
| `POST /ssh/keygen` | `{key_type}` | `{private, public, name, fingerprint}` без записи на диск |
| `GET /ssh/core-keys` | | `available` (только у системных данных), `keys`, `default`, `path`; окно ключей пользуется `/ssh/keys*` и обоими режимами |
| `POST /ssh/core-keys` | `{name, private}` | `{name, fingerprint, type}` - ключ пользователя в хранилище ядра; имя не с `id_ed25519`, `id_rsa`, `id_ecdsa`, ключ с паролем или другой ключ под тем же именем - 422; первый становится ключом по умолчанию. Вне системных данных - 422 (так же `DELETE /ssh/core-keys/{name}`, `PUT /ssh/core-keys-default`) |
| `DELETE /ssh/core-keys/{name}` | | `{removed}` |
| `PUT /ssh/core-keys-default` | `{name}` | `{default}` |
| `GET /daemon` | | `name`, `installed`, `running`, `autostart`, `command`, `program_dir`, `this_program`, `platform`, `error`, `pid`, `port`, `version` (последние три - только у работающей службы), `service_mode`, `key_count`. Только состояние: запуск, остановку, автозапуск, установку и удаление службы выполняет программа (права есть у неё), запись `/daemon/*` ядро не принимает |
| `POST /local-runs/{run_id}/output` | `{text}` | служба: вывод локальной команды от клиента |
| `POST /local-runs/{run_id}/finish` | `{success, error?}` | служба: итог локальной команды |

Служба (`dno-core --service`): системные данные, без завершения по простою, `POST /system/shutdown` - 403. Локальные команды задач служба передаёт клиенту задания (событие `local.run {run_id, client_id, command, timeout, host}`, отмена - `local.cancel`); у задания без клиента (веб, ноды) - ошибка. `POST /hosts/{iid}/veyon/remote-access` при `veyon.transport = native` отвечает `{ok, error, detail, viewer: "tunnel"}`, у службы при `webapi` и `cli` - `{ok, launch: [команда]}`: окно Veyon запускает клиент.

Жизненный цикл ядра. Постоянно работающее ядро (демон) - только системная служба. Клиент системных данных (администратор): есть файл обнаружения - подключается; служба этой копии программы работает или меняет состояние - ждёт её до 45 с; служба включена (автозапуск), но остановлена - запускает её (SCM, `systemctl start`) и ждёт; служба не установлена, установлена из другой копии или отключена - запускает своё ядро. Клиент пользовательских данных при работающей службе этой копии просит брокера открыть его данные (`UseBroker`); служба остановлена, не установлена, чужая или брокер не ответил - запускает своё ядро. Своё ядро запускается с `--owner-pid <PID программы> --storage user|system` и завершается сразу после выхода или падения всех программ-владельцев (другие подключившиеся программы сообщают PID заголовком `X-Client-Pid`); вместе с ним останавливаются веб-сервер, ноды и запись камер. Остановка включённой службы в окне «Настройки > Ядро», вкладка «Состояние» переводит программу на своё ядро до нажатия «Запустить». `--exit-when-idle` остаётся для ручного запуска и тестов.

## Поток событий

`GET /events?since=<seq>` - WebSocket с тем же заголовком `Authorization`. Неверный токен: соединение закрывается кодом 4001.

Конверт: `{"seq": int, "type": str, "ts": float, "data": {...}}`.

| type | data | Примечание |
|---|---|---|
| `hello` | `instance_id`, `seq`, `revisions.hosts` | первое сообщение; `seq` - номер последнего события, сам `hello` номера не занимает |
| `resync` | | пропущенные события недоступны: перечитать снимки |
| `hosts.changed` | `revision`, `action` (`host_created`, `host_updated`, `host_moved`, `host_deleted`, `folder_created`, `folder_renamed`, `folder_deleted`, `tree_replaced`, `reloaded`, `credentials_removed`), `iid` или `path` (у `credentials_removed` - `iids` хостов, чьи ссылки очищены) | |
| `status.changed` | `items`: как в `GET /status` | не чаще раза в 200 мс, только изменившиеся |
| `settings.changed` | `keys` | настройки изменены через API или вручную в `config.conf` (проверка раз в 2 с); перечитать `GET /settings` |
| `credentials.changed` | `scope` | учётные данные области изменены; перечитать `GET /credentials?scope=` |
| `core.shutdown` | | ядро завершается, далее закрытие кодом 1001 |
| `commands.changed` | `revision` | задачи изменены через API |
| `storage.changed` | `namespace`, `keys`, `iids` (если изменены данные хостов), `tables` (true, если изменены его таблицы), `reloaded` (true, если данные инструмента удалены целиком: перечитать всё) | данные инструмента изменены |
| `storage.mode_changed` | `kind`, `path`, `client_id` (только у службы) | место хранения переключено, ядро программы завершается: клиент перезапускается; событие службы несёт `client_id` инициатора, остальные клиенты его игнорируют |
| `storage.reloaded` | | данные перенесены или импортированы: перечитать всё |
| `core_keys.changed` | | хранилище ключей ядра изменилось |
| `daemon.state` | | зарезервировано: ядро событие не отправляет, окно перечитывает `GET /daemon` |
| `local.run` | `run_id`, `client_id`, `command`, `timeout`, `host` | служба: выполнить локальную команду у клиента `client_id` |
| `local.cancel` | `run_id`, `client_id` | служба: прервать локальную команду |
| `job.started` | `job_id`, `name`, `hosts` | |
| `job.host` | `job_id`, `iid`, `state` (`executing` \| `input_wait`) | начало на хосте и переходы ожидания ввода; перед ним приходит накопленный вывод хоста |
| `job.output` | `job_id`, `chunks`: `{iid: текст}` | живой вывод пачками раз в 100 мс; **без `seq`**, в буфер досылки не попадает |
| `job.result` | `job_id`, `iid`, `success`, `output`, `truncated`, `size` | итог хоста; вывод длиннее 64 Ки символов урезан (начало и конец), полный - `GET /jobs/{job_id}/output/{iid}` |
| `job.finished` | `job_id`, `cancelled` | все итоги отправлены |
| `feature.result` | `client_id`, `batch_id`, `feature`, `iid`, `host`, `ok`, `error`, `detail`, `total` | итог функции на одном хосте; сводку собирает клиент |
| `scan.results` | `client_id`, `scan_id`, `items`: `{host, hostname, online, ports (номера или ["icmp"]), mac_address, device_type, type_reason, state (scan, scan2, done), icon, probes: [{protocol, port, state}]}` | промежуточные (`scan`, `scan2`) и итоговые (`done`) данные хостов; офлайн-хосты тоже приходят |
| `scan.phase` | `client_id`, `scan_id`, `name` (`ping`, `tcp_discovery`, `names`, `ports`, `finish`, `streams`), `done`, `total`, `found` (у `streams` - число потоков) | **без `seq`** |
| `scan.streams` | `client_id`, `scan_id`, `items`: `{host, status, kind (RTSP, MJPEG, HLS, HTTP, RTMP), address, vendor, message}` | итог поиска видеопотока хоста: `found` (`address` - адрес для камеры), `auth` (нужен вход или он отклонён) и `not_found` (путь неизвестен) с адресом сервера, `none` - серверов потоков нет, `error`; только у скана со `streams` |
| `scan.finished` | `client_id`, `scan_id`, `status` (`success`, `cancelled`, `error`), `error`, `diagnostics`: `[[состояние, число]]`, `scanned`, `found`, `streams` (найдено видеопотоков) | после последней порции итогов |
| `thumbnail.frame` | `client_id`, `iid`, `status` (`ok`, `offline`, `unavailable`, `auth_failed`, `timeout`, `protocol_error`, `unsupported`, `busy`), `backend`, `error_code`, `mime`, `data` (base64 или null) | кадр подписки клиента `client_id`; **без `seq`**, после переподключения клиент подписывается снова |

Досылка: если `since` задан и события после него ещё в буфере (4096 последних), они приходят сразу после `hello`. Иначе после `hello` приходит `resync`. Номер `since` больше текущего (другой запуск ядра) тоже даёт `resync`.

Медленный клиент: очередь на соединение - 1024 события; при переполнении соединение закрывается кодом 4008, клиент переподключается с `since`.

## Обновления программы (этап I)

Окно «О программе». Источник - GitHub Releases репозитория `xp9k/dno-tool-next` (теги версий `vX.Y.Z`); `DNO_UPDATE_API` и `DNO_UPDATE_FALLBACK` подменяют адреса (тесты).

| Маршрут | Тело | Ответ |
|---|---|---|
| `GET /updates` | | `{update_available, current_version, latest_version, latest_tag, release_notes, fallback_url, error, package, asset}`; GitHub недоступен - `fallback_url` резервной страницы или молчание (`update_available: false`); `package` - копия установлена пакетом RPM; `asset` - файл, который скачает загрузка |
| `POST /updates/download` | | 202 `{started}`; нужен открытый поток событий клиента, одна загрузка на клиента (409). Файл: `dno-tool-<версия>-windows.zip` (переносная сборка - `dno-tool-<версия>-windows-portable.zip`), на Linux - пакет `dno-tool-<версия>-1.mos12|mos13.x86_64.rpm` выпуска МОС этой машины (`/etc/os-release`; нет такого - ближайший старее, затем новее), для копии не из пакета сначала `dno-tool-<версия>-mos.zip`, если он есть в релизе |
| `DELETE /updates/download` | | `{cancelled}`; неполный файл удаляется (так же при закрытии потока событий клиента) |

События (с `client_id`): `updates.progress` {text}, `updates.finished` {success, message, path, download_dir, new_version, kind: zip или rpm}.
