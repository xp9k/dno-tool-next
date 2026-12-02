// Загрузчик клиента (Windows): dno-tool.exe в корне программы, всё остальное - в bin.
//
// Приложение подключено к DLL Qt неявно, и загрузчик Windows ищет их до входа в main:
// рядом с exe, а не в подкаталоге. Поэтому в корне лежит маленький exe без зависимостей
// (рантайм собран статически): он добавляет bin к поиску DLL и вызывает клиента из
// bin\dno-tool-app.dll. Процесс остаётся процессом dno-tool.exe: имя файла записывает в
// блокировку `QLockFile`, по нему ядро узнаёт клиента, а Qt ищет qt.conf, ассеты и
// dno-core.exe рядом с ним.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace {

std::string toUtf8(const std::wstring &text)
{
    if (text.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring programDir()
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0)
            return {};
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

void showError(const std::wstring &text)
{
    MessageBoxW(nullptr, text.c_str(), L"DNO Tool", MB_OK | MB_ICONERROR);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    const std::wstring dir = programDir();
    if (dir.empty()) {
        showError(L"Не удалось определить папку программы.");
        return 1;
    }
    const std::wstring bin = dir + L"\\bin";
    // Зависимости самой библиотеки клиента и плагинов Qt ищутся в bin.
    SetDllDirectoryW(bin.c_str());
    const std::wstring library = bin + L"\\dno-tool-app.dll";
    HMODULE app = LoadLibraryExW(library.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!app) {
        showError(L"Не удалось загрузить " + library + L"\nКод ошибки: " + std::to_wstring(GetLastError()));
        return 1;
    }
    using Entry = int (*)(int, char **);
    const auto entry = reinterpret_cast<Entry>(reinterpret_cast<void *>(GetProcAddress(app, "dnoRunApp")));
    if (!entry) {
        showError(L"В dno-tool-app.dll нет точки входа dnoRunApp.");
        return 1;
    }

    // Аргументы - в UTF-8, как их ждёт клиент.
    int count = 0;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &count);
    std::vector<std::string> storage;
    for (int i = 0; wide && i < count; ++i)
        storage.push_back(toUtf8(wide[i]));
    if (wide)
        LocalFree(wide);
    std::vector<char *> argv;
    for (std::string &argument : storage)
        argv.push_back(argument.data());
    argv.push_back(nullptr);
    return entry(static_cast<int>(storage.size()), argv.data());
}
