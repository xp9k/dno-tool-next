#include "ui/common/statusbar.h"

#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QPainter>
#include <QPixmap>
#include <QRandomGenerator>
#include <QSizeGrip>
#include <QStringList>

namespace dno {

namespace {

// Пулы каомодзи по состояниям.
const QHash<QString, QStringList> &statePools()
{
    static const QHash<QString, QStringList> pools{
        {QStringLiteral("idle"),
         {QStringLiteral("・ω・"), QStringLiteral("( ･ω･ )"), QStringLiteral("(￣ω￣)"), QStringLiteral("╮(╯▽╰)╭"),
          QStringLiteral("¬‿¬"), QStringLiteral("¯\\_(ツ)_/¯")}},
        {QStringLiteral("busy"),
         {QStringLiteral("(⌐■_■)"), QStringLiteral("┌(・。・)┘♪"), QStringLiteral("Ψ(⇀‸↼‶)Ψ"),
          QStringLiteral("(ง'̀-'́)ง"), QStringLiteral("(⊙_⊙)"), QStringLiteral("(・_・;)")}},
        {QStringLiteral("ok"),
         {QStringLiteral("(◕‿◕)"), QStringLiteral("Ψ( ▽‿)Ψ"), QStringLiteral("(￣‿￣)ノ"), QStringLiteral("(•̀ᴗ•́)و"),
          QStringLiteral("(≧▽≦)"), QStringLiteral("(๑˃ᴗ˂)ﻭ")}},
        {QStringLiteral("error"),
         {QStringLiteral("(╯°□°)╯︵ ┻━┻"), QStringLiteral("╥﹏╥"), QStringLiteral("(T_T)"), QStringLiteral("(×﹏×)"),
          QStringLiteral("(￢_￢;)"), QStringLiteral("(;´д`)")}},
    };
    return pools;
}

const QHash<QString, QStringList> &moodPools()
{
    static const QHash<QString, QStringList> pools{
        {QStringLiteral("lock"),
         {QStringLiteral("(￢_￢)"), QStringLiteral("(－‿－)"), QStringLiteral("(￣へ￣)"), QStringLiteral("(¬_¬)"),
          QStringLiteral("(ｏ・_・)ノ")}},
        {QStringLiteral("power"),
         {QStringLiteral("(－.－) zzZ"), QStringLiteral("(x_x)"), QStringLiteral("(‐^‐)bZz"), QStringLiteral("∑(ﾟ＊ﾟ;)"),
          QStringLiteral("(-.-) Zzz...")}},
        {QStringLiteral("wake"), {QStringLiteral("( ＾▽＾)／"), QStringLiteral("┗(＾0＾)┓"), QStringLiteral("(⊙_◎)")}},
        {QStringLiteral("bulk"),
         {QStringLiteral("Ψ(ò_óˇ)Ψ"), QStringLiteral("(ง •̀_•́)ง"), QStringLiteral("ヽ(｀Д´)ﾉ"),
          QStringLiteral("(•̀ᴗ•́)و ̑̑")}},
    };
    return pools;
}

QColor stateColor(const QString &state)
{
    if (state == QLatin1String("busy"))
        return QColor(0x1e, 0x88, 0xe5);
    if (state == QLatin1String("ok"))
        return QColor(0x43, 0xa0, 0x47);
    if (state == QLatin1String("error"))
        return QColor(0xe5, 0x39, 0x35);
    return QColor(0x88, 0x88, 0x88);
}

QPixmap dot(const QColor &color, qreal dpr)
{
    QPixmap pm(QSize(14, 14) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter painter(&pm);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(2, 2, 10, 10));
    return pm;
}

} // namespace

StatusBarFrame::StatusBarFrame(QWidget *parent) : QFrame(parent)
{
    setFrameShape(QFrame::StyledPanel);
    setFixedHeight(22);
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 1, 4, 1);
    layout->setSpacing(6);

    m_label = new QLabel(QStringLiteral("Готово"));
    m_label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_label->setMinimumWidth(1);
    layout->addWidget(m_label, 1);

    m_kaomoji = new QLabel;
    m_kaomoji->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_kaomoji->setFont(QFont(QStringLiteral("MS Gothic")));
    layout->addWidget(m_kaomoji);

    m_indicator = new QLabel;
    m_indicator->setFixedSize(14, 14);
    m_indicator->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    layout->addWidget(m_indicator);

    layout->addWidget(new QSizeGrip(this));

    m_resetTimer.setSingleShot(true);
    connect(&m_resetTimer, &QTimer::timeout, this, [this] { setStatus(m_idleText, QStringLiteral("idle")); });
    setStatus(m_idleText, QStringLiteral("idle"));
}

QString StatusBarFrame::pickKaomoji(const QString &state, const QString &mood, const QString &prev)
{
    QStringList pool = moodPools().value(mood);
    if (pool.isEmpty())
        pool = statePools().value(state);
    if (pool.isEmpty())
        return {};
    if (pool.size() > 1)
        pool.removeAll(prev);
    return pool.at(QRandomGenerator::global()->bounded(static_cast<int>(pool.size())));
}

void StatusBarFrame::setStatus(const QString &text, const QString &state, const QString &hint, const QString &mood)
{
    m_fullText = text;
    m_hint = hint;
    const bool changed = state != m_state || m_kaomoji->text().isEmpty();
    m_state = state;
    updateElided();
    m_indicator->setPixmap(dot(stateColor(state), devicePixelRatioF()));
    if (m_kaomojiEnabled && (changed || !mood.isEmpty())) {
        m_lastKaomoji = pickKaomoji(state, mood, m_lastKaomoji);
        m_kaomoji->setText(m_lastKaomoji);
    }
    m_kaomoji->setVisible(m_kaomojiEnabled);
    if (state == QLatin1String("ok"))
        m_resetTimer.start(3000);
    else if (state == QLatin1String("error"))
        m_resetTimer.start(6000);
    else
        m_resetTimer.stop();
}

void StatusBarFrame::setIdleText(const QString &text)
{
    m_idleText = text;
    if (m_state == QLatin1String("idle"))
        setStatus(text, QStringLiteral("idle"));
}

void StatusBarFrame::setKaomojiEnabled(bool enabled)
{
    m_kaomojiEnabled = enabled;
    m_kaomoji->setVisible(enabled);
}

void StatusBarFrame::resizeEvent(QResizeEvent *event)
{
    QFrame::resizeEvent(event);
    updateElided();
}

void StatusBarFrame::updateElided()
{
    const QFontMetrics fm(m_label->font());
    const int width = qMax(1, m_label->width());
    const QString elided = fm.elidedText(m_fullText, Qt::ElideRight, width);
    m_label->setText(elided);
    m_label->setToolTip(!m_hint.isEmpty() ? m_hint : (elided != m_fullText ? m_fullText : QString()));
}

} // namespace dno
