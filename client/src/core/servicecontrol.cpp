#include "core/servicecontrol.h"
#include "core/corelauncher.h"
#include "core/sessionuser.h"
#include "core/storagelocation.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>

#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace dno {

namespace {

const QString ServiceName = QStringLiteral("dno-core");

// Каталог программы из командной строки службы: первый аргумент (в кавычках или до пробела).
QString programDirOf(QString command)
{
    command = command.trimmed();
    if (command.startsWith(QLatin1Char('{'))) {
        // systemd: { path=/opt/dno-tool/dno-core ; argv[]=... }
        for (const QString &part : command.mid(1).split(QLatin1Char(';'))) {
            const QString item = part.trimmed();
            if (item.startsWith(QLatin1String("path="))) {
                command = item.mid(5).trimmed();
                break;
            }
        }
    }
    QString program;
    if (command.startsWith(QLatin1Char('"')))
        program = command.mid(1).section(QLatin1Char('"'), 0, 0);
    else
        program = command.section(QLatin1Char(' '), 0, 0);
    if (program.isEmpty())
        return {};
    return QDir::cleanPath(QDir::fromNativeSeparators(program).section(QLatin1Char('/'), 0, -2));
}

bool sameDir(const QString &a, const QString &b)
{
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
    return !a.isEmpty() && QDir::cleanPath(a).compare(QDir::cleanPath(b), cs) == 0;
}

QString fakeStateFile()
{
    if (qEnvironmentVariable("DNO_SERVICE_TOOL").trimmed().isEmpty())
        return {};
    return qEnvironmentVariable("DNO_FAKE_SERVICE_STATE").trimmed();
}

QJsonObject readFake(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

CoreServiceState fakeState(const QString &path)
{
    // Поддельная служба тестов: та же копия программы, если каталог не задан.
    const QJsonObject data = readFake(path);
    CoreServiceState state;
    state.installed = data.value(QStringLiteral("installed")).toBool();
    state.running = state.installed && data.value(QStringLiteral("running")).toBool();
    state.autostart = state.installed && data.value(QStringLiteral("autostart")).toBool();
    state.programDir = data.value(QStringLiteral("program_dir")).toString();
    state.ours = state.installed
                 && (state.programDir.isEmpty() || sameDir(state.programDir, QCoreApplication::applicationDirPath()));
    return state;
}

} // namespace

CorePlan planForService(const CoreServiceState &state, bool preferOwnCore, bool isAdmin)
{
    if (!state.installed || !state.ours)
        return CorePlan::SpawnOwn;
    if (!isAdmin) {
        // Без прав службу не запустить и не ждать её файл обнаружения (он закрыт): работающая служба
        // отдаёт данные пользователя через брокер, остальное - своё ядро.
        return state.running && !state.stopping && !preferOwnCore ? CorePlan::UseBroker : CorePlan::SpawnOwn;
    }
    if (state.running || state.stopping)
        return CorePlan::WaitService;
    if (state.autostart && !preferOwnCore)
        return CorePlan::LaunchService;
    return CorePlan::SpawnOwn;
}

CoreServiceState queryCoreService()
{
    if (const QString fake = fakeStateFile(); !fake.isEmpty())
        return fakeState(fake);
    CoreServiceState state;
#ifdef Q_OS_WIN
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        state.error = QStringLiteral("диспетчер служб недоступен (%1)").arg(GetLastError());
        return state;
    }
    SC_HANDLE service = OpenServiceW(manager, reinterpret_cast<LPCWSTR>(ServiceName.utf16()),
                                     SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    if (!service) {
        const DWORD code = GetLastError();
        if (code != ERROR_SERVICE_DOES_NOT_EXIST)
            state.error = QStringLiteral("служба недоступна (%1)").arg(code);
        CloseServiceHandle(manager);
        return state;
    }
    state.installed = true;
    SERVICE_STATUS_PROCESS status{};
    DWORD needed = 0;
    if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status), sizeof(status),
                             &needed)) {
        const DWORD current = status.dwCurrentState;
        state.running = current == SERVICE_RUNNING || current == SERVICE_START_PENDING
                        || current == SERVICE_CONTINUE_PENDING;
        state.stopping = current == SERVICE_STOP_PENDING || current == SERVICE_PAUSE_PENDING;
    }
    QueryServiceConfigW(service, nullptr, 0, &needed);
    if (needed > 0) {
        std::vector<BYTE> buffer(needed);
        auto *config = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(buffer.data());
        if (QueryServiceConfigW(service, config, needed, &needed)) {
            state.autostart = config->dwStartType == SERVICE_AUTO_START;
            if (config->lpBinaryPathName)
                state.programDir = programDirOf(QString::fromWCharArray(config->lpBinaryPathName));
        }
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
#else
    QProcess process;
    process.start(QStringLiteral("systemctl"),
                  {QStringLiteral("show"), ServiceName, QStringLiteral("--property=LoadState,ActiveState,UnitFileState,ExecStart")});
    if (!process.waitForFinished(5000) || process.exitCode() != 0) {
        state.error = QStringLiteral("systemctl недоступен");
        return state;
    }
    QHash<QString, QString> props;
    for (const QString &line : QString::fromUtf8(process.readAllStandardOutput()).split(QLatin1Char('\n'))) {
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq > 0)
            props.insert(line.left(eq), line.mid(eq + 1).trimmed());
    }
    if (props.value(QStringLiteral("LoadState")) != QLatin1String("loaded"))
        return state;
    state.installed = true;
    const QString active = props.value(QStringLiteral("ActiveState"));
    state.running = active == QLatin1String("active") || active == QLatin1String("activating")
                    || active == QLatin1String("reloading");
    state.stopping = active == QLatin1String("deactivating");
    state.autostart = props.value(QStringLiteral("UnitFileState")) == QLatin1String("enabled");
    state.programDir = programDirOf(props.value(QStringLiteral("ExecStart")));
#endif
    state.ours = sameDir(state.programDir, QCoreApplication::applicationDirPath());
    return state;
}

bool startCoreService(QString *error)
{
    if (const QString fake = fakeStateFile(); !fake.isEmpty()) {
        QJsonObject data = readFake(fake);
        data.insert(QStringLiteral("running"), true);
        QSaveFile file(fake);
        if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(data).toJson()) < 0 || !file.commit()) {
            if (error)
                *error = file.errorString();
            return false;
        }
        return true;
    }
#ifdef Q_OS_WIN
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        if (error)
            *error = QStringLiteral("диспетчер служб недоступен (%1)").arg(GetLastError());
        return false;
    }
    SC_HANDLE service = OpenServiceW(manager, reinterpret_cast<LPCWSTR>(ServiceName.utf16()), SERVICE_START);
    bool ok = false;
    DWORD code = 0;
    if (service) {
        ok = StartServiceW(service, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
        code = ok ? 0 : GetLastError();
        CloseServiceHandle(service);
    } else {
        code = GetLastError();
    }
    CloseServiceHandle(manager);
    if (!ok && error)
        *error = code == ERROR_ACCESS_DENIED ? QStringLiteral("нет прав на запуск службы")
                                             : QStringLiteral("код %1").arg(code);
    return ok;
#else
    QProcess process;
    process.start(QStringLiteral("systemctl"), {QStringLiteral("start"), QStringLiteral("--no-block"), ServiceName});
    if (!process.waitForFinished(10000) || process.exitCode() != 0) {
        if (error)
            *error = QString::fromUtf8(process.readAllStandardError()).trimmed();
        return false;
    }
    return true;
#endif
}

namespace {

// Срок ожидания подтверждения прав: человек может ответить не сразу.
constexpr int ElevationTimeoutMs = 180'000;

struct ControlCommand
{
    QString program;
    QStringList arguments;
    QString workingDirectory;
    int timeoutMs = 15000;
};

bool buildControlCommand(const QString &action, ControlCommand *out, QString *error)
{
    if (!QStringList{QStringLiteral("start"), QStringLiteral("stop"), QStringLiteral("enable"), QStringLiteral("disable"),
                     QStringLiteral("install"), QStringLiteral("uninstall")}
             .contains(action)) {
        if (error)
            *error = QStringLiteral("неизвестное действие: %1").arg(action);
        return false;
    }
    if (action == QLatin1String("install") || action == QLatin1String("uninstall")) {
        // Установка и удаление - служебный запуск ядра: все шаги за один запуск (один запрос прав).
        const CoreLauncher launcher{QString()};
        QStringList command = launcher.command();
        if (command.isEmpty()) {
            if (error)
                *error = QStringLiteral("не найден исполняемый файл ядра");
            return false;
        }
        out->program = command.takeFirst();
        out->arguments = command << QStringLiteral("--service-admin") << action;
        out->workingDirectory = launcher.workingDirectory();
        out->timeoutMs = 60000;
        return true;
    }
#ifdef Q_OS_WIN
    out->program = QStringLiteral("sc.exe");
    if (action == QLatin1String("start") || action == QLatin1String("stop"))
        out->arguments = {action, ServiceName};
    else
        out->arguments = {QStringLiteral("config"), ServiceName, QStringLiteral("start="),
                          action == QLatin1String("enable") ? QStringLiteral("auto") : QStringLiteral("demand")};
#else
    out->program = QStringLiteral("systemctl");
    out->arguments = {action};
    // Запуск и остановка не ждут завершения: состояние перечитывается позже.
    if (action == QLatin1String("start") || action == QLatin1String("stop"))
        out->arguments << QStringLiteral("--no-block");
    out->arguments << ServiceName;
#endif
    return true;
}

// Поддельная служба тестов: действие меняет файл состояния.
bool controlFake(const QString &path, const QString &action, QString *error)
{
    QJsonObject data = readFake(path);
    if (action == QLatin1String("install"))
        data.insert(QStringLiteral("installed"), true);
    else if (action == QLatin1String("uninstall"))
        data.insert(QStringLiteral("installed"), false);
    else if (action == QLatin1String("start"))
        data.insert(QStringLiteral("running"), true);
    else if (action == QLatin1String("stop"))
        data.insert(QStringLiteral("running"), false);
    else
        data.insert(QStringLiteral("autostart"), action == QLatin1String("enable"));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(data).toJson()) < 0 || !file.commit()) {
        if (error)
            *error = file.errorString();
        return false;
    }
    return true;
}

// Текст отказа по коду завершения запроса прав.
QString elevationFailure(int exitCode, const QString &output)
{
    if (exitCode == 126)
        return QStringLiteral("Авторизация отклонена");
    if (exitCode == 127)
        return QStringLiteral("Не удалось запустить диалог авторизации (polkit-агент не найден)");
    return output.isEmpty() ? QStringLiteral("Команда завершилась с кодом %1").arg(exitCode) : output;
}

#ifdef Q_OS_WIN
// Запуск с запросом UAC (runas) и ожиданием кода возврата; вывода повышенного процесса нет.
bool runElevatedWindows(const ControlCommand &command, QString *error)
{
    QStringList quoted;
    for (const QString &argument : command.arguments)
        quoted << (argument.contains(QLatin1Char(' ')) || argument.isEmpty() ? QStringLiteral("\"%1\"").arg(argument) : argument);
    const QString parameters = quoted.join(QLatin1Char(' '));
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    const std::wstring file = QDir::toNativeSeparators(command.program).toStdWString();
    const std::wstring params = parameters.toStdWString();
    info.lpFile = file.c_str();
    info.lpParameters = params.empty() ? nullptr : params.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info)) {
        const DWORD code = GetLastError();
        if (error)
            *error = code == ERROR_CANCELLED ? QStringLiteral("Запрос UAC отклонён")
                                             : QStringLiteral("Не удалось запустить с правами администратора (код %1)").arg(code);
        return false;
    }
    const DWORD waited = WaitForSingleObject(info.hProcess, static_cast<DWORD>(command.timeoutMs));
    DWORD exitCode = 1;
    if (waited == WAIT_OBJECT_0)
        GetExitCodeProcess(info.hProcess, &exitCode);
    CloseHandle(info.hProcess);
    if (waited != WAIT_OBJECT_0) {
        if (error)
            *error = QStringLiteral("Превышено время ожидания");
        return false;
    }
    if (exitCode != 0) {
        if (error)
            *error = QStringLiteral("Команда завершилась с кодом %1").arg(exitCode);
        return false;
    }
    return true;
}
#endif

} // namespace

bool canControlCoreService()
{
    if (!fakeStateFile().isEmpty() || qEnvironmentVariableIsSet("DNO_NO_ELEVATION") || isAdministrator())
        return true;
#ifdef Q_OS_WIN
    return true;  // UAC
#else
    return !QStandardPaths::findExecutable(QStringLiteral("pkexec")).isEmpty();
#endif
}

void controlCoreService(QObject *context, const QString &action, const std::function<void(bool, const QString &)> &done)
{
    const auto finish = [context, done](bool ok, const QString &error) {
        // Результат всегда приходит из цикла событий (в том числе из потока UAC): вызывающий не получает
        // ответ внутри своего вызова.
        QMetaObject::invokeMethod(context, [done, ok, error] { done(ok, error); }, Qt::QueuedConnection);
    };
    if (const QString fake = fakeStateFile(); !fake.isEmpty()) {
        QString error;
        const bool ok = controlFake(fake, action, &error);
        finish(ok, error);
        return;
    }
    ControlCommand command;
    QString error;
    if (!buildControlCommand(action, &command, &error)) {
        finish(false, error);
        return;
    }
    // Права администратора есть - команда выполняется как есть, иначе запрашиваются (pkexec, UAC) в сеансе человека.
    const bool elevate = !isAdministrator() && !qEnvironmentVariableIsSet("DNO_NO_ELEVATION");
    if (elevate)
        command.timeoutMs = ElevationTimeoutMs;
#ifdef Q_OS_WIN
    if (elevate) {
        auto *thread = QThread::create([command, finish]() mutable {
            QString failure;
            const bool ok = runElevatedWindows(command, &failure);
            finish(ok, failure);
        });
        QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        thread->start();
        return;
    }
#endif
    QString program = command.program;
    QStringList arguments = command.arguments;
#ifndef Q_OS_WIN
    if (elevate) {
        arguments.prepend(program);
        program = QStringLiteral("pkexec");
    }
#endif
    auto *process = new QProcess(context);
    process->setProcessChannelMode(QProcess::MergedChannels);
    if (!command.workingDirectory.isEmpty())
        process->setWorkingDirectory(command.workingDirectory);
    const bool wasElevated = elevate;
    QObject::connect(process, &QProcess::errorOccurred, process, [process, finish, program](QProcess::ProcessError code) {
        if (code != QProcess::FailedToStart)
            return;
        finish(false, program == QLatin1String("pkexec") ? QStringLiteral("pkexec не найден в системе")
                                                         : QStringLiteral("не удалось запустить %1").arg(program));
        process->deleteLater();
    });
    QObject::connect(process, &QProcess::finished, process,
                     [process, finish, wasElevated](int exitCode, QProcess::ExitStatus status) {
                         const QString output = QString::fromLocal8Bit(process->readAll()).trimmed();
                         process->deleteLater();
                         if (status == QProcess::CrashExit)
                             return finish(false, QStringLiteral("Превышено время ожидания"));
                         if (exitCode == 0)
                             return finish(true, {});
                         finish(false, wasElevated ? elevationFailure(exitCode, output)
                                                   : (output.isEmpty() ? QStringLiteral("Команда завершилась с кодом %1").arg(exitCode)
                                                                       : output));
                     });
    QTimer::singleShot(command.timeoutMs, process, [process] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
#ifdef Q_OS_LINUX
    // Файловая личность GUI-потока - пользователь; процесс root должен стартовать от root.
    sessionuser::RootFsScope rootScope;
#endif
    process->start(program, arguments);
}

} // namespace dno
