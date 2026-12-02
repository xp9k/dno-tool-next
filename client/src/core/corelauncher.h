#pragma once

#include <QString>
#include <QStringList>

namespace dno {

// Запуск процесса ядра. Клиент знает только команду запуска и каталог данных.
//
// Ядро, запущенное программой, живёт, пока работает она (--owner-pid): закрытие или
// падение программы завершает и его. Постоянно работающее ядро - только системная служба.
class CoreLauncher
{
public:
    explicit CoreLauncher(QString base);

    // Команда запуска по порядку: DNO_CORE_COMMAND, dno-core рядом с клиентом,
    // Python из .venv репозитория (сборка с DNO_DEV_CORE). Пусто - запускать нечем.
    QStringList command() const;
    // Рабочий каталог процесса ядра (корень репозитория в режиме разработки).
    QString workingDirectory() const;
    // Аргументы ядра: место хранения и PID этой программы.
    QStringList arguments() const;
    // Запустить ядро отдельным процессом без окна; при ошибке текст в error.
    bool spawn(QString *error = nullptr) const;

    QString base() const { return m_base; }
    // Каталог данных - системный (тогда сначала ищется служба ядра).
    bool isSystem() const;

private:
    QString m_base;
};

} // namespace dno
