#pragma once

// Проверка устройств аппаратного декодирования для просмотра камер: драйвер открывается так же,
// как его откроет FFmpeg в Qt Multimedia. Библиотеки (libva, libcuda, d3d11) загружаются только на
// время проверки, у программы зависимостей от них нет. Проверка медленная (инициализация драйвера
// видеокарты): идёт в фоновом потоке, результат запоминается на время работы программы.

#include <QString>

namespace dno {

struct DecoderProbe {
    bool available = false;
    QString reason;  // недоступно: почему; доступно: что найдено (драйвер, видеокарта)
};

// value - вариант из previewDecoders(): vaapi, cuda, d3d11va. Остальные считаются доступными.
DecoderProbe probePreviewDecoder(const QString &value);

} // namespace dno
