#pragma once

// Фоновая музыка из модуля XM через QAudioSink. Синтез (xm::Renderer) идёт в GUI-потоке по
// таймеру: тик модуля занимает доли миллисекунды, а буфер устройства держит около 250 мс,
// так что короткие задержки GUI не слышны (режим push, данные пишет таймер). Нет устройства
// вывода, неподдерживаемый формат или битый файл - музыка просто не играет.

#include "audio/xmmodule.h"

#include <QAudioFormat>
#include <QObject>
#include <QTimer>

#include <deque>
#include <memory>

class QAudioSink;
class QIODevice;

namespace dno {

// Процесс root с XDG_RUNTIME_DIR пользователя: звуковой сервер его сеанса через PULSE_SERVER
// (libpulse не ищет сервер в каталоге чужого владельца).
void allowRootPulseAccess();

class ModuleMusicPlayer : public QObject
{
    Q_OBJECT

public:
    explicit ModuleMusicPlayer(std::shared_ptr<const xm::Module> module, QObject *parent = nullptr, double volume = 0.45);
    ~ModuleMusicPlayer() override;

    bool isPlaying() const { return m_timer.isActive(); }
    // Начать или продолжить с места остановки; false - звук недоступен.
    bool start();
    void stop();
    // Уровень звучащего сейчас фрагмента, 0..1.
    double level();

private:
    bool ensureSink();
    void feed();
    QByteArray encode(const std::vector<float> &audio, int frames) const;
    void rememberLevels(const std::vector<float> &audio, int frames);

    std::shared_ptr<const xm::Module> m_module;
    double m_volume;
    std::unique_ptr<xm::Renderer> m_renderer;
    QAudioSink *m_sink = nullptr;
    QIODevice *m_io = nullptr;
    QAudioFormat::SampleFormat m_format = QAudioFormat::Int16;
    int m_channels = 2;
    int m_rate = 44100;
    int m_frameBytes = 4;
    bool m_failed = false;
    qint64 m_written = 0;
    std::deque<std::pair<qint64, double>> m_levels;
    double m_level = 0.0;
    QTimer m_timer;
};

} // namespace dno
