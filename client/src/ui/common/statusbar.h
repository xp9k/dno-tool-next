#pragma once

#include <QFrame>
#include <QString>
#include <QTimer>

class QLabel;

namespace dno {

// Строка состояния главного окна:
// [текст, растягивается] [каомодзи] [точка 14x14] [QSizeGrip], высота 22.
// Состояния idle/busy/ok/error; ok сбрасывается в idle через 3 с, error - через 6 с.
class StatusBarFrame : public QFrame
{
    Q_OBJECT

public:
    explicit StatusBarFrame(QWidget *parent = nullptr);

    void setStatus(const QString &text, const QString &state = QStringLiteral("idle"),
                   const QString &hint = {}, const QString &mood = {});
    void setKaomojiEnabled(bool enabled);
    bool kaomojiEnabled() const { return m_kaomojiEnabled; }
    QString text() const { return m_fullText; }
    QString state() const { return m_state; }
    // Текст простоя: «Готово» или «Отмечено: N хостов».
    void setIdleText(const QString &text);

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateElided();
    static QString pickKaomoji(const QString &state, const QString &mood, const QString &prev);

    QLabel *m_label;
    QLabel *m_kaomoji;
    QLabel *m_indicator;
    QString m_fullText;
    QString m_hint;
    QString m_state = QStringLiteral("idle");
    QString m_idleText = QStringLiteral("Готово");
    QString m_lastKaomoji;
    bool m_kaomojiEnabled = true;
    QTimer m_resetTimer;
};

} // namespace dno
