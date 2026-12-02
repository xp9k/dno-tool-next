#include "ui/common/viewstate.h"

#include "protocol/configfile.h"
#include "protocol/paths.h"

namespace dno {

namespace {

QString &overrideFile()
{
    static QString path;
    return path;
}

} // namespace

QString ViewState::fileName()
{
    return overrideFile().isEmpty() ? paths::userConfigFile() : overrideFile();
}

void ViewState::setFileName(const QString &path)
{
    overrideFile() = path;
}

// Файл и формат заданы явно: QSettings(org, app) писал бы в реестр Windows и в ~/.config.
ViewState::ViewState() : m_settings(fileName(), configfile::settingsFormat()) {}

QVariantMap ViewState::load(const QString &id) const
{
    // Иное значение (не словарь) считается отсутствующим, вид берётся по умолчанию.
    return m_settings.value(QStringLiteral("ViewState/") + id).toMap();
}

QVariant ViewState::get(const QString &id, const QString &key, const QVariant &fallback) const
{
    const QVariantMap map = load(id);
    return map.contains(key) ? map.value(key) : fallback;
}

void ViewState::set(const QString &id, const QString &key, const QVariant &value)
{
    QVariantMap map = load(id);
    map.insert(key, value);
    m_settings.setValue(QStringLiteral("ViewState/") + id, map);
}

void ViewState::setMap(const QString &id, const QVariantMap &map)
{
    m_settings.setValue(QStringLiteral("ViewState/") + id, map);
}

} // namespace dno
