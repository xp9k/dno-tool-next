#pragma once

// «Восстановить из образа» редактора разделов: раздел из образа .dnoimg (сохранённого клонированием)
// на выбранный раздел хоста или в выбранное свободное место. Окно открывает образ
// (POST /clone/images/open), даёт выбрать раздел образа и способ (заменить раздел, дописать файлы в
// его ФС или создать раздел в свободном месте) и проверяет выбор планом клонирования
// (POST /clone/plan, одна цель, выбор закреплён pins): пункты способа - варианты плана для этой
// цели, недоступный - с причиной. Запуск - клонирование из образа (runBody), его ведёт редактор.

#include <QDialog>
#include <QJsonObject>
#include <QString>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace dno {

class CoreConnection;
class HintLabel;

class RestoreImageDialog : public QDialog
{
    Q_OBJECT

public:
    struct Target {
        QString iid;
        QString host;     // имя хоста для текстов
        QString device;   // раздел хоста; пусто - свободное место
        QString disk;
        qint64 start = 0;
        qint64 size = 0;
        QString fstype;
        QString label;
        QString mount;    // точка из /etc/fstab
        QString text;     // цель словами
    };

    RestoreImageDialog(CoreConnection *connection, const Target &target, const QString &imageDir,
                       QWidget *parent = nullptr);

    // Открыть файл образа; пусто - окно выбора файла.
    void openImage(const QString &path = {});
    // Ответ ядра на открытие образа и на план (тесты задают их без ядра).
    void applyImage(const QJsonObject &summary);
    void applyPlan(const QJsonObject &plan);

    // План подтвердил выбор: можно восстанавливать.
    bool isReady() const { return m_ready; }
    // Тело запуска клонирования из образа без run_id.
    QJsonObject runBody() const;
    QString confirmText() const;
    QString imageDir() const { return m_imageDir; }
    QString imageId() const { return m_imageId; }
    QString choice() const { return m_choice; }

    QComboBox *partitionBox() const { return m_partition; }
    QComboBox *methodBox() const { return m_method; }
    QCheckBox *rebootBox() const { return m_reboot; }
    QPushButton *restoreButton() const { return m_restore; }
    HintLabel *hint() const { return m_hint; }

public slots:
    void accept() override;

private:
    void requestPlan();
    bool relevant(const QString &value) const;
    void setNotReady(const QString &reason);

    CoreConnection *m_connection;
    Target m_target;
    QString m_imageDir;
    QString m_imageId;
    QString m_imageName;
    QString m_choice;      // выбор, закреплённый в плане
    QString m_sentChoice;  // выбор последнего запроса плана
    QString m_planHash;
    QJsonObject m_row;
    int m_planSeq = 0;
    bool m_ready = false;
    bool m_syncing = false;

    QLineEdit *m_path = nullptr;
    QComboBox *m_partition = nullptr;
    QLabel *m_targetText = nullptr;
    QComboBox *m_method = nullptr;
    QCheckBox *m_reboot = nullptr;
    HintLabel *m_hint = nullptr;
    QPushButton *m_restore = nullptr;
};

} // namespace dno
