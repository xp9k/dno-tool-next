#pragma once

#include <QSettings>
#include <QString>
#include <QVariant>
#include <QVariantMap>

namespace dno {

// Сохранение вида окон и настроек вида: тот же config.conf в каталоге данных программы (~/.dno-tool),
// разделы [ui.*] (формат - protocol/configfile.h), ключи ViewState/<id>. Значение - словарь
// QVariantMap. Реестр и ~/.config не используются. Тесты и снимки задают свой файл (setFileName).
class ViewState
{
public:
    ViewState();

    // Файл настроек вида: по умолчанию <каталог пользователя>/config.conf.
    static QString fileName();
    static void setFileName(const QString &path);

    QVariant get(const QString &id, const QString &key, const QVariant &fallback = {}) const;
    void set(const QString &id, const QString &key, const QVariant &value);
    // Словарь целиком: чтение и замена (окна, которые сохраняют вид одним значением).
    QVariantMap map(const QString &id) const { return load(id); }
    void setMap(const QString &id, const QVariantMap &map);

private:
    QVariantMap load(const QString &id) const;
    mutable QSettings m_settings;
};

} // namespace dno
