"""Константы выполнения команд."""

# Размер буфера одного recv() из SSH-канала.
SSH_RECV_BUFFER_SIZE = 65536
# Чтение всего доступного не дольше среза, затем проверки цикла.
SSH_READ_SLICE_SEC = 0.05
# Пауза опроса без данных растёт от минимума к максимуму.
SSH_IDLE_POLL_MIN_SEC = 0.01
SSH_IDLE_POLL_MAX_SEC = 0.1
# Итог хоста: начало и конец вывода, середина отбрасывается (всего 16 Ми символов).
COMMAND_OUTPUT_HEAD_CHARS = 256 * 1024
COMMAND_OUTPUT_TAIL_CHARS = 16 * 1024 * 1024 - COMMAND_OUTPUT_HEAD_CHARS
# Живой вывод хоста: не чаще интервала и не больше символов за раз.
COMMAND_PROGRESS_INTERVAL_SEC = 0.2
COMMAND_PROGRESS_MAX_CHARS = 16 * 1024
