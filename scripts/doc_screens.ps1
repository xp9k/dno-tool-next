# Снимки окон для руководства пользователя (docs/guide/images).
#   .\scripts\doc_screens.ps1                 # все окна
#   .\scripts\doc_screens.ps1 -Only main,sftp # только эти снимки (имена файлов без .png)
#
# Клиент получает временный профиль с демонстрационными хостами, задачами и настройками; рабочие
# данные, ключи и реестр пользователя не трогаются. Хосты «в сети» - адреса 127.0.0.1..127.0.0.5,
# порт SSH слушается всё время съёмки. Экраны этих хостов по VNC отдаёт scripts/doc_desktops.py (картинки
# рабочих столов на поддельном kmsvnc из tests/), тестовый SSH/SFTP-сервер - из tests/.
param(
    [string]$Out = "",
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string[]]$Only = @()
)

$ErrorActionPreference = "Continue"
# powershell -File передаёт "a,b" одной строкой.
$Only = @($Only | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "docs\guide\images" }
New-Item -ItemType Directory -Force $Out | Out-Null
$python = Join-Path $root ".venv\Scripts\python.exe"
$client = Join-Path $root "client\build\dno-tool.exe"
foreach ($path in @($python, $client, (Join-Path $root "tests\rfb_server.py"), (Join-Path $root "tests\ssh_server.py"), (Join-Path $root "scripts\doc_desktops.py"))) {
    if (-not (Test-Path $path)) { throw "Не найдено: $path" }
}

$profileDir = Join-Path $env:TEMP ("dno-docs-" + [guid]::NewGuid().ToString("N"))
$data = Join-Path $profileDir ".dno-tool"
$sshDir = Join-Path $profileDir ".ssh"
New-Item -ItemType Directory -Force $data | Out-Null
New-Item -ItemType Directory -Force $sshDir | Out-Null
$utf8 = New-Object System.Text.UTF8Encoding $false

$hosts = @'
[
  {"Класс 101": [
    {"name": "Учитель", "host": "127.0.0.1", "port": 54149, "vnc_port": 54150},
    {"name": "Ученик 01", "host": "127.0.0.2", "port": 54149, "mac_address": "aa:bb:cc:dd:ee:01"},
    {"name": "Ученик 02", "host": "127.0.0.3", "port": 54149, "credential_bundle_iid": "b1", "mac_address": "aa:bb:cc:dd:ee:02"},
    {"name": "Ученик 03", "host": "127.0.0.4", "port": 54149, "mac_address": "aa:bb:cc:dd:ee:03"},
    {"name": "Ученик 04", "host": "127.0.0.5", "port": 54149, "mac_address": "aa:bb:cc:dd:ee:04"},
    {"name": "Ученик 05", "host": "10.255.255.5", "mac_address": "aa:bb:cc:dd:ee:05"},
    {"name": "Ученик 06", "host": "10.255.255.6", "mac_address": "aa:bb:cc:dd:ee:06"}
  ]},
  {"Класс 205": [
    {"name": "Преподаватель 205", "host": "10.255.255.20"},
    {"name": "ПК 205-01", "host": "10.255.255.21"},
    {"name": "ПК 205-02", "host": "10.255.255.22"}
  ]},
  {"Серверы": [
    {"name": "Локальный", "host": "127.0.0.1", "port": 54151}
  ]},
  {"Лаборатория": [
    {"name": "Лаб-01", "host": "127.0.0.1", "port": 54151},
    {"name": "Лаб-02", "host": "127.0.0.1", "port": 54151},
    {"name": "Лаб-03", "host": "127.0.0.1", "port": 54151},
    {"name": "Лаб-04", "host": "127.0.0.1", "port": 54151}
  ]}
]
'@
[System.IO.File]::WriteAllText((Join-Path $data "hosts.json"), $hosts, $utf8)
$commands = @'
[
  {"Обслуживание": [
    {"name": "Обновить систему", "iid": "t1", "description": "Обновление пакетов через dnf",
     "commands": [{"type": "ssh", "text": "dnf -y upgrade"}]},
    {"name": "Очистить корзину", "iid": "t4", "description": "Очистить корзину пользователя",
     "commands": [{"type": "ssh", "text": "rm -rf ~/.local/share/Trash/*"}]},
    {"Сеть": [{"name": "Проверить связь", "iid": "t2", "params": ["Адрес"], "description": "ping до указанного адреса",
               "commands": [{"type": "ssh", "text": "ping -c1 %param1%"}]}]}
  ]},
  {"Урок": [
    {"name": "Открыть сайт", "iid": "t5", "params": ["Адрес сайта"],
     "commands": [{"type": "ssh", "text": "xdg-open %param1%"}]},
    {"name": "Сообщение ученикам", "iid": "t6", "params": ["Текст"],
     "commands": [{"type": "ssh", "text": "notify-send \"%param1%\""}]}
  ]},
  {"name": "Перезагрузить", "iid": "t3", "commands": [{"type": "ssh", "text": "reboot"}]}
]
'@
[System.IO.File]::WriteAllText((Join-Path $data "commands.json"), $commands, $utf8)

Push-Location $root
$env:DNO_SSH_DIR = $sshDir
$encrypted = & $python -c "from core.migration.legacy_secrets import encrypt_legacy; print(encrypt_legacy('secret'))"
& $python -c "from core.services.ssh_keys import generate_key; generate_key('ed25519')" | Out-Null
$nodesSection = & $python -c "import json, base64; from core.nodes.config import NodesConfig, NodeRecord, section_document; from core.nodes.crypto import private_key_to_base64, public_key_to_base64; from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey; own=Ed25519PrivateKey.from_private_bytes(bytes(range(32))); peer=Ed25519PrivateKey.from_private_bytes(bytes(range(32,64))); name=''.join(map(chr,[1050,1072,1073,1080,1085,1077,1090]))+' 7'; cfg=NodesConfig(listen_enabled=False, listen_port=8801, private_key=private_key_to_base64(own), access_secret=base64.b64encode(bytes(range(100,132))).decode(), nodes=(NodeRecord(iid='n1', name=name, host='10.255.255.7', port=8801, pubkey=public_key_to_base64(peer.public_key()), secret=base64.b64encode(bytes(range(132,164))).decode()),)); print(json.dumps(section_document(cfg), ensure_ascii=True))"
Remove-Item Env:DNO_SSH_DIR
Pop-Location
$knownHosts = "10.255.255.20 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFakeKeyForSnapshotsOnly0000000000000001`n" +
              "10.255.255.21 ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIFakeKeyForSnapshotsOnly2`n"
[System.IO.File]::WriteAllText((Join-Path $sshDir "known_hosts"), $knownHosts, $utf8)
$settings = @"
{"network": {"ping_interval": 2, "ping_timeout": 0.5, "topology_subnets": "127.0.0.1/32\n127.0.0.2/32\n",
             "topology_max_hops": 3, "topology_trace_timeout": 500, "topology_trace_retries": 0},
 "ssh": {"port": 54149},
 "nodes": $nodesSection,
 "web": {"host": "0.0.0.0", "port": 8765, "job_ttl_minutes": 60, "tls_mode": "generated", "tls_names": ["localhost", "127.0.0.1"],
         "users": [{"username": "admin", "password": "pw12"}, {"username": "teacher", "password": "t"}],
         "ldap": {"enabled": true, "servers": "ldaps://dc1.example.org", "bind_mode": "search",
                  "bind_dn": "cn=svc,dc=example,dc=org", "base_dn": "dc=example,dc=org"}},
 "thumbnails": {"backend": "vnc", "format": "jpeg", "interval_sec": 10, "stagger_sec": 0, "width": 160, "scale": 1},
 "veyon": {"vnc_password": "snap1234", "vnc_server": "kmsvnc", "vnc_port": 5901},
 "credentials": {"bundles": [
   {"iid": "b1", "description": "Учитель", "login": "teacher", "password": ""},
   {"iid": "b2", "description": "Администратор", "login": "root", "password": "$encrypted"}],
  "default_bundle_iid": "b2"},
 "camera": {"cameras": {"Школа 1": {"Кабинет 101": {"Доска": "10.255.255.1/onvif1", "Вход": "10.255.255.2:8554/live"}},
                        "Школа 2": {"Кабинет 7": {"Камера 1": "10.255.255.3"}}},
            "bundles": [{"iid": "cb1", "description": "Камеры", "login": "admin", "password": ""}],
            "default_bundle_iid": "cb1", "output": "C:/Records"},
 "custom_toolbar": {"panels": [
   {"iid": "p1", "name": "Быстрые", "icon_size": 32, "show_name": true, "buttons": [
     {"iid": "k1", "name": "Обновить", "task_iid": "t1", "icon": "theme:command"},
     {"iid": "k2", "name": "Перезагрузить", "task_iid": "t3", "icon": "color:power.svg"},
     {"iid": "k3", "name": "Связь", "task_iid": "t2", "icon": "pack:refresh-ccw.svg"}]}]}}
"@
[System.IO.File]::WriteAllText((Join-Path $data "settings.json"), $settings, $utf8)
Push-Location $root
$env:DNO_HOME = $data
$env:DNO_SSH_DIR = $sshDir
& $python -m core --import-from $data | Out-Null
Remove-Item Env:DNO_HOME
Remove-Item Env:DNO_SSH_DIR
Pop-Location

# Имя файла снимка -> окно (--snapshot-dialog клиента); "" - главное окно.
$shots = [ordered]@{
    "main" = ""; "thumbnails" = "thumbnails:120"
    "wizard-intro" = "wizard:intro"; "wizard-hosts" = "wizard:hosts"; "wizard-commands" = "wizard:commands"
    "wizard-ssh" = "wizard:local_ssh"; "wizard-tls" = "wizard:local_tls"; "wizard-veyon" = "wizard:local_veyon"; "wizard-vnc" = "wizard:local_vnc"
    "wizard-prepare" = "wizard:remote_prepare"; "wizard-packages" = "wizard:remote_packages"
    "wizard-remote" = "wizard:remote"; "wizard-summary" = "wizard:summary"
    "device" = "device:Ученик 02"; "iprange" = "iprange"; "credentials" = "credentials"
    "sshkeys" = "sshkeys"; "knownhosts" = "knownhosts"; "info" = "info"
    "result" = "result"; "params" = "params"; "paramshelp" = "paramshelp"
    "editor" = "editor:Проверить связь"; "bashedit" = "bashedit"; "sftpedit" = "sftpedit"; "paramsedit" = "paramsedit"
    "cmdexport" = "cmdexport"; "cmdimportb64" = "cmdimportb64"; "cmdimport" = "cmdimport"; "cmdconflict" = "cmdconflict"
    "ansible" = "ansible"; "custom" = "custom"; "toolbars" = "toolbars"
    "thumbsettings" = "thumbsettings"; "vncviewer" = "vncviewer"
    "vncsettings" = "vncsettings"; "vncthumbs" = "vncsettings:thumbs"
    "veyonsettings" = "veyonsettings"; "veyonkeys" = "veyonsettings:1"; "veyonwebapi" = "veyonsettings:2"
    "veyondiag" = "veyonsettings:3"; "veyonthumbs" = "veyonsettings:thumbs"
    "sftp" = "sftp"; "sftpterm" = "sftp:term"; "sftpinfo" = "sftpinfo"; "sftpview" = "sftpview"
    "deviceinfo" = "deviceinfo:Ученик 02"; "kde" = "kde:Локальный"; "polkit" = "polkit:Локальный"
    "recording" = "recording:Локальный"; "recordingmark" = "recordingmark:Учитель"
    "scanner" = "scanner"; "scanneradv" = "scanner:adv"; "scannerres" = "scanner:results"
    "scannerports" = "scannerports"; "scannerdups" = "scannerdups"
    "pinger" = "pinger"; "pinger-run" = "pinger:run"; "topology" = "topology"
    "diagnostics" = "diagnostics"; "monitor" = "monitor"
    "snapshots" = "snapshots:scan"; "snapshots-run" = "snapshots:run"; "snapshots-deploy" = "snapshots:deploy"
    "disktools" = "disktools"; "clone-source" = "clone"; "clone-plan" = "clone:plan"; "partitions" = "partitions"
    "cameras" = "cameras:0"; "cameraswall" = "cameras:61"
    "camerasettings" = "camerasettings:0"; "camerasconn" = "camerasettings:1"; "camerasview" = "camerasettings:2"
    "camerasrecord" = "camerasettings:3"; "camerasenc" = "camerasettings:4"; "ffmpeg" = "ffmpeg"
    "webserver" = "webserver:0"; "webtls" = "webserver:1"; "webldap" = "webserver:2"; "webadvanced" = "webserver:3"
    "nodes" = "nodes"
    "config-display" = "config:0"; "config-appearance" = "config:1"
    "core-state" = "core:0"; "core-storage" = "core:1"; "core-ssh" = "core:2"; "core-keys" = "core:3"; "core-tls" = "core:4"
    "core-resources" = "core:5"; "core-servers" = "core:6"
    "about" = "about"
}

# Демонстрационные файлы для «Обмена файлами» и политика для «Редактора политик» (хост «Локальный»).
$sftpLocal = Join-Path $profileDir "local"
$sftpRemote = Join-Path $profileDir "remote"
$helper = Join-Path $profileDir "helpers.py"
[System.IO.File]::WriteAllText($helper, @'
import os, socket, sys, time
from pathlib import Path

def make(base, files):
    stamp = 1767225600
    for name, size in files:
        path = Path(base) / name
        if name.endswith('/'):
            path.mkdir(parents=True, exist_ok=True)
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'x' * size)
    for index, (name, _size) in enumerate(sorted(files, reverse=True)):
        os.utime(Path(base) / name.rstrip('/'), (stamp + index * 3600, stamp + index * 3600))

if sys.argv[1] == 'files':
    make(sys.argv[2], [('Документы/', 0), ('Загрузки/', 0), ('отчёт.txt', 1536), ('setup.sh', 420), ('архив.tar.gz', 2097152)])
    make(sys.argv[3], [('etc/', 0), ('home/', 0), ('notes.txt', 12), ('install.log', 70000), ('README', 5)])
elif sys.argv[1] == 'archives':
    # Архивы папок пользователей для окна «Развернуть папку пользователя» (Снимки ФС).
    import io, json, tarfile
    for host, user, stamp, created, size in (('Лаб-01', 'student', '20261204-153000', 1796398200, 48000000),
                                             ('Лаб-01', 'teacher', '20261204-153010', 1796398210, 12500000),
                                             ('Лаб-02', 'student', '20261205-090000', 1796450400, 51000000)):
        folder = Path(sys.argv[2]) / host
        folder.mkdir(parents=True, exist_ok=True)
        archive = folder / ('%s_%s.tar.gz' % (user, stamp))
        with tarfile.open(archive, 'w:gz') as tar:
            data = os.urandom(size)
            info = tarfile.TarInfo('./Документы/отчёт.odt')
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        meta = {'host': host, 'host_iid': '', 'user': user, 'created': created, 'source_bytes': size * 3,
                'skip_cache': True, 'archive_bytes': archive.stat().st_size, 'file': archive.name}
        archive.with_name(archive.name[:-len('.tar.gz')] + '.json').write_text(json.dumps(meta, ensure_ascii=False), encoding='utf-8')
elif sys.argv[1] == 'listen':
    sockets = []
    for last in range(1, 6):
        sock = socket.socket()
        sock.bind(('127.0.0.%d' % last, 54149))
        sock.listen(64)
        sockets.append(sock)
    time.sleep(3600)
'@, $utf8)
& $python $helper files $sftpLocal $sftpRemote
$archives = Join-Path $profileDir "Папки пользователей"
& $python $helper archives $archives
$polkitDir = Join-Path $sftpRemote "usr\share\polkit-1\actions"
New-Item -ItemType Directory -Force $polkitDir | Out-Null
Copy-Item (Join-Path $root "scripts\snapshot_data\org.mos.power.policy") $polkitDir

$listener = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -ArgumentList @("`"$helper`"", "listen")
# Учитель - свой порт VNC (vnc_port), ученики - общий порт раздела vnc (5901).
$vncServer = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -ArgumentList @((Join-Path $root "scripts\doc_desktops.py"), "snap1234",
    "127.0.0.1:54150:desktop", "127.0.0.2:5901:browser", "127.0.0.3:5901:document", "127.0.0.4:5901:terminal", "127.0.0.5:5901:login")
$sshServer = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -WorkingDirectory $root -ArgumentList @((Join-Path $root "tests\ssh_server.py"), "--port", "54151", "--root", "`"$sftpRemote`"", "--user", "root", "--password", "secret", "--forever")
try {
    $env:QT_QPA_PLATFORM = "offscreen"
    # Без экрана Qt берёт шрифты из папки QT_QPA_FONTDIR; в C:\Windows\Fonts есть растровые .fon, и цифры
    # с латиницей выходят ими. Своя папка только с векторными шрифтами: Segoe UI - текст окон, Consolas -
    # редакторы и терминал, Segoe UI Emoji и Symbol - значки меню и каомодзи, Arial - отдельные подписи.
    $fontDir = Join-Path $profileDir "fonts"
    New-Item -ItemType Directory -Force $fontDir | Out-Null
    foreach ($font in @("segoeui.ttf", "segoeuib.ttf", "segoeuii.ttf", "segoeuiz.ttf", "seguisb.ttf", "segoeuil.ttf", "segoeuisl.ttf",
                        "seguiemj.ttf", "seguisym.ttf", "consola.ttf", "consolab.ttf", "consolai.ttf", "consolaz.ttf", "arial.ttf", "arialbd.ttf")) {
        $source = Join-Path $env:WINDIR "Fonts\$font"
        if (Test-Path $source) { Copy-Item $source $fontDir }
    }
    $env:QT_QPA_FONTDIR = $fontDir
    $env:PATH = "$QtDir\bin;$env:PATH"
    foreach ($name in @($shots.Keys)) {
        if ($Only.Count -gt 0 -and $Only -notcontains $name) { continue }
        $dialog = $shots[$name]
        Write-Host "== $name"
        $env:DNO_HOME = $data
        $env:DNO_SSH_DIR = $sshDir
        $env:DNO_NO_NODE_SERVER = "1"
        $env:DNO_NO_RECOVERY_LISTENER = "1"
        $env:DNO_POLICY_DIR = Join-Path $data "policy"
        $env:DNO_UPDATE_API = "http://127.0.0.1:9"
        $env:DNO_UPDATE_FALLBACK = "http://127.0.0.1:9/fallback"
        $env:DNO_SNAPSHOT_ARCHIVES = $archives
        $saved = @{ USERPROFILE = $env:USERPROFILE; HOME = $env:HOME }
        if ($dialog -like "sftp*") { $env:USERPROFILE = $profileDir; $env:HOME = $profileDir }
        $clientArgs = @("--snapshot", "`"$(Join-Path $Out "$name.png")`"")
        if ($dialog) { $clientArgs += @("--snapshot-dialog", "`"$dialog`"") }
        if (-not $dialog -or $dialog -like "thumbnails*" -or $dialog -like "recordingmark*") { $clientArgs += @("--snapshot-check", "`"Класс 101`"") }
        $proc = Start-Process -FilePath $client -PassThru -ArgumentList $clientArgs
        # Окно, которое спрашивает при закрытии (например, «Удалённая запись»), может не дать клиенту выйти:
        # снимок к этому времени уже сохранён, клиент завершается принудительно.
        if (-not $proc.WaitForExit(120000)) {
            Write-Host "   клиент не завершился за 2 мин, останов"
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        }
        # Ядро клиента завершается вслед за ним, но не сразу: пока оно держит блокировку каталога данных,
        # следующий клиент не запустит своё ядро («Нет связи с ядром»). Ждём его выхода (до 30 с).
        for ($i = 0; $i -lt 60; $i++) {
            $core = Get-CimInstance Win32_Process -Filter "Name = 'python.exe' OR Name = 'dno-core.exe'" |
                Where-Object { $_.CommandLine -match "--owner-pid $($proc.Id)\b" }
            if (-not $core) { break }
            Start-Sleep -Milliseconds 500
        }
        $env:USERPROFILE = $saved.USERPROFILE
        $env:HOME = $saved.HOME
        Remove-Item Env:DNO_HOME
        Remove-Item Env:DNO_SSH_DIR
    }
} finally {
    foreach ($proc in @($listener, $vncServer, $sshServer)) { if ($proc -and -not $proc.HasExited) { $proc.Kill() } }
    for ($i = 0; $i -lt 20 -and (Test-Path $profileDir); $i++) {
        Remove-Item -Recurse -Force $profileDir -ErrorAction SilentlyContinue
        if (Test-Path $profileDir) { Start-Sleep -Milliseconds 500 }
    }
}
Get-ChildItem $Out -Filter *.png | ForEach-Object { "{0}  {1} КБ" -f $_.Name, [math]::Round($_.Length / 1KB) }
