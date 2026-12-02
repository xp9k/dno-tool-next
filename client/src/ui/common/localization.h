#pragma once

class QCoreApplication;
class QTranslator;

namespace dno {

// Русский перевод стандартных элементов Qt (кнопки QMessageBox, QDialogButtonBox, QFileDialog,
// QColorDialog, контекстные меню полей ввода). Сначала берётся qtbase_ru из каталога переводов
// Qt системы (в МОС его ставит пакет переводов Qt), иначе файл из ассетов клиента
// (`assets/translations/qtbase_ru.qm`, windeployqt запускается без переводов, а в Qt для
// Windows их нет). Переводчик принадлежит приложению. nullptr - перевод не найден.
QTranslator *installQtTranslation(QCoreApplication &app);

} // namespace dno
