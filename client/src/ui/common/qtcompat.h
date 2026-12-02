#pragma once

// Различия API Qt, которые решаются без условной компиляции, описаны здесь, чтобы их не повторяли:
//  - QCheckBox: сигнал checkStateChanged есть с Qt 6.7, а toggled(bool) - во всех версиях и для
//    двухпозиционного флажка равнозначен (три состояния в клиенте не используются): подключать toggled.
//  - Смена фильтра прокси-модели: dno::FilterProxyModel (filterproxy.h).
//  - Приватный API QtCore (QZipReader/QZipWriter) привязывает клиента к версии Qt системы, поэтому у
//    пакета свой выпуск для каждой (docs/BUILD.md).
#include <QtGlobal>

static_assert(QT_VERSION >= QT_VERSION_CHECK(6, 6, 0), "Клиенту нужна Qt 6.6 или новее");
