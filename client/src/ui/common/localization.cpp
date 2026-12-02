#include "ui/common/localization.h"

#include "ui/common/assets.h"

#include <QCoreApplication>
#include <QDebug>
#include <QLibraryInfo>
#include <QLocale>
#include <QTranslator>

namespace dno {

QTranslator *installQtTranslation(QCoreApplication &app)
{
    auto *translator = new QTranslator(&app);
    const QLocale russian(QLocale::Russian);
    if (!translator->load(russian, QStringLiteral("qtbase"), QStringLiteral("_"),
                          QLibraryInfo::path(QLibraryInfo::TranslationsPath))
        && !translator->load(QStringLiteral("qtbase_ru"), assetPath(QStringLiteral("translations")))) {
        qWarning() << "Не удалось загрузить русский перевод Qt";
        delete translator;
        return nullptr;
    }
    app.installTranslator(translator);
    return translator;
}

} // namespace dno
