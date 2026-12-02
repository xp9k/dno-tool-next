#include "ui/common/assets.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

namespace dno {

QString assetsDir()
{
    static const QString dir = [] {
        const QString bundled = QCoreApplication::applicationDirPath() + QStringLiteral("/assets");
        if (QFileInfo::exists(bundled + QStringLiteral("/themes/manifest.json")))
            return bundled;
#ifdef DNO_DEV_ASSETS_DIR
        return QStringLiteral(DNO_DEV_ASSETS_DIR);
#else
        return bundled;
#endif
    }();
    return dir;
}

QString assetPath(const QString &relative)
{
    return assetsDir() + QLatin1Char('/') + relative;
}

} // namespace dno
