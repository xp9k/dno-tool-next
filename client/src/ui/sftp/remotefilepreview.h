#pragma once

// Редактор удалённого файла окна «Обмен файлами»: кодировка и окончания строк без
// потери байтов, сохранение на сервер с проверкой изменений, локальная копия.
// Байты читает и пишет ядро (/sftp/sessions/{id}/text/*), текст - здесь.

#include <QByteArray>
#include <QDialog>
#include <QPair>
#include <QString>
#include <QStringList>

#include <optional>

class QAction;
class QJsonObject;
class QLabel;
class QPushButton;

namespace dno {

class CoreConnection;
class ScriptEditor;

// Кодировки, которые предлагает окно выбора (порядок важен: по умолчанию cp1251).
QStringList remoteTextEncodings();
// Язык подсветки по имени файла.
QString syntaxLanguage(const QString &filename);

// Кодировка, метка порядка байтов и единый вид окончаний строк (пусто - смешанные).
struct RemoteTextFormat {
    QString encoding = QStringLiteral("utf-8");
    QByteArray bom;
    std::optional<QString> newline = QStringLiteral("\n");

    // Декодировать строго; ошибка - текст в error (как у кодеков Python), nullopt.
    static std::optional<QPair<QString, RemoteTextFormat>> decode(const QByteArray &data, const QString &encoding,
                                                                  QString *error);
    // Кодировать строго; ошибка - пустой результат и текст в error.
    std::optional<QByteArray> encode(const QString &text, QString *error) const;
};

class RemoteFilePreviewDialog : public QDialog
{
    Q_OBJECT

public:
    RemoteFilePreviewDialog(const QString &filename, const QString &remotePath, CoreConnection *connection,
                            const QString &sessionPath, QWidget *parent = nullptr);

    ScriptEditor *scriptEditor() const { return m_editor; }
    QLabel *fileStatus() const { return m_status; }
    QAction *remoteAction() const { return m_remoteAction; }
    QAction *localAction() const { return m_localAction; }
    QAction *reloadAction() const { return m_reloadAction; }
    QPushButton *saveButton() const { return m_saveButton; }
    QPushButton *closeButton() const { return m_closeButton; }
    bool loaded() const { return m_loaded; }
    bool busy() const { return m_busy; }
    const RemoteTextFormat &format() const { return m_format; }
    QByteArray baseline() const { return m_baseline; }
    QString content() const;

    void reloadFile();
    bool saveToRemote();
    bool saveFile();
    // Установить байты файла: декодирование, при ошибке - выбор кодировки.
    bool installBytes(const QByteArray &data);
    // Окно с уже известным содержимым (без загрузки с сервера): байты и доступность действий.
    void loadContent(const QByteArray &data);

public slots:
    void done(int result) override;
    void reject() override;
    void accept() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    bool isModified() const;
    void setBusy(bool busy);
    void updateWindowTitle();
    std::optional<QByteArray> encodedContent();
    bool startSave(const QByteArray &data, bool force);
    void onSaved(const QByteArray &data, const QJsonObject &reply, bool force);
    bool canClose(int result);

    QString m_filename;
    QString m_remotePath;
    CoreConnection *m_connection;
    QString m_sessionPath;
    ScriptEditor *m_editor = nullptr;
    QLabel *m_status = nullptr;
    QAction *m_remoteAction = nullptr;
    QAction *m_localAction = nullptr;
    QAction *m_reloadAction = nullptr;
    QPushButton *m_saveButton = nullptr;
    QPushButton *m_closeButton = nullptr;
    RemoteTextFormat m_format;
    QByteArray m_baseline;
    bool m_loaded = false;
    bool m_busy = false;
    std::optional<int> m_closePending;
};

} // namespace dno
