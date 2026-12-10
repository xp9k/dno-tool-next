# Данные инструментов в базе ядра

Руководство для авторов новых инструментов (модулей ядра и окон программы), которым нужно что-то
хранить. Рабочий пример - `examples/tool_storage/notes_tool.py` (инструмент «Журнал хостов»), его
проверка - `tests/test_tool_example.py`. Реализация - `core/storage/tooldata.py`, тесты -
`tests/test_tool_storage.py`, клиент - `client/src/core/tooldata.*`, маршруты - раздел «Хранилище,
данные инструментов, перенос (база SQLite)» в `docs/API.md`.

## Куда класть данные

Сначала решить, кто читает значение и что это за данные.

| Что | Куда | Как |
|---|---|---|
| Параметр, без которого ядро не работает (порт, таймаут, размер пула, флаг службы) | раздел `config.conf` каталога данных | поле и проверка в `SettingsStore` (`core/storage/settings.py`); машинный или пользовательский - `core/storage/machine.py`; поле в окне «Настройки ядра» |
| Параметр только программы (вид, порядок, выбор пользователя в окне) | `[ui.settings]` профиля | `ClientSettings` (`ui/common/clientsettings.*`); ядро его не видит |
| Геометрия и состояние окна | `[ui.*]` профиля | `ViewState` |
| Параметры и состояние инструмента в ядре (список, последний выбор, токен) | пары ключ-значение пространства инструмента | `storage.get/set/update`, секрет - `set_secret` |
| Сведения о хосте без своей структуры (заметка, отметка времени, флаг) | данные по хостам | `storage.hosts` |
| Записи: однотипные элементы с идентичностью (история, журнал, результаты) | свои таблицы `t_<имя>_*` | `define_tables`, `execute`, `query` |
| Логин и пароль хоста или камеры | учётные данные ядра | хранить `credential_iid` (строкой), открывать `runtime.credentials.resolve(iid, scope)` только внутри ядра |

Правила общие для всего хранилища: один факт - одно место (без копий и без JSON внутри строк
таблиц вместо столбцов), секрет - только в защищённом виде, схема ядра инструменту недоступна.

## Почему одна база

Данные всех инструментов лежат в той же базе `data.db`, что и данные ядра, отдельной базы у
инструмента нет. Причины:

- Ссылка на хост (`{host_ref}`) с каскадом работает только внутри одного файла: SQLite не
  проверяет внешние ключи между базами, подключёнными через `ATTACH`. В своей базе удаление хоста
  перестало бы уносить данные инструмента, и строки удалённых хостов копились бы.
- `storage.transaction()` объединяет свои таблицы, пары, данные по хостам и проверку хоста в одну
  транзакцию. В режиме WAL фиксация нескольких файлов не атомарна.
- Перенос, архив `.dnodata`, переключение места хранения, ящик секретов, права файлов
  (`identity`) и runtime пользователей службы работают с одним файлом; база на инструмент
  умножила бы всё это на число инструментов.
- `query` соединяет свои таблицы с `hosts` и `host_folders` обычным JOIN.

Цена общей базы: запись в неё идёт по очереди (`BEGIN IMMEDIATE` у ядра и всех инструментов) и
размер файла общий. Поэтому у инструмента есть обязанности, они в разделе «Объём данных и
блокировка записи».

## Пространство инструмента

```python
storage = runtime.storage.tool("notes")   # ToolStorage; объект один на имя и runtime
```

- Имя: латиница в нижнем регистре, цифры и `_`, 2..32 символа, первая - буква. Служебные имена
  (`settings`, `hosts`, `commands`, `core`, `kv`, `credentials`, ...) заняты (`RESERVED`).
- Хранилище принадлежит runtime: у службы у каждого пользователя своя база (`profile="tenant"`).
  Инструмент берёт `storage` у своего runtime (`runtime.storage`), а не из глобальной
  переменной; данные машины (веб, ноды) - у `runtime.machine`.
- Ключ: непустая строка до 200 символов без управляющих; значение - JSON до 4 МиБ (NaN и
  объекты Python не принимаются: `Invalid`).

### Пары ключ-значение

```python
storage.set("settings", {"keep_per_host": 100})
storage.get("settings", {})                       # default, если ключа нет
storage.update({"a/1": 1, "a/2": 2}, deleted=["old"])  # одна транзакция
storage.items(prefix="a/")                        # {ключ: значение} по порядку ключей
storage.delete("a/1"); storage.clear()
```

### Секреты

```python
storage.set_secret("token", "открытый текст")    # в базе {"$secret": <AES-GCM>}
storage.get_secret("token")                        # открытый текст, только внутри ядра
storage.update({"token": {"$secret": "текст"}})  # то же через update
storage.update({"token": {"$secret": True}})     # оставить прежний (маска из окна)
```

API и клиент видят секрет как `{"$secret": true|false}`. Экспорт, импорт с паролем и переключение
места хранения перешифровывают такие значения сами.

**Секреты нельзя класть в столбцы своих таблиц**: перенос копирует строки таблиц как есть, и
значение, защищённое ключом одной базы, в другой не откроется. Секрет записи хранить в данных по
хостам или в паре ключ-значение (`entry/<id>/token`).

### Данные по хостам

```python
storage.hosts.set(iid, "note", "Заменить блок питания")
storage.hosts.update(iid, {"a": 1}, deleted=["b"])
storage.hosts.get(iid, "note"); storage.hosts.items(iid)
storage.hosts.all(key="note")    # {iid: {"note": ...}}
storage.hosts.by_key("note")     # {iid: значение}
storage.hosts.hosts()            # iid, у которых есть данные
storage.hosts.clear(iid)
storage.hosts.delete(iid, "note")  # True, если ключ был
storage.hosts.set_secret(iid, "token", "..."); storage.hosts.get_secret(iid, "token")
```

- Хоста нет в дереве - `NotFound`; хост ноды (`iid@нода`) - `NotFound`: данные хранятся только
  для хостов своего ядра.
- Данные удаляются вместе с хостом (внешний ключ, каскад). Хосты пишутся сравнением по `iid`,
  поэтому перенос хоста в другую папку или замена дерева данные не трогают.

### Свои таблицы

```python
MIGRATIONS = [
    """
    CREATE TABLE {t:entries} (id INTEGER PRIMARY KEY, iid {host_ref}, at REAL NOT NULL, text TEXT NOT NULL);
    CREATE INDEX {t:entries_iid} ON {t:entries}(iid, at);
    """,
    "ALTER TABLE {t:entries} ADD COLUMN author TEXT NOT NULL DEFAULT ''",
    move_legacy_entries,           # функция step(conn, storage)
]
storage.define_tables(MIGRATIONS)  # при создании службы инструмента; вернёт версию схемы
```

- `{t:имя}` раскрывается в `t_<пространство>_<имя>`, `{host_ref}` - в
  `TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE`. Индексы тоже называются `{t:...}`.
- Версия схемы - число применённых шагов (`schema`, владелец `tool:<имя>`). Шаги только
  дописываются в конец; выпущенный шаг не меняется и не удаляется. Недостающие шаги выполняются
  одной транзакцией; одновременный вызов из другого потока или процесса их не повторит. База со
  схемой новее программы - `StorageError` (обновите программу).
- Шаг-функция получает соединение и `storage`: SQL через `conn` раскрывать
  `storage.expand(sql)` или `storage.table("entries")`; методы `storage` (`execute`, `query`,
  `get`, `update`, `hosts.*`) работают внутри шага в той же транзакции. Сбой шага откатывает
  всю миграцию, событие об изменениях в шагах одно и только после успеха.
- Ссылаться можно только на `hosts(iid)` (`{host_ref}`) и на свои таблицы.

```python
storage.execute("INSERT INTO {t:entries}(iid, at, text) VALUES (?, ?, ?)", (iid, now, text))
storage.execute("INSERT INTO {t:entries}(iid, at, text) VALUES (?, ?, ?)", rows, many=True)
rows = storage.query("SELECT e.id, h.name, e.text FROM {t:entries} e JOIN hosts h ON h.iid = e.iid")
storage.tables()                   # ['t_notes_entries']
```

`execute` возвращает число изменённых строк и шлёт событие с `tables: true` (`notify=False` - без
события). `query` возвращает список кортежей и только читает.

### Что запрещено

Запрет держит authorizer SQLite на время `execute`, `query` и шагов `define_tables`; нарушение -
`StorageError`, транзакция ядра остаётся целой.

- Читать можно свои таблицы, `hosts` и `host_folders`; писать и менять схему - только свои.
- Нельзя: `PRAGMA`, `ATTACH`, `BEGIN`/`COMMIT`/`SAVEPOINT` (для атомарности есть
  `storage.transaction()`), триггеры, представления, временные и виртуальные таблицы, индекс на
  чужой таблице.
- Вложенный вызов методов `storage` внутри шага миграции запрет не снимает.

### Транзакции и события

```python
with storage.transaction():        # атомарно; одно событие после фиксации
    storage.execute("INSERT INTO {t:entries} ...", ...)
    storage.execute("DELETE FROM {t:entries} WHERE ...", ...)
    storage.hosts.set(iid, "last_at", now)
```

Любое изменение публикует программам `storage.changed {namespace, keys, iids?, tables?, reloaded?}` (`reloaded` - данные инструмента удалены целиком)
(`docs/API.md`). Внутри ядра:

```python
cancel = runtime.storage.subscribe("notes", on_change)   # on_change(StorageChange)

def on_change(change):
    if change.reloaded:            # импорт архива или перенос: база заменена, перечитать всё
        ...
    elif "settings" in change.keys:
        ...
```

Подписчик вызывается в потоке, который сделал изменение: только короткие действия (сбросить
кэш, поставить задачу в пул). Ошибка подписчика записывается в журнал и не отменяет изменение.
Удаление хоста отдельного события данных не даёт (о нём сообщает `hosts.changed`), поэтому
данные хостов лучше читать из базы, а не держать в кэше.

### Удаление данных инструмента

```python
storage.drop()                     # всё: пары, секреты, данные по хостам, свои таблицы, версия схемы
storage.drop(MIGRATIONS)           # то же и схема заново, в той же транзакции
```

- `clear()` удаляет только пары ключ-значение, `hosts.clear(iid)` - данные одного хоста; `drop()`
  удаляет всё пространство одной транзакцией и возвращает, было ли что удалять. Таблицы,
  которые ссылаются друг на друга, удаляются в любом порядке: внешние ключи проверяются при
  фиксации.
- Событие одно, после фиксации: подписчикам `StorageChange` с `reloaded=True`, программам
  `storage.changed {namespace, keys: [], reloaded: true}`.
- Работающей службе инструмента нужны таблицы: сброс из самой службы - `drop(MIGRATIONS)` (другой
  поток не застанет инструмент без таблиц), а удаление мимо неё (`DELETE /storage/tools/<имя>`,
  `ToolData::clearAll()`) служба переживает, если по `reloaded` вызывает
  `define_tables(MIGRATIONS)`: при целой схеме это одно чтение версии. Так сделано в примере
  (`NotesTool._changed`, `NotesTool.reset`).

## Потоки и runtime

- Соединение SQLite у каждого потока своё (`Database._conn`), транзакция видна только своему
  потоку; курсоры и строки между потоками не передавать.
- Потоки инструмента - только `core.context.CtxThread`, пулы - `TrackedThreadPoolExecutor` с
  понятной меткой (`core/services/pools.py`): в службе поток без контекста runtime получает
  `NoContextError`.
- Маршруты API синхронные (`def`): хранилище блокирует поток на время записи.
- Служба инструмента создаётся в `CoreRuntime.__init__` после `self.storage`; остановка (потоки,
  отписка) - в завершении runtime. Данные инструмента в базу в обход его методов - затем
  `runtime.reload_all_data()` (он же вызывает `storage.reloaded()`).

## Объём данных и блокировка записи

Запись в базу у ядра и всех инструментов идёт по очереди, поэтому долгая транзакция инструмента
задерживает сохранение хостов, задач и настроек (ожидание блокировки - до 5 с, затем
`StorageError`). Правила:

- Транзакция только пишет. Сетевые запросы, SSH, чтение файлов и расчёты - до неё, а не внутри
  `storage.transaction()` и не в шаге миграции.
- Частые мелкие записи (замеры, статусы, события по хостам) копить в памяти и писать пачкой:
  `execute(..., rows, many=True)` раз в несколько секунд одной транзакцией, а не строку за
  строкой.
- У истории и журналов есть предел: число строк на хост (обрезка при записи, как
  `keep_per_host` в примере) или срок хранения. Старое удаляется короткими порциями, каждая
  своей транзакцией (`DELETE ... WHERE id IN (SELECT id ... LIMIT N)`, в примере
  `NotesTool.purge` по `keep_days`), а не одним большим `DELETE`. Столбцу, по которому идёт
  очистка, нужен индекс (шаг 4 схемы примера). Очистку часто пишущего инструмента делает
  таймер в потоке `CtxThread`, а не каждый вызов записи.
- Большие данные (снимки экрана, записи, архивы, выгрузки) в базу не класть: файл в каталоге
  данных, в базе только путь и сведения о нём. Предел значения пары - 4 МиБ, но и это много:
  такое значение пишется и копируется в архив целиком.
- `GET /storage/inspect` показывает объём каждого пространства (ключи, строки хостов, строки
  таблиц): по нему видно, что инструмент разрастается.

## Доступ из программы (C++)

Пары ключ-значение и данные по хостам программа читает и пишет сама: маршруты
`/storage/tools/<имя>` и `/storage/host-data/<имя>` уже есть, класс `ToolData` держит кэш и
перечитывает его по `storage.changed`, `storage.reloaded`, `hosts.changed` и `resync`.

```cpp
#include "core/tooldata.h"

auto *notes = new ToolData(connection, QStringLiteral("notes"), this);
connect(notes, &ToolData::loaded, this, &NotesWindow::fillSettings);
connect(notes, &ToolData::hostDataChanged, this, &NotesWindow::refreshHosts);
// changed({}) - изменились таблицы инструмента: перечитать записи своим маршрутом.
connect(notes, &ToolData::changed, this, [this](const QStringList &keys) {
    if (keys.isEmpty())
        reloadEntries();
});
connect(notes, &ToolData::failed, this, &NotesWindow::showError);
notes->reload();         // кэш не заполняется сам
notes->reloadHosts();

notes->setHostValue(iid, QStringLiteral("note"), QStringLiteral("Заменить блок питания"));
notes->setValue(QStringLiteral("token"), ToolData::secretValue(token));      // защитит ядро
const bool hasToken = ToolData::hasSecret(notes->value(QStringLiteral("token")));
```

Запись своим экземпляром обновляет кэш из ответа без сигнала `changed`; другие экземпляры (другие
окна и программы) получают сигнал по событию.

`notes->clearAll()` удаляет все данные инструмента в ядре (`DELETE /storage/tools/<имя>`): кэш
пустеет, экземпляры перечитываются по событию с `reloaded` и получают `changed({})` (таблиц больше
нет).

Свои таблицы программе напрямую не доступны: инструмент даёт свои маршруты (как
`/notes/entries` в примере), программа ходит в них через `CoreConnection`:

```cpp
connection->request(QByteArrayLiteral("GET"), QStringLiteral("/notes/entries"), {},
                    {{QStringLiteral("iid"), iid}}, this, [this](const ApiResult &result) {
    if (!result.ok)
        return showError(result.message);
    fillEntries(result.object().value(QStringLiteral("entries")).toArray());
});
```

## Свои маршруты

Нужны, когда программе нужны таблицы инструмента или действие с проверкой.

- Регистрация - функция `register_<имя>_routes(app, ..., auth)`, вызов в `create_app`
  (`core/api/app.py`); маршруты синхронные, `dependencies=auth`, ошибки - подклассы `CoreError`
  (`Invalid` 422, `NotFound` 404, `Busy` 409, ...), ответ ошибки ядро оформит само.
- Изменение API: `docs/API.md`, модели запросов в `protocol/models.py`, константы и разбор в
  `client/src/protocol/`, тесты обеих сторон.
- Маршрут записи параметров машины - только с правами (`core/api/policy.py`); данные инструмента в
  базе пользователя прав машины не требуют.
- Неизвестное поле запроса - отказ 422, а не молчаливое сохранение.

## Перенос, экспорт, диагностика

Раздел архива «tools» (`.dnodata`) и переключение места хранения (`core/storage/transfer.py`)
берут всё пространство инструмента без его участия: пары ключ-значение, данные по хостам (строки
хостов, которых в цели нет, пропускаются с отчётом), схему своих таблиц (только `CREATE TABLE` и
`CREATE INDEX` своих имён), их строки и версию схемы. После импорта подписчики получают
`reloaded`, программы - `storage.reloaded`.

`GET /storage/inspect` показывает пространства, число ключей и строк хостов, версию схемы и
таблицы с числом строк; `GET /storage/tools` - список пространств.

## Проверка нового инструмента

- Тест на настоящей базе во временном каталоге (`Database(tmp_path / "data.db")`,
  `StorageHub(db, publish)`), как `tests/test_tool_example.py`: схема со всеми шагами и с
  данными прежней версии, удаление хоста уносит данные, секрет не лежит в базе открытым, события,
  очистка старых записей и сброс (`drop`) с повторным созданием схемы.
- Маршруты - через ядро (фикстура `core` в `tests/conftest.py`) или приложение FastAPI с теми же
  маршрутами.
- Окно - `tst_integration` с настоящим ядром (пример - `toolDataThroughCore`).
