# Сборка: scripts/build_rpm.sh (готовит дерево opt/dno-tool и архив исходников).
#
# Пакет не содержит Qt: зависимости клиента от Qt 6 выдаёт rpm по самому файлу, dnf доставляет их из
# репозитория системы (Qt 6 есть и в МОС 12: 6.6.2, и в МОС 13: 6.11.1). Клиент собран с приватным
# интерфейсом Qt под версию системы, поэтому у пакета свой выпуск для каждой (dno_dist: mos12 или mos13).
%{!?_unitdir:%global _unitdir /usr/lib/systemd/system}
%global dno_release_suffix %{?dno_dist:.%{dno_dist}}

Name:           dno-tool
Version:        %{dno_version}
# Версия новой программы меньше, чем у прежнего dno-tool (0.5.x): Epoch даёт обновление поверх него.
Epoch:          1
Release:        1%{?dist}%{?dno_release_suffix}
Summary:        DNO Tool: управление компьютерами МОС/АЛЬТ Linux по SSH
Group:          System/Configuration/Other
License:        Proprietary
URL:            https://github.com/xp9k/dno-tool-next
Source0:        %{name}-%{version}.tar.gz
BuildArch:      x86_64

# Установка только в /opt/dno-tool (пакет не relocatable), запуск - симлинки в /usr/bin.
Requires:       polkit
Requires:       openssh-clients
# QML-модуль QtQuick (видео камер) лежит в пакете QmlCore, а его библиотеку клиент не использует:
# rpm сам эту зависимость не выводит. QML-модуль QtMultimedia - в пакете Multimedia (он уже нужен).
Requires:       libQt6QmlCore.so.6()(64bit)
Requires(pre):  shadow-utils
Requires(post): systemd
Requires(preun): systemd

%define __os_install_post %{nil}
%define __strip /bin/true
%define __spec_install_post /bin/true
%global _build_id_links none
%global __provides_exclude_from ^/opt/dno-tool/.*$
# Зависимости ядра (один файл PyInstaller со своими библиотеками внутри) в пакет не попадают; зависимости клиента
# (Qt 6, libstdc++, OpenGL и др.) rpm берёт из самого файла dno-tool.
%global __requires_exclude_from ^/opt/dno-tool/dno-core$

%description
DNO Tool - программа для администрирования компьютеров в локальной сети
(компьютерные классы, рабочие места на МОС). Состоит из двух частей:
графического клиента dno-tool (Qt 6) и ядра dno-core, которое работает
системной службой dno-core.service и выполняет всю работу с хостами.

Возможности:
- дерево хостов с папками: состояние в сети, сведения о системе,
  миниатюры экранов (VNC, Veyon);
- задачи и скрипты по SSH на группах хостов, импорт из Ansible;
- удалённый экран: просмотр и управление через VNC и Veyon,
  функции Veyon;
- питание и сеансы: включение по сети (WoL), выключение, перезагрузка,
  блокировка экрана, выход из сеанса;
- обмен файлами (SFTP) и терминал;
- карточка устройства, диагностика, пингер, сканер и карта сети;
- мастер настройки хостов: VNC-сервер (kmsvnc, x11vnc), Veyon, ключи SSH;
- редактор настроек KDE и политик polkit на хостах, удалённая запись
  экрана хоста;
- камеры ЕЦХД: просмотр и запись;
- веб-интерфейс управления и объединение нескольких установок (ноды).

Состав пакета:
- /opt/dno-tool - программа; ядро - один файл со своими библиотеками,
  Qt 6 ставится из репозитория системы;
- команды dno-tool (клиент), dno-tool-admin (клиент с правами
  администратора через pkexec) и dno-core (ядро);
- системные данные - /var/lib/dno-tool (секреты хранятся зашифрованными).

Первая установка включает и запускает службу dno-core.service, обновление
её состояние не меняет.

%prep
%setup -q -n %{name}-%{version}

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}/opt
cp -a opt/dno-tool %{buildroot}/opt/dno-tool
chmod -R a+rX %{buildroot}/opt/dno-tool
chmod 755 %{buildroot}/opt/dno-tool/dno-tool %{buildroot}/opt/dno-tool/dno-core
# Системные данные - в /var/lib (FHS); программа видит их как ./data.
ln -s ../../var/lib/dno-tool %{buildroot}/opt/dno-tool/data
mkdir -p %{buildroot}%{_bindir}
ln -s ../../opt/dno-tool/dno-tool %{buildroot}%{_bindir}/dno-tool
ln -s ../../opt/dno-tool/dno-core %{buildroot}%{_bindir}/dno-core
install -Dm755 linux/dno-tool-admin %{buildroot}%{_bindir}/dno-tool-admin
install -Dm644 linux/dno-core.service %{buildroot}%{_unitdir}/dno-core.service
install -Dm644 linux/com.dno-tool.policy %{buildroot}%{_datadir}/polkit-1/actions/com.dno-tool.policy
# Имена ярлыков те же, что у прежнего dno-tool: закреплённые в панели и на рабочем столе ярлыки ссылаются на них
# по имени файла и после обновления остаются рабочими.
install -Dm644 linux/com.dno-tool.desktop %{buildroot}%{_datadir}/applications/com.dno-tool.desktop
install -Dm644 linux/com.dno-tool-admin.desktop %{buildroot}%{_datadir}/applications/com.dno-tool-admin.desktop
install -Dm644 icon/dno-tool.png %{buildroot}%{_datadir}/icons/hicolor/256x256/apps/dno-tool.png
install -Dm644 icon/dno-tool.svg %{buildroot}%{_datadir}/icons/hicolor/scalable/apps/dno-tool.svg
install -dm700 %{buildroot}/var/lib/dno-tool

%pre
if [ ! -d /opt ]; then
    mkdir -p /opt || { echo "Ошибка: не удалось создать /opt"; exit 1; }
fi

%post
systemctl daemon-reload >/dev/null 2>&1 || :
update-desktop-database %{_datadir}/applications >/dev/null 2>&1 || :
gtk-update-icon-cache -f %{_datadir}/icons/hicolor >/dev/null 2>&1 || :
# Первая установка включает службу в автозапуск и запускает её. Обновление состояние не меняет:
# отключённая администратором или окном «Настройки ядра» остаётся отключённой, работающая перезапускается в %postun.
if [ $1 -eq 1 ]; then
    systemctl enable dno-core.service >/dev/null 2>&1 || :
    systemctl start dno-core.service >/dev/null 2>&1 || :
fi

%preun
if [ $1 -eq 0 ]; then
    systemctl disable --now dno-core.service >/dev/null 2>&1 || :
fi

%postun
systemctl daemon-reload >/dev/null 2>&1 || :
if [ $1 -ge 1 ]; then
    systemctl try-restart dno-core.service >/dev/null 2>&1 || :
fi
update-desktop-database %{_datadir}/applications >/dev/null 2>&1 || :

%files
%defattr(-,root,root,-)
/opt/dno-tool/
%{_bindir}/dno-tool
%{_bindir}/dno-core
%{_bindir}/dno-tool-admin
%{_unitdir}/dno-core.service
%{_datadir}/polkit-1/actions/com.dno-tool.policy
%{_datadir}/applications/com.dno-tool.desktop
%{_datadir}/applications/com.dno-tool-admin.desktop
%{_datadir}/icons/hicolor/256x256/apps/dno-tool.png
%{_datadir}/icons/hicolor/scalable/apps/dno-tool.svg
%dir %attr(0700,root,root) /var/lib/dno-tool
