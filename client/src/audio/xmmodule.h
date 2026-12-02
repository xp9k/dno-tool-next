#pragma once

// Модуль FastTracker 2 (XM 1.04): разбор файла и синтез звука без Qt Multimedia.
//
// Поддерживаются 8- и 16-битные сэмплы, петли вперёд и «туда-обратно», огибающие громкости
// и панорамы с сустейном и петлёй, затухание, автовибрато инструмента, линейные и амигийские
// периоды, колонка громкости и эффекты 0-F, G, H, K, L, P, R, X. Тремор (T) и глиссандо не
// воспроизводятся. Порядок арпеджио и ограничения громкости повторяют FastTracker 2.
//
// Синтез идёт по тикам: в начале тика пересчитываются эффекты, затем тик смешивается с
// линейной интерполяцией. Громкость голоса меняется плавно в пределах тика, а прерванная
// нота затухает за FadeFrames отсчётов: без этого на смене нот слышны щелчки.

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>
#include <vector>

namespace dno::xm {

inline constexpr int NoteOff = 97;
inline constexpr int FadeFrames = 256;

// Огибающая: точки (тик, значение 0..64), сустейн и петля по индексам точек (-1 - нет).
struct Envelope {
    std::vector<std::pair<int, int>> points;
    bool enabled = false;
    int sustain = -1;
    int loopStart = -1;
    int loopEnd = -1;

    double value(int tick) const;
    // Следующий тик: стоит на сустейне, пока нота не отпущена.
    int advance(int tick, bool keyOn) const;
};

// Сэмпл во float; петля «туда-обратно» развёрнута в обычную. data длиннее length на один
// защитный отсчёт для интерполяции; loopLength == 0 - сэмпл без петли.
struct Sample {
    QString name;
    std::vector<float> data;
    int length = 0;
    int loopStart = 0;
    int loopLength = 0;
    int volume = 0;
    int finetune = 0;
    int panning = 128;
    int relativeNote = 0;
};

struct Instrument {
    QString name;
    QByteArray keymap;  // 96 номеров сэмплов по нотам
    std::vector<Sample> samples;
    Envelope volumeEnvelope;
    Envelope panningEnvelope;
    int vibratoType = 0;
    int vibratoSweep = 0;
    int vibratoDepth = 0;
    int vibratoRate = 0;
    int fadeout = 0;
};

struct Pattern {
    int rows = 64;
    QByteArray cells;  // rows * channels * 5: нота, инструмент, громкость, эффект, параметр
};

struct Module {
    QString title;
    QString tracker;
    bool linear = true;
    int channels = 0;
    std::vector<int> orders;
    int restart = 0;
    int speed = 6;
    int bpm = 125;
    std::vector<Pattern> patterns;
    std::vector<Instrument> instruments;
    QStringList sampleNames;

    // Строки авторства: название, непустые имена инструментов и сэмплов (по традиции
    // трекеров там пишут автора, год и приветы) и программа, в которой модуль сделан.
    QStringList credits() const;
};

// Разобрать модуль; при ошибке пусто и текст в error.
std::optional<Module> parse(const QByteArray &data, QString *error = nullptr);
// Прочитать файл модуля; нет файла или он повреждён - пусто.
std::optional<Module> load(const QString &path, QString *error = nullptr);

// Синтез модуля в стерео float, песня повторяется бесконечно. Один рендерер - один поток.
class Renderer
{
public:
    explicit Renderer(std::shared_ptr<const Module> module, int sampleRate = 44100, double amplification = 0.35);

    // Следующие frames стереокадров (чередование L, R) в out, значения в пределах [-1, 1].
    void render(float *out, int frames);
    std::vector<float> render(int frames);
    // Сколько раз песня доиграла до конца.
    int loops() const { return m_loops; }
    // Текущая позиция: номер в порядке шаблонов и строка.
    std::pair<int, int> position() const { return {m_order, m_row}; }
    // Кадры, синтезированные с начала (в том числе ещё не выданные render).
    qint64 synthesizedFrames() const { return m_synthesized; }
    int sampleRate() const { return m_sampleRate; }

private:
    struct Fade {
        const Sample *sample;
        double pos;
        double step;
        double gainL;
        double gainR;
    };
    struct Delayed {
        int note, inst, vol, effect, param;
    };
    struct Channel {
        const Instrument *instrument = nullptr;
        const Sample *sample = nullptr;
        double period = 0.0;
        double targetPeriod = 0.0;
        int portaSpeed = 0;
        int volume = 0;
        int panning = 128;
        double outPeriod = 0.0;
        int outVolume = 0;
        bool active = false;
        double pos = 0.0;
        double gainL = 0.0;
        double gainR = 0.0;
        std::vector<Fade> fades;
        bool keyOn = false;
        int fadeVolume = 32768;
        int volEnvTick = 0;
        int panEnvTick = 0;
        int autovibPos = 0;
        int autovibTicks = 0;
        int vibPos = 0;
        int vibSpeed = 0;
        int vibDepth = 0;
        int vibWave = 0;
        int tremPos = 0;
        int tremSpeed = 0;
        int tremDepth = 0;
        int tremWave = 0;
        int effect = 0;
        int param = 0;
        int volcmd = 0;
        std::optional<Delayed> delayed;
        int loopRow = 0;
        int loopCount = 0;
        int retrigCount = 0;
        int memVolSlide = 0;
        int memPortaUp = 0;
        int memPortaDown = 0;
        int memFineUp = 0;
        int memFineDown = 0;
        int memXfineUp = 0;
        int memXfineDown = 0;
        int memOffset = 0;
        int memPanSlide = 0;
        int memGlobalSlide = 0;
        int memFineVolUp = 0;
        int memFineVolDown = 0;
        int memRetrig = 0;
    };

    const Pattern &patternAt(int order) const;
    void setOrder(int order);
    void advanceRow();
    void renderTick();
    void readRow();
    double notePeriod(int note, int finetune) const;
    double frequency(double period) const;
    void startFade(Channel &channel);
    void restartSample(Channel &channel, int offset = 0);
    void keyOff(Channel &channel);
    void trigger(Channel &channel, int note, int inst, int vol, int effect, int param);
    void rowEffects(Channel &channel, int vol, int effect, int param);
    void extendedRowEffect(Channel &channel, int hi, int lo);
    void volumeSlide(Channel &channel);
    void tonePorta(Channel &channel);
    void vibrato(Channel &channel);
    void tickEffects(Channel &channel, int tick);
    void mixChannel(Channel &channel, float *out, int frames);
    static double autoVibrato(Channel &channel, const Instrument &instrument);

    std::shared_ptr<const Module> m_module;
    int m_sampleRate;
    double m_amplification;
    int m_loops = 0;
    std::vector<Channel> m_channels;
    int m_speed;
    int m_bpm;
    int m_globalVolume = 64;
    int m_tick = 0;
    int m_row = 0;
    int m_order = 0;
    const Pattern *m_pattern = nullptr;
    Pattern m_emptyPattern;
    int m_patternDelay = 0;
    int m_delayPass = 0;
    std::optional<int> m_jumpOrder;
    std::optional<int> m_breakRow;
    std::optional<int> m_loopJump;
    double m_frameCarry = 0.0;
    std::vector<float> m_pending;  // стерео с чередованием
    std::size_t m_pendingStart = 0;
    qint64 m_synthesized = 0;
};

} // namespace dno::xm
