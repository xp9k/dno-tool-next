#pragma once

#include <QString>

namespace dno {

// Каталог ассетов клиента: `assets` рядом с исполняемым файлом (сборка), иначе
// `client/assets` исходников (разработка, задаётся CMake). Ассеты обновляет
// scripts/sync_assets.py.
QString assetsDir();
QString assetPath(const QString &relative);

} // namespace dno
