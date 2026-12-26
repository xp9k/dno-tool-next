#pragma once

#include <QJsonObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>

namespace dno {

// Параметры, которые нужны только приложению (внешний вид, подписи, сортировка, карта сети, просмотр
// камер): хранятся в config.conf пользователя, раздел [ui.settings], у каждого пользователя свои, при любом
// месте хранения данных. Ядру они не нужны и в его документе настроек не лежат: ядро хранит только то, без
// чего не работает (SSH, сеть, камеры, веб, ноды, Veyon, миниатюры). Значения читаемы: `theme=github-dark`,
// `host_captions=["name", "host"]`. Файл и формат - как у ViewState (ViewState::fileName, configfile).
class ClientSettings
{
public:
    ClientSettings();

    QVariant value(const QString &key, const QVariant &fallback = {}) const;
    QString string(const QString &key, const QString &fallback = {}) const;
    bool boolean(const QString &key, bool fallback) const;
    int integer(const QString &key, int fallback) const;
    double number(const QString &key, double fallback) const;
    // Список строк; нет ключа или значение не список - fallback.
    QStringList stringList(const QString &key, const QStringList &fallback = {}) const;
    bool contains(const QString &key) const;

    void setValue(const QString &key, const QVariant &value);
    void setValues(const QVariantMap &values);
    // Удалить все клиентские параметры (тесты, сброс).
    void clear();

private:
    mutable QSettings m_settings;
};

// Просмотр камер: плеер и параметры встроенного просмотра (ядру не нужны; в документе камер ядра их нет).
// Ключи в ответе совпадают с прежними именами: player, preview_transport, preview_decoding, preview_fps,
// preview_resolution; preview_output - вывод видео (gpu - Qt Quick, cpu - изображение). Декодер и вывод
// применяются при запуске программы. player_args - параметры запуска плеера (шаблон, ui/common/mediaplayers.h),
// пусто - параметры этого плеера по умолчанию.
QJsonObject cameraViewSettings();

// Карта сети: параметры скана и вид окна нужны только окну, скан получает их в теле запроса. Читаются с проверкой
// диапазонов; повреждённое значение - по умолчанию. В ядре остаются размеры пулов скана (topology_threads,
// topology_trace_threads: они определяют нагрузку на машину) и подписи узлов (записи таблицы, общие для всех).
QJsonObject topologySettings();
void saveTopologySettings(const QJsonObject &values);
void saveCameraViewSettings(const QJsonObject &values);

} // namespace dno
