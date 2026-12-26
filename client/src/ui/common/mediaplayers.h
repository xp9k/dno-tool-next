#pragma once

// Внешние плееры: какие установлены на этом компьютере, как их найти и как передать им поток.
// Программу и параметры запуска выбирает пользователь (камеры - вкладка «Просмотр» настроек).

#include <QIcon>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace dno {

struct MediaPlayer {
    QString id;         // значение настройки: vlc, mpv, «системный» или путь к своей программе
    QString title;      // название для пользователя
    QString program;    // полный путь; пусто - программа не найдена (или это системный плеер)
    QString arguments;  // параметры запуска по умолчанию (шаблон с подстановками)

    bool isSystem() const;
    // Можно ли открыть поток: программа найдена либо выбрана системная ассоциация.
    bool isAvailable() const { return isSystem() || !program.isEmpty(); }
};

// Данные потока для подстановок шаблона. Адрес узла, порт, путь, логин и пароль берутся из url.
struct PlayerStream {
    QString url;
    QString address;
    QString cabinet;
    QString camera;
    QString transport = QStringLiteral("tcp");  // передача RTSP: tcp или udp
    QString caption() const;
};

namespace mediaplayers {

// Плеер, назначенный в системе для адресов потоков.
MediaPlayer systemPlayer();
// Найденные на этом компьютере плееры, в порядке списка известных.
QList<MediaPlayer> installed();
// Плеер по значению настройки: имя известного, имя программы или путь.
MediaPlayer resolve(const QString &value);

// Программа в PATH или по полному пути; пусто - нет.
QString findProgram(const QString &name);
// Известный плеер: PATH, обычные места установки, в Windows ещё реестр App Paths (только чтение).
QString findPlayer(const QString &id);

// Подстановки шаблона и их описания для меню «Подставить».
struct Placeholder {
    QString token;
    QString description;
};
QList<Placeholder> placeholders();
// Параметры запуска: шаблон делится на параметры до подстановки, поэтому пробелы и кавычки в названии
// камеры или пароле параметры не разбивают. Параметр с %transport% для потока не RTSP не передаётся.
QStringList arguments(const QString &pattern, const PlayerStream &stream);
// Замечание к шаблону (нет адреса потока, неизвестная подстановка); пусто - всё в порядке.
QString patternProblem(const QString &pattern);
// Командная строка для показа: параметры с пробелами в кавычках.
QString commandLine(const QString &program, const QStringList &arguments);

QIcon icon(const MediaPlayer &player);
// Открыть поток; pattern пуст - параметры плеера по умолчанию. false - плеер не запустился.
bool open(const MediaPlayer &player, const QString &pattern, const PlayerStream &stream);

// Тесты: запуск подменяется, настоящие программы не стартуют; пустая функция возвращает обычный запуск.
using Launcher = std::function<bool(const QString &program, const QStringList &arguments)>;
void setLauncher(Launcher launcher);

} // namespace mediaplayers
} // namespace dno
