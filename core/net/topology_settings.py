"""Настройки карты сети в ядре: размеры пулов скана и подписи узлов.

Размеры пулов (потоки пинга и трассировки) определяют, сколько ресурсов скан займёт на машине, поэтому
хранятся у ядра: раздел network (config.conf каталога данных), в системном режиме они общие и их задаёт
администратор. Подписи узлов (NODE_NAMES) - записи таблицы topology_names (core/storage/lists.py).
Остальные параметры карты (подсети, режим, порты, таймауты, раскладка, стили) нужны только окну и хранятся
у пользователя; скан получает их в теле запроса.
"""

NODE_NAMES = "topology_node_names"

# Поле: (значение по умолчанию, наименьшее, наибольшее).
RANGES = {
    "topology_threads": (32, 1, 128),
    "topology_trace_threads": (8, 1, 32),
}


def validate_option(name: str, value: object) -> object:
    """Проверить поле без записи; неверное - ValueError."""
    if name in RANGES:
        _, low, high = RANGES[name]
        if type(value) is not int or not low <= value <= high:
            raise ValueError(f"{name}: допустимо целое {low}..{high}")
        return value
    if name == NODE_NAMES:
        if (
            not isinstance(value, dict)
            or len(value) > 65536
            or any(not isinstance(k, str) or not isinstance(v, str) for k, v in value.items())
        ):
            raise ValueError("Некорректный словарь подписей")
        return dict(value)
    raise ValueError(f"Неизвестная настройка карты: {name}")


def defaults() -> dict:
    return {name: spec[0] for name, spec in RANGES.items()}


def normalize_settings(network: dict) -> dict:
    """Размеры пулов из раздела network; повреждённые - значения по умолчанию, без записи."""
    result = {}
    for name, default in defaults().items():
        try:
            result[name] = validate_option(name, network.get(name, default))
        except (ValueError, TypeError):
            result[name] = default
    return result
