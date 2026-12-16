#pragma once

// Плашка передачи файлов поверх окна VNC: одна на передачу, сколько бы файлов в ней ни было.
// Заголовок (куда копируется), строка «Файл 3 из 10: имя», полоса хода и «45,2 МиБ из 120 МиБ».
// Кнопка с крестиком во время передачи отменяет её, после итога закрывает плашку.
// Та же плашка предлагает большие файлы с хоста кнопкой действия.

#include "vnc/clipfiles.h"

#include <QFrame>

class QLabel;
class QProgressBar;
class QPushButton;
class QTimer;
class QToolButton;

namespace dno {

// «45,2 МиБ», «812 Б».
QString formatTransferBytes(qint64 bytes);
// «3 файла», «1 файл и 2 папки».
QString formatTransferCount(qint64 files, qint64 dirs);

class TransferToast : public QFrame
{
    Q_OBJECT

public:
    // Итог без ошибки скрывается сам.
    static constexpr int HideAfterMs = 6000;

    explicit TransferToast(QWidget *parent = nullptr);

    void showStatus(const vnc::TransferStatus &status);
    // Предложение файлов с хоста, которые окно не копирует само (большие).
    void showOffer(const vnc::FilesOffer &offer);
    // Пояснение под заголовком (например, «вставлено на хосте» вместо подсказки вставить).
    void setDetail(const QString &detail);

    int transferId() const { return m_id; }
    bool isRunning() const { return m_running; }
    bool isOffer() const { return m_offer; }
    QString title() const;
    QString detail() const;
    QString bytes() const;
    QToolButton *closeButton() const { return m_close; }
    QPushButton *actionButton() const { return m_action; }

signals:
    // Крестик: отменить передачу (running) или закрыть плашку.
    void closeClicked(bool running);
    void actionClicked();
    // Плашка скрыта (крестиком или по таймеру): окно её удаляет.
    void dismissed();

private:
    void setTexts(const QString &title, const QString &detail, const QString &bytes);
    void setTone(const QString &state);

    int m_id = 0;
    bool m_running = false;
    bool m_offer = false;
    QLabel *m_title = nullptr;
    QLabel *m_detail = nullptr;
    QLabel *m_bytes = nullptr;
    QProgressBar *m_progress = nullptr;
    QToolButton *m_close = nullptr;
    QPushButton *m_action = nullptr;
    QTimer *m_hide = nullptr;
};

} // namespace dno
