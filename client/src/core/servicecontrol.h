#pragma once

#include <QObject>
#include <QString>

#include <functional>

namespace dno {

// Состояние системной службы ядра (dno-core): по нему клиент системных данных решает,
// подключаться к службе или запускать своё ядро.
struct CoreServiceState {
    bool installed = false;
    // Служба установлена из этой копии программы (обслуживает её каталог data).
    bool ours = false;
    // Работает или запускается.
    bool running = false;
    // Останавливается.
    bool stopping = false;
    // Запускается при старте системы.
    bool autostart = false;
    // Каталог программы службы (пусто - не прочитан).
    QString programDir;
    // Состояние не прочитано (нет доступа к диспетчеру служб и т. п.).
    QString error;
};

// Как клиенту системных данных получить ядро, когда файла обнаружения нет.
enum class CorePlan {
    WaitService,  // служба работает или меняет состояние: ждать её файл обнаружения
    LaunchService, // служба включена (автозапуск), но не работает: запустить её
    SpawnOwn,     // службы нет или она отключена: своё ядро на время работы программы
    UseBroker     // служба работает, а прав администратора нет: свои данные открывает брокер службы
};

// Демон ядра - только системная служба. Своё ядро программа запускает, если служба не
// установлена, установлена из другой копии или отключена (без автозапуска и не работает);
// preferOwnCore - человек остановил включённую службу в этом запуске программы.
// isAdmin - у клиента права администратора: без них запускать службу нельзя, а работающую она обслуживает
// через брокер (пользовательские данные), остановленная даёт своё ядро.
CorePlan planForService(const CoreServiceState &state, bool preferOwnCore, bool isAdmin = true);

// Прочитать состояние службы. В тестах (DNO_SERVICE_TOOL) - файл DNO_FAKE_SERVICE_STATE.
CoreServiceState queryCoreService();
// Запустить службу (у клиента системных данных есть права администратора).
bool startCoreService(QString *error);
// Действие над службой: start, stop, enable, disable, install, uninstall. Выполняет программа, у которой есть права
// (systemctl в Linux, sc в Windows, служебный запуск ядра `--service-admin` для установки и удаления); без прав
// запрашивает их сама в сеансе человека (pkexec, UAC). Результат - в done из цикла событий: ожидание подтверждения
// не блокирует окно. Запуск и остановка в Linux не ждут завершения службы (--no-block).
void controlCoreService(QObject *context, const QString &action, const std::function<void(bool ok, const QString &error)> &done);
// Права есть или есть чем их запросить (pkexec, UAC): кнопки управления службой доступны.
bool canControlCoreService();

} // namespace dno
