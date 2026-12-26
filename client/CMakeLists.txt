cmake_minimum_required(VERSION 3.21)

# Версия программы одна: __version__ в protocol/__init__.py (от неё же пакеты и ядро).
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../protocol/__init__.py" DNO_VERSION_LINE REGEX "^__version__ = ")
string(REGEX REPLACE "^__version__ = \"([0-9]+\\.[0-9]+\\.[0-9]+)\".*$" "\\1" DNO_VERSION "${DNO_VERSION_LINE}")
if(NOT DNO_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "Не удалось прочитать версию из protocol/__init__.py: '${DNO_VERSION_LINE}'")
endif()
project(dno_tool_client VERSION ${DNO_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# QZipReader (чтение zip-тем иконок dno-tool) - приватный класс QtCore.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
# Минимум 6.6 (Qt 6.6.2 в МОС 12); код, которому нужна более новая Qt, защищён проверкой QT_VERSION.
find_package(Qt6 6.6 REQUIRED COMPONENTS Core Gui Widgets Network WebSockets Svg Multimedia Quick QuickWidgets Test)
# Приватная часть QtCore (QZipReader): в Qt до 6.11 это цель Qt6::CorePrivate внутри пакета Qt6Core,
# в новых сборках - отдельный пакет.
if(NOT TARGET Qt6::CorePrivate)
    find_package(Qt6 REQUIRED COMPONENTS CorePrivate)
endif()
# zlib для потоков RFB: у Qt со встроенным zlib (Windows, официальные сборки) - его приватный
# модуль, у Qt с системным zlib (дистрибутивы, conda) такого модуля нет - тогда обычная библиотека.
find_package(Qt6 QUIET OPTIONAL_COMPONENTS ZlibPrivate)
if(NOT TARGET Qt6::ZlibPrivate)
    find_package(ZLIB REQUIRED)
endif()
qt_standard_project_setup()

# Корень репозитория: в разработке клиент запускает ядро из его .venv.
get_filename_component(DNO_PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
option(DNO_DEV_CORE "Запускать ядро из .venv репозитория, если рядом нет dno-core" ON)
# Вариант сборки Windows: ON - переносная (все данные в <папка программы>/data, выбора места хранения нет),
# OFF - установленная (системные данные в %ProgramData%/dno-tool). Ядро того же варианта собирается с
# DNO_PORTABLE=1 (scripts/build_win.ps1). Вне Windows не действует.
option(DNO_PORTABLE "Переносная сборка Windows: данные в папке программы" OFF)
# Ассеты dno-tool (темы, иконки): копия в client/assets, scripts/sync_assets.py.
set(DNO_ASSETS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets")

add_library(dnoclient STATIC
    # Контракт API
    src/protocol/hostvalidation.h src/protocol/hostvalidation.cpp
    src/protocol/paths.h src/protocol/paths.cpp
    src/protocol/configfile.h src/protocol/configfile.cpp
    src/protocol/protocol.h
    # Подключение к ядру
    src/core/apiresult.h
    src/core/coreconnection.h src/core/coreconnection.cpp
    src/core/corelauncher.h src/core/corelauncher.cpp
    src/core/servicecontrol.h src/core/servicecontrol.cpp
    src/core/brokerclient.h src/core/brokerclient.cpp
    src/core/storagelocation.h src/core/storagelocation.cpp
    src/core/sessionuser.h src/core/sessionuser.cpp
    src/core/singleinstance.h src/core/singleinstance.cpp
    src/core/tooldata.h src/core/tooldata.cpp
    src/core/discovery.h src/core/discovery.cpp
    # Протокол VNC
    src/vnc/keymap.h src/vnc/keymap.cpp
    src/vnc/rfb.h src/vnc/rfb.cpp
    src/vnc/clipfiles.h src/vnc/clipfiles.cpp
    src/vnc/vncworker.h src/vnc/vncworker.cpp
    # Модули XM
    src/audio/xmmodule.h src/audio/xmmodule.cpp
    # Общее: ассеты, иконки, темы, вид окон, общие виджеты
    src/ui/common/assets.h src/ui/common/assets.cpp
    src/ui/common/localization.h src/ui/common/localization.cpp
    src/ui/common/clientsettings.h src/ui/common/clientsettings.cpp
    src/ui/common/mediaplayers.h src/ui/common/mediaplayers.cpp
    src/ui/settings/coresettings.h src/ui/settings/coresettings.cpp
    src/ui/common/hintlabel.h src/ui/common/hintlabel.cpp
    src/ui/common/recoverystate.h src/ui/common/recoverystate.cpp
    src/ui/common/credentialselector.h src/ui/common/credentialselector.cpp
    src/ui/common/importwarnings.h
    src/ui/common/checkablecombo.h src/ui/common/checkablecombo.cpp
    src/ui/common/centeredcheck.h src/ui/common/centeredcheck.cpp
    src/ui/common/combodelegate.h
    src/ui/common/combodelegate.cpp
    src/ui/common/hostpathdelegate.h
    src/ui/common/hostpathdelegate.cpp
    src/ui/common/progressdelegate.h src/ui/common/progressdelegate.cpp
    src/ui/common/flowprogress.h src/ui/common/flowprogress.cpp
    src/ui/common/radioindicator.h src/ui/common/radioindicator.cpp
    src/ui/common/coredata.h src/ui/common/coredata.cpp    src/ui/common/filterproxy.h src/ui/common/qtcompat.h
    src/ui/common/flowlayout.h src/ui/common/flowlayout.cpp
    src/ui/common/groupedheader.h src/ui/common/groupedheader.cpp
    src/ui/common/icons.h src/ui/common/icons.cpp
    src/ui/common/motiontracker.h src/ui/common/motiontracker.cpp
    src/ui/common/naturalsort.h src/ui/common/naturalsort.cpp
    src/ui/common/pending.h
    src/ui/common/statusbar.h src/ui/common/statusbar.cpp
    src/ui/common/theme.h src/ui/common/theme.cpp
    src/ui/common/viewstate.h src/ui/common/viewstate.cpp
    # Главное окно: дерево, список, панели, задания
    src/ui/main/customtoolbar.h src/ui/main/customtoolbar.cpp
    src/ui/main/devicelist.h src/ui/main/devicelist.cpp
    src/ui/main/devicetree.h src/ui/main/devicetree.cpp
    src/ui/main/hostfeatures.h src/ui/main/hostfeatures.cpp
    src/ui/main/hostinfo.h src/ui/main/hostinfo.cpp
    src/ui/main/jobcontroller.h src/ui/main/jobcontroller.cpp
    src/ui/main/mainwindow.h src/ui/main/mainwindow.cpp
    src/ui/main/resultdialog.h src/ui/main/resultdialog.cpp
    src/ui/main/resulttable.h src/ui/main/resulttable.cpp
    src/ui/main/terminallauncher.h src/ui/main/terminallauncher.cpp
    src/ui/main/thumbnails.h src/ui/main/thumbnails.cpp
    src/ui/main/toolbars.h src/ui/main/toolbars.cpp
    src/ui/main/tray.h src/ui/main/tray.cpp
    src/ui/main/trayhelper.h src/ui/main/trayhelper.cpp
    # Окна хоста
    src/ui/hosts/deviceeditdialog.h src/ui/hosts/deviceeditdialog.cpp
    src/ui/hosts/deviceinfo.h src/ui/hosts/deviceinfo.cpp
    src/ui/hosts/hostparsing.h src/ui/hosts/hostparsing.cpp
    src/ui/hosts/iprangedialog.h src/ui/hosts/iprangedialog.cpp
    src/ui/hosts/kdeconfig.h src/ui/hosts/kdeconfig.cpp
    src/ui/hosts/polkiteditor.h src/ui/hosts/polkiteditor.cpp
    src/ui/hosts/remoterecording.h src/ui/hosts/remoterecording.cpp
    src/ui/hosts/sshkeysdialog.h src/ui/hosts/sshkeysdialog.cpp
    # Задачи и команды
    src/ui/commands/ansibleimport.h src/ui/commands/ansibleimport.cpp
    src/ui/commands/codehighlight.h src/ui/commands/codehighlight.cpp
    src/ui/commands/commandeditdialogs.h src/ui/commands/commandeditdialogs.cpp
    src/ui/commands/commandeditor.h src/ui/commands/commandeditor.cpp
    src/ui/commands/commandimport.h src/ui/commands/commandimport.cpp
    src/ui/commands/commandoutput.h src/ui/commands/commandoutput.cpp
    src/ui/commands/commandtask.h src/ui/commands/commandtask.cpp
    src/ui/commands/customcommand.h src/ui/commands/customcommand.cpp
    src/ui/commands/paramsdialog.h src/ui/commands/paramsdialog.cpp
    src/ui/commands/scriptdialogs.h src/ui/commands/scriptdialogs.cpp
    src/ui/commands/scripteditor.h src/ui/commands/scripteditor.cpp
    src/ui/commands/shellhighlight.h src/ui/commands/shellhighlight.cpp
    src/ui/commands/taskcombo.h src/ui/commands/taskcombo.cpp
    # Настройки
    src/ui/settings/configdialog.h src/ui/settings/configdialog.cpp
    src/ui/settings/storagetabs.h src/ui/settings/storagetabs.cpp
    src/ui/settings/recoverytab.h src/ui/settings/recoverytab.cpp
    src/ui/settings/tlskeybox.h src/ui/settings/tlskeybox.cpp
    src/ui/settings/migrationdialog.h src/ui/settings/migrationdialog.cpp
    src/ui/main/localrunner.h src/ui/main/localrunner.cpp
    src/ui/settings/configwidgets.h src/ui/settings/configwidgets.cpp
    src/ui/settings/nodesettings.h src/ui/settings/nodesettings.cpp
    src/ui/settings/agentsdialog.h src/ui/settings/agentsdialog.cpp
    src/ui/settings/agenttasks.h src/ui/settings/agenttasks.cpp
    src/ui/settings/agentschedules.h src/ui/settings/agentschedules.cpp
    src/ui/hosts/hostagenttab.h src/ui/hosts/hostagenttab.cpp
    src/ui/settings/thumbnailsettings.h src/ui/settings/thumbnailsettings.cpp
    src/ui/settings/veyonsettings.h src/ui/settings/veyonsettings.cpp
    src/ui/settings/vncsettings.h src/ui/settings/vncsettings.cpp
    src/ui/settings/webserverdialog.h src/ui/settings/webserverdialog.cpp
    # Сканер хостов
    src/ui/scanner/ipscanner.h src/ui/scanner/ipscanner.cpp
    src/ui/scanner/scannerduplicates.h src/ui/scanner/scannerduplicates.cpp
    # Мастер настройки
    src/ui/setup/setupwizard.h src/ui/setup/setupwizard.cpp
    src/ui/setup/setupwizardremote.h src/ui/setup/setupwizardremote.cpp
    # Обмен файлами
    src/ui/sftp/filepanel.h src/ui/sftp/filepanel.cpp
    src/ui/sftp/remotefilepreview.h src/ui/sftp/remotefilepreview.cpp
    src/ui/sftp/remoteterminal.h src/ui/sftp/remoteterminal.cpp
    src/ui/sftp/sftpdialog.h src/ui/sftp/sftpdialog.cpp
    # Окно VNC
    src/ui/vnc/vncviewer.h src/ui/vnc/vncviewer.cpp
    src/ui/vnc/vncviewerpanel.h src/ui/vnc/vncviewerpanel.cpp
    src/ui/vnc/transfertoast.h src/ui/vnc/transfertoast.cpp
    # Камеры и FFmpeg
    src/ui/cameras/camerapreview.h src/ui/cameras/camerapreview.cpp
    src/ui/cameras/cameravideo.h src/ui/cameras/cameravideo.cpp
    src/ui/cameras/decoderprobe.h src/ui/cameras/decoderprobe.cpp
    src/ui/cameras/cameras.h src/ui/cameras/cameras.cpp
    src/ui/cameras/camerasettings.h src/ui/cameras/camerasettings.cpp
    src/ui/cameras/camerawall.h src/ui/cameras/camerawall.cpp
    src/ui/cameras/ffmpegdialog.h src/ui/cameras/ffmpegdialog.cpp
    # Инструменты: диагностика, пингер, карта сети, мониторинг
    src/ui/tools/diagnostics.h src/ui/tools/diagnostics.cpp
    src/ui/tools/snapshots.h src/ui/tools/snapshots.cpp
    src/ui/tools/clonemodel.h src/ui/tools/clonemodel.cpp
    src/ui/tools/clonewizard.h src/ui/tools/clonewizard.cpp
    src/ui/tools/partitioneditor.h src/ui/tools/partitioneditor.cpp
    src/ui/tools/recoveryinstall.h src/ui/tools/recoveryinstall.cpp
    src/ui/tools/recoverylogs.h src/ui/tools/recoverylogs.cpp
    src/ui/tools/restoreimage.h src/ui/tools/restoreimage.cpp
    src/ui/tools/efiboot.h src/ui/tools/efiboot.cpp
    src/ui/tools/disktools.h src/ui/tools/disktools.cpp
    src/ui/tools/remoteinstall.h src/ui/tools/remoteinstall.cpp
    src/ui/tools/partitionbar.h src/ui/tools/partitionbar.cpp
    src/ui/tools/pinger.h src/ui/tools/pinger.cpp
    src/ui/tools/pingplot.h src/ui/tools/pingplot.cpp
    src/ui/tools/resourcemonitor.h src/ui/tools/resourcemonitor.cpp
    src/ui/tools/topologymap.h src/ui/tools/topologymap.cpp
    src/ui/tools/topologyscene.h src/ui/tools/topologyscene.cpp
    # О программе
    src/ui/about/aboutdialog.h src/ui/about/aboutdialog.cpp
    src/ui/about/moduleplayer.h src/ui/about/moduleplayer.cpp
    src/ui/about/wavebackdrop.h src/ui/about/wavebackdrop.cpp
)
target_include_directories(dnoclient PUBLIC src)
# Видео плитки камер (Qt Quick). Каталог qml - ещё и источник импортов для windeployqt (--qmldir).
set(DNO_QML_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/cameras/qml")
qt_add_resources(dnoclient "camera_qml" PREFIX "/dno/cameras" BASE "${DNO_QML_DIR}"
    FILES "${DNO_QML_DIR}/CameraVideo.qml")
target_link_libraries(dnoclient PUBLIC Qt6::Widgets Qt6::Network Qt6::WebSockets Qt6::Svg Qt6::Multimedia Qt6::Quick Qt6::QuickWidgets PRIVATE Qt6::CorePrivate)
if(TARGET Qt6::ZlibPrivate)
    target_link_libraries(dnoclient PRIVATE Qt6::ZlibPrivate)
else()
    target_link_libraries(dnoclient PRIVATE ZLIB::ZLIB)
endif()
target_compile_definitions(dnoclient PUBLIC DNO_CLIENT_VERSION="${PROJECT_VERSION}"
                           PRIVATE DNO_DEV_ASSETS_DIR="${DNO_ASSETS_DIR}")
if(DNO_DEV_CORE)
    target_compile_definitions(dnoclient PRIVATE DNO_DEV_PROJECT_ROOT="${DNO_PROJECT_ROOT}")
endif()
if(DNO_PORTABLE AND WIN32)
    target_compile_definitions(dnoclient PRIVATE DNO_PORTABLE_BUILD=1)
else()
    target_compile_definitions(dnoclient PRIVATE DNO_PORTABLE_BUILD=0)
endif()

if(MSVC)
    target_compile_options(dnoclient PUBLIC /utf-8 /W4)
else()
    target_compile_options(dnoclient PUBLIC -Wall -Wextra)
endif()

# Раскладка Windows для поставки (DNO_SPLIT_LAYOUT): в корне только маленький dno-tool.exe
# (client/launcher), клиент - bin/dno-tool-app.dll, рядом с ним DLL и плагины Qt. Обычная
# сборка (разработка, тесты, снимки) - один dno-tool.exe с клиентом внутри.
option(DNO_SPLIT_LAYOUT "Windows: загрузчик dno-tool.exe в корне, клиент и DLL Qt в bin" OFF)

# Значок и сведения о версии exe (Windows).
if(WIN32)
    enable_language(RC)
    set(DNO_ICON_FILE "${DNO_ASSETS_DIR}/icons/favicon.ico")
    set(DNO_RC_VERSION "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
    configure_file(launcher/dno-tool.rc.in "${CMAKE_CURRENT_BINARY_DIR}/dno-tool.rc" @ONLY)
    set(DNO_EXE_RESOURCES "${CMAKE_CURRENT_BINARY_DIR}/dno-tool.rc")
endif()

# Имя исполняемого файла dno-tool: QLockFile пишет его в общий файл блокировки,
# по нему ядро отличает клиента от dno-tool.
if(WIN32 AND DNO_SPLIT_LAYOUT)
    qt_add_library(dno-tool-app SHARED src/main.cpp)
    target_link_libraries(dno-tool-app PRIVATE dnoclient)
    target_compile_definitions(dno-tool-app PRIVATE DNO_APP_LIBRARY)
    set_target_properties(dno-tool-app PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
    add_executable(dno-tool WIN32 launcher/launcher.cpp ${DNO_EXE_RESOURCES})
    target_compile_definitions(dno-tool PRIVATE UNICODE _UNICODE)
    if(MINGW)
        # Загрузчик не должен зависеть от DLL: рантайм MinGW лежал бы в корне, а не в bin.
        target_link_options(dno-tool PRIVATE -municode -static)
    endif()
    add_dependencies(dno-tool dno-tool-app)
else()
    qt_add_executable(dno-tool WIN32 src/main.cpp ${DNO_EXE_RESOURCES})
    target_link_libraries(dno-tool PRIVATE dnoclient)
endif()

# Каталог DLL Qt (и рантайма MinGW).
set(DNO_QT_BIN "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_BINS}")

# Windows: после сборки DLL и плагины Qt копируются к exe, чтобы программа из каталога
# сборки запускалась двойным щелчком (и тесты тоже).
option(DNO_DEPLOY_QT "Копировать DLL Qt в каталог сборки (windeployqt)" ON)
if(WIN32 AND DNO_DEPLOY_QT AND NOT DNO_SPLIT_LAYOUT)
    find_program(DNO_WINDEPLOYQT windeployqt HINTS "${DNO_QT_BIN}" NO_DEFAULT_PATH REQUIRED)
    # Рантайм MinGW (libstdc++ и др.) windeployqt берёт из компилятора в PATH.
    add_custom_command(TARGET dno-tool POST_BUILD
        # offscreen нужен тестам и режиму снимков (--snapshot): Qt ищет платформенные
        # плагины рядом с exe, и одного windows там недостаточно.
        COMMAND "${DNO_WINDEPLOYQT}" --no-translations --no-system-d3d-compiler --no-opengl-sw
                --include-plugins qoffscreen --qmldir "${DNO_QML_DIR}" --verbose 0 "$<TARGET_FILE:dno-tool>"
        COMMENT "windeployqt: DLL Qt рядом с dno-tool.exe"
        VERBATIM)
endif()

# --- Тесты (QtTest + ctest) -------------------------------------------------

# В пакетной сборке (scripts/build_rpm.sh) тесты не нужны, их исходников в снимке нет.
option(DNO_BUILD_TESTS "Собирать тесты клиента" ON)
if(NOT DNO_BUILD_TESTS)
    return()
endif()

enable_testing()

function(dno_add_test name)
    qt_add_executable(${name} tests/${name}.cpp)
    # qt_standard_project_setup делает программы оконными: тестам нужна консоль для журнала.
    set_target_properties(${name} PROPERTIES WIN32_EXECUTABLE OFF)
    target_link_libraries(${name} PRIVATE dnoclient Qt6::Test)
    target_compile_definitions(${name} PRIVATE DNO_DEV_PROJECT_ROOT="${DNO_PROJECT_ROOT}")
    # Текстовый журнал QtTest 6.12 в Windows не доходит до перенаправленного stdout
    # (только в консоль), формат TAP доходит: ctest показывает его при падении.
    add_test(NAME ${name} COMMAND ${name} -o -,tap)
    set_tests_properties(${name} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${DNO_QT_BIN}"
        TIMEOUT 300)
endfunction()

dno_add_test(tst_hostvalidation)
dno_add_test(tst_mainwindow)
dno_add_test(tst_dialogs)
dno_add_test(tst_commands)
dno_add_test(tst_integration)
# Каждый тест запускает настоящее ядро: весь набор идёт около 5 минут.
set_tests_properties(tst_integration PROPERTIES TIMEOUT 900)
dno_add_test(tst_vnc)
dno_add_test(tst_scanner)
dno_add_test(tst_sftp)
dno_add_test(tst_wizard)
