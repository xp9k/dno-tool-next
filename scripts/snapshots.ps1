# Снимки dno-tool и dno-tool на одинаковых данных (docs/TZ.md п. 8).
#   .\scripts\snapshots.ps1                       # главное окно, PNG в build\snapshots\
#   .\scripts\snapshots.ps1 -Dialogs              # ещё окна этапов A2 и B (настройки, учётные данные, хост...)
#   .\scripts\snapshots.ps1 -Dialogs -Only info,custom   # только эти окна
#   .\scripts\snapshots.ps1 -DnoTool D:\coding\python\dno-tool -Out D:\tmp\snap
#
# Обе программы получают временный профиль с одним и тем же hosts.json, settings.json и
# каталогом ~/.ssh; рабочие данные, ключи и реестр пользователя не трогаются. Порт
# 127.0.0.1:54149 слушается всё время съёмки, чтобы хосты «в сети» были у обеих программ.
param(
    [string]$DnoTool = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) "dno-tool"),
    [string]$Out = "",
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string]$Folder = "Класс 101",
    [switch]$Dialogs,
    # Только эти окна (как в --snapshot-dialog, например -Only info,custom); главное окно - «main».
    [string[]]$Only = @()
)

$ErrorActionPreference = "Continue"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "build\snapshots" }
New-Item -ItemType Directory -Force $Out | Out-Null
$python = Join-Path $root ".venv\Scripts\python.exe"
$dnoPython = Join-Path $DnoTool ".venv\Scripts\python.exe"
$client = Join-Path $root "client\build\dno-tool.exe"
foreach ($path in @($python, $dnoPython, $client)) {
    if (-not (Test-Path $path)) { throw "Не найдено: $path" }
}

$profileDir = Join-Path $env:TEMP ("dno-snapshots-" + [guid]::NewGuid().ToString("N"))
$data = Join-Path $profileDir ".dno-tool"
$sshDir = Join-Path $profileDir ".ssh"
New-Item -ItemType Directory -Force $data | Out-Null
New-Item -ItemType Directory -Force $sshDir | Out-Null
$utf8 = New-Object System.Text.UTF8Encoding $false
$hosts = @'
[
  {"Класс 101": [
    {"name": "Учитель", "host": "127.0.0.1", "port": 54149, "vnc_port": 54150},
    {"name": "Ученик 01", "host": "10.255.255.1"},
    {"name": "Ученик 02", "host": "10.255.255.2", "credential_bundle_iid": "b1", "mac_address": "aa:bb:cc:dd:ee:02"}
  ]},
  {"Серверы": [
    {"name": "Локальный", "host": "127.0.0.1", "port": 54151}
  ]}
]
'@
[System.IO.File]::WriteAllText((Join-Path $data "hosts.json"), $hosts, $utf8)
# Задачи: обе программы выбирают первую и показывают её путь в комбобоксе.
$commands = @'
[
  {"Обслуживание": [
    {"name": "Обновить систему", "iid": "t1", "description": "dnf upgrade",
     "commands": [{"type": "ssh", "text": "dnf -y upgrade"}]},
    {"Сеть": [{"name": "Проверить связь", "iid": "t2", "params": ["Адрес"],
               "commands": [{"type": "ssh", "text": "ping -c1 %param1%"}]}]}
  ]},
  {"name": "Перезагрузить", "iid": "t3", "commands": [{"type": "ssh", "text": "reboot"}]}
]
'@
[System.IO.File]::WriteAllText((Join-Path $data "commands.json"), $commands, $utf8)

# Файлы профиля - в формате dno-tool (их читают обе программы): пароль учётных данных -
# в шифровании dno-tool; ключ SSH создаётся во временном ~/.ssh.
Push-Location $root
$env:DNO_SSH_DIR = $sshDir
$encrypted = & $python -c "from core.migration.legacy_secrets import encrypt_legacy; print(encrypt_legacy('secret'))"
& $python -c "from core.services.ssh_keys import generate_key; generate_key('ed25519')" | Out-Null
# Раздел nodes: ключи этой ноды и запись ноды из известных байтов - отпечатки в окне «Ноды»
# одинаковы у обеих программ; нода 10.255.255.7 недоступна, её секция в дереве пустая.
$nodesSection = & $python -c "import json, base64; from core.nodes.config import NodesConfig, NodeRecord, section_document; from core.nodes.crypto import private_key_to_base64, public_key_to_base64; from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey; own=Ed25519PrivateKey.from_private_bytes(bytes(range(32))); peer=Ed25519PrivateKey.from_private_bytes(bytes(range(32,64))); name=''.join(map(chr,[1050,1072,1073,1080,1085,1077,1090]))+' 7'; cfg=NodesConfig(listen_enabled=False, listen_port=8801, private_key=private_key_to_base64(own), access_secret=base64.b64encode(bytes(range(100,132))).decode(), nodes=(NodeRecord(iid='n1', name=name, host='10.255.255.7', port=8801, pubkey=public_key_to_base64(peer.public_key()), secret=base64.b64encode(bytes(range(132,164))).decode()),)); print(json.dumps(section_document(cfg), ensure_ascii=True))"
Remove-Item Env:DNO_SSH_DIR
Pop-Location
$knownHosts = "10.255.255.1 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFakeKeyForSnapshotsOnly0000000000000001`n" +
              "10.255.255.2 ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIFakeKeyForSnapshotsOnly2`n"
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
 "thumbnails": {"backend": "vnc", "format": "jpeg", "interval_sec": 10, "stagger_sec": 0, "width": 96, "scale": 1},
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
# Ядро клиента читает базу data.db: файлы dno-tool переносятся в неё (учётные данные,
# хосты, задачи, камеры), сами файлы остаются для dno-tool.
Push-Location $root
$env:DNO_HOME = $data
$env:DNO_SSH_DIR = $sshDir
& $python -m core --import-from $data | Out-Null
Remove-Item Env:DNO_HOME
Remove-Item Env:DNO_SSH_DIR
Pop-Location

# Суффикс файла снимка -> окно (--snapshot-dialog клиента и 4-й аргумент snapshot_dno_tool.py).
$shots = [ordered]@{ "" = "" }
if ($Dialogs) {
    # Страницы SSH и «Общие» dno-tool в клиенте - в окне «Настройки ядра» (core:N), остальное окно клиента - config:N.
    $shots["-config-ssh"] = "config:0"
    $shots["-config-general"] = "config:1"
    $shots["-config-display"] = "config:2"
    $shots["-config-appearance"] = "config:3"
    # Окно «Настройки ядра» есть только у клиента.
    $shots["-core-state"] = "core:0"
    $shots["-core-storage"] = "core:1"
    $shots["-core-keys"] = "core:3"
    $shots["-core-tls"] = "core:4"
    $shots["-core-servers"] = "core:6"
    $shots["-credentials"] = "credentials"
    $shots["-device"] = "device:Ученик 02"
    $shots["-deviceinfo"] = "deviceinfo:Ученик 02"
    $shots["-polkit"] = "polkit:Локальный"
    $shots["-kde"] = "kde:Локальный"
    $shots["-recording"] = "recording:Локальный"
    $shots["-pinger"] = "pinger"
    $shots["-diagnostics"] = "diagnostics"
    $shots["-snapshots"] = "snapshots"
    $shots["-cameras"] = "cameras:0"
    $shots["-cameraswall"] = "cameras:61"
    $shots["-camerasettings"] = "camerasettings:0"
    $shots["-camerasconn"] = "camerasettings:1"
    $shots["-camerasview"] = "camerasettings:2"
    $shots["-camerasrecord"] = "camerasettings:3"
    $shots["-camerasenc"] = "camerasettings:4"
    $shots["-ffmpeg"] = "ffmpeg"
    $shots["-topology"] = "topology"
    $shots["-monitor"] = "monitor"
    $shots["-webserver"] = "webserver:0"
    $shots["-webtls"] = "webserver:1"
    $shots["-webldap"] = "webserver:2"
    $shots["-webadvanced"] = "webserver:3"
    $shots["-nodes"] = "nodes"
    $shots["-about"] = "about"
    $shots["-topologyrun"] = "topology:run"
    # Пингер во время опроса: цвет кривой случайный, кадр для просмотра, не для сверки.
    $shots["-pinger-run"] = "pinger:run"
    $shots["-iprange"] = "iprange"
    $shots["-sshkeys"] = "sshkeys"
    $shots["-knownhosts"] = "knownhosts"
    $shots["-result"] = "result"
    $shots["-params"] = "params"
    $shots["-paramshelp"] = "paramshelp"
    $shots["-info"] = "info"
    $shots["-custom"] = "custom"
    $shots["-toolbars"] = "toolbars"
    $shots["-cmdimport"] = "cmdimport"
    $shots["-cmdconflict"] = "cmdconflict"
    $shots["-editor"] = "editor:Проверить связь"
    $shots["-bashedit"] = "bashedit"
    $shots["-sftpedit"] = "sftpedit"
    $shots["-paramsedit"] = "paramsedit"
    $shots["-cmdexport"] = "cmdexport"
    $shots["-cmdimportb64"] = "cmdimportb64"
    $shots["-ansible"] = "ansible"
    $shots["-thumbsettings"] = "thumbsettings"
    $shots["-vncsettings"] = "vncsettings"
    $shots["-thumbnails"] = "thumbnails"
    $shots["-vncviewer"] = "vncviewer"
    $shots["-veyonsettings"] = "veyonsettings"
    $shots["-veyonkeys"] = "veyonsettings:1"
    $shots["-veyonwebapi"] = "veyonsettings:2"
    $shots["-veyondiag"] = "veyonsettings:3"
    # Вкладки «Миниатюры» (лимиты подключений источников) есть только у клиента.
    $shots["-vncthumbs"] = "vncsettings:thumbs"
    $shots["-veyonthumbs"] = "veyonsettings:thumbs"
    $shots["-scanner"] = "scanner"
    $shots["-scanneradv"] = "scanner:adv"
    $shots["-scannerres"] = "scanner:results"
    $shots["-scannerports"] = "scannerports"
    $shots["-scannerdups"] = "scannerdups"
    $shots["-sftp"] = "sftp"
    $shots["-sftpterm"] = "sftp:term"
    $shots["-sftpinfo"] = "sftpinfo"
    $shots["-sftpview"] = "sftpview"
    $shots["-wizard"] = "wizard:intro"
    $shots["-wizardhosts"] = "wizard:hosts"
    $shots["-wizardcommands"] = "wizard:commands"
    $shots["-wizardssh"] = "wizard:local_ssh"
    $shots["-wizardveyon"] = "wizard:local_veyon"
    $shots["-wizardvnc"] = "wizard:local_vnc"
    $shots["-wizardprepare"] = "wizard:remote_prepare"
    $shots["-wizardpackages"] = "wizard:remote_packages"
    $shots["-wizardremote"] = "wizard:remote"
    $shots["-wizardsummary"] = "wizard:summary"
}

# Окно клиента вместо окна dno-tool (у dno-tool вкладки SSH и «Общие» в одном окне «Настройки»).
$clientSpec = @{ "-config-ssh" = "core:2"; "-config-general" = "core:5"; "-config-display" = "config:0"; "-config-appearance" = "config:1" }

# Окно «Обмен файлами»: хост «Локальный» - тестовый SSH/SFTP-сервер на 54151 (учётные данные root),
# локальная панель - каталог local профиля; файлы и даты одинаковы для обеих программ.
$sftpLocal = Join-Path $profileDir "local"
$sftpRemote = Join-Path $profileDir "remote"
Push-Location $root
& $python -c @"
import os, sys
from pathlib import Path
stamp = 1767225600  # 2026-01-01 00:00 UTC
def make(base, files):
    for name, size in files:
        path = Path(base) / name
        if name.endswith('/'):
            path.mkdir(parents=True, exist_ok=True)
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'x' * size)
    for index, (name, _size) in enumerate(sorted(files, reverse=True)):
        os.utime(Path(base) / name.rstrip('/'), (stamp + index * 3600, stamp + index * 3600))
make(sys.argv[1], [('Документы/', 0), ('Загрузки/', 0), ('отчёт.txt', 1536), ('setup.sh', 420), ('архив.tar.gz', 2097152)])
make(sys.argv[2], [('etc/', 0), ('home/', 0), ('notes.txt', 12), ('install.log', 70000), ('README', 5)])
"@ $sftpLocal $sftpRemote
Pop-Location
# Политики Polkit для окна «Редактор политик» (тот же хост «Локальный»).
$polkitDir = Join-Path $sftpRemote "usr\share\polkit-1\actions"
New-Item -ItemType Directory -Force $polkitDir | Out-Null
Copy-Item (Join-Path $root "scripts\snapshot_data\org.mos.power.policy") $polkitDir

$listener = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -ArgumentList '-c', '"import socket,time; s=socket.socket(); s.bind((''127.0.0.1'',54149)); s.listen(64); time.sleep(600)"'
# Поддельный kmsvnc для снимка миниатюр (красная и синяя половины экрана, пароль из settings.json).
$vncServer = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -ArgumentList @((Join-Path $root "tests\rfb_server.py"), "54150", "snap1234")
$sshServer = Start-Process -FilePath $python -PassThru -WindowStyle Hidden -WorkingDirectory $root -ArgumentList @((Join-Path $root "tests\ssh_server.py"), "--port", "54151", "--root", "`"$(Join-Path $profileDir "remote")`"", "--user", "root", "--password", "secret", "--forever")
try {
    $env:QT_QPA_PLATFORM = "offscreen"
    $env:QT_QPA_FONTDIR = "C:/Windows/Fonts"
    $env:PATH = "$QtDir\bin;$env:PATH"
    foreach ($suffix in @($shots.Keys)) {
        $dialog = $shots[$suffix]
        if ($Only.Count -gt 0) {
            # Окно задаётся целиком («config:0») или только именем («config»).
            $key = if ($dialog) { $dialog } else { "main" }
            $name = ($key -split ':')[0]
            if ($Only -notcontains $key -and $Only -notcontains $name) { continue }
        }
        # «-» вместо пустой строки: PowerShell 5.1 не передаёт программам пустые аргументы.
        $folderArg = if ($dialog -and $dialog -ne "thumbnails") { "-" } else { $Folder }

        if ($dialog -notlike "core:*") {
            Write-Host "== dno-tool$suffix"
            $saved = @{ USERPROFILE = $env:USERPROFILE; HOME = $env:HOME }
            $env:USERPROFILE = $profileDir
            $env:HOME = $profileDir
            $dnoArgs = @((Join-Path $root "scripts\snapshot_dno_tool.py"), $DnoTool, (Join-Path $Out "dno-tool$suffix.png"), $folderArg)
            if ($dialog) { $dnoArgs += $dialog }
            & $dnoPython @dnoArgs 2>&1 | Out-Null
            $env:USERPROFILE = $saved.USERPROFILE
            $env:HOME = $saved.HOME
        }
        $clientDialog = if ($clientSpec.ContainsKey($suffix)) { $clientSpec[$suffix] } else { $dialog }

        # Start-Process в PowerShell 5.1 не берёт в кавычки аргументы с пробелами.
        Write-Host "== client$suffix"
        $env:DNO_HOME = $data
        $env:DNO_SSH_DIR = $sshDir
        # Сервер ноды (порт 8801, брандмауэр) и отметки блокировки машины снимки не трогают.
        $env:DNO_NO_NODE_SERVER = "1"
        $env:DNO_NO_RECOVERY_LISTENER = "1"
        $env:DNO_POLICY_DIR = Join-Path $data "policy"
        # Окно «О программе»: проверка обновлений без сети (последняя версия).
        $env:DNO_UPDATE_API = "http://127.0.0.1:9"
        $env:DNO_UPDATE_FALLBACK = "http://127.0.0.1:9/fallback"
        # Окно «Обмен файлами»: домашний каталог клиента - временный профиль.
        $savedClient = @{ USERPROFILE = $env:USERPROFILE; HOME = $env:HOME }
        if ($dialog -like "sftp*") { $env:USERPROFILE = $profileDir; $env:HOME = $profileDir }
        $clientArgs = @("--snapshot", "`"$(Join-Path $Out "client$suffix.png")`"")
        if ($clientDialog) { $clientArgs += @("--snapshot-dialog", "`"$clientDialog`"") }
        if (-not $dialog -or $dialog -eq "thumbnails") { $clientArgs += @("--snapshot-check", "`"$Folder`"") }
        # -Wait ждал бы и ядро, запущенное клиентом (оно завершается вместе с клиентом).
        $proc = Start-Process -FilePath $client -PassThru -ArgumentList $clientArgs
        $proc.WaitForExit()
        $env:USERPROFILE = $savedClient.USERPROFILE
        $env:HOME = $savedClient.HOME
        Remove-Item Env:DNO_HOME
        Remove-Item Env:DNO_SSH_DIR
    }
} finally {
    if (-not $listener.HasExited) { $listener.Kill() }
    if (-not $vncServer.HasExited) { $vncServer.Kill() }
    if (-not $sshServer.HasExited) { $sshServer.Kill() }
    # Ядро, запущенное клиентом, завершается вместе с ним: подождать и убрать профиль.
    for ($i = 0; $i -lt 20 -and (Test-Path $profileDir); $i++) {
        Remove-Item -Recurse -Force $profileDir -ErrorAction SilentlyContinue
        if (Test-Path $profileDir) { Start-Sleep -Milliseconds 500 }
    }
}
Get-ChildItem $Out -Filter *.png | ForEach-Object { "{0}  {1} КБ" -f $_.FullName, [math]::Round($_.Length / 1KB) }
