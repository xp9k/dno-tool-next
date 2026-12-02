#pragma once

namespace dno {

// Режим --tray-helper: процесс пользователя сеанса, который показывает значок в трее по
// строкам JSON из stdin и отвечает строками JSON в stdout (протокол - в ui/main/tray.h).
// Возвращает код выхода; на системах без POSIX сразу 1.
int runTrayHelper();

} // namespace dno
