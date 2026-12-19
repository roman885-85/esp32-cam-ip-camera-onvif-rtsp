# Мастер встановлення моста IP-камер для Windows 10/11 (запускайте install-windows.cmd).
# Встановлює міст на цей комп'ютер або — через SSH — на Synology чи комп'ютер із Linux.
#   powershell -ExecutionPolicy Bypass -File install.ps1 -Do local | remove    без вікна мастера
param([ValidateSet('', 'local', 'remove')][string]$Do = '', [switch]$Pause)
$ErrorActionPreference = 'Stop'
$Title = 'Мастер моста IP-камер'
$Src = $PSScriptRoot
$Files = 'install.sh', 'bridge.py', 'page.html', 'Dockerfile', 'docker-compose.yml'
$PyUrl = 'https://www.python.org/ftp/python/3.13.17/python-3.13.17-embed-amd64.zip'
$PySum = '9e35319bffedab8b36ad44d8f377cb4f1733bcec257a0b6d04d94f01486ddb38'
$FfUrl = 'https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-essentials_build.zip'
$FfSum = 'b9bbbb3acece000cbeec994f856649354e52c773807841e78908374b24d658fd'
$Task = 'IP-camera bridge'
try { [Console]::OutputEncoding = [Text.Encoding]::UTF8 } catch { }

function Step($t) { Write-Host ''; Write-Host "==> $t" -ForegroundColor Cyan }

function Get-Checked($url, $file, $sum) {
    if ((Test-Path $file) -and (Get-FileHash $file -Algorithm SHA256).Hash -eq $sum) { return }
    Write-Host "  $url"
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    if (Get-Command curl.exe -ErrorAction SilentlyContinue) {
        & curl.exe -fL --progress-bar -o $file $url
        if ($LASTEXITCODE -ne 0) { throw "не завантажується $url" }
    } else {
        (New-Object Net.WebClient).DownloadFile($url, $file)
    }
    if ((Get-FileHash $file -Algorithm SHA256).Hash -ne $sum) { throw "контрольна сума не збігається: $url" }
}

function Expand-One($zip, $name, $dest) {  # один файл з архіву (з будь-якої його теки)
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $z = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        $e = $z.Entries | Where-Object { $_.Name -eq $name } | Select-Object -First 1
        if (-not $e) { throw "в архіві немає $name" }
        [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $dest, $true)
    } finally { $z.Dispose() }
}

function Stop-Bridge($dir) {
    Get-ScheduledTask -TaskName $Task -ErrorAction SilentlyContinue | Stop-ScheduledTask
    Start-Sleep -Seconds 1
    Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith("$dir\", 'OrdinalIgnoreCase') } | Stop-Process -Force
    Start-Sleep -Seconds 1
}

function Remove-Rules { Get-NetFirewallRule -DisplayName 'IP-camera bridge*' -ErrorAction SilentlyContinue | Remove-NetFirewallRule }

function Install-Local {
    if (-not [Environment]::Is64BitOperatingSystem) { throw 'потрібна 64-розрядна Windows 10 або 11' }
    $dir = Join-Path $env:ProgramFiles 'ipcam-bridge'
    $data = Join-Path $env:ProgramData 'ipcam-bridge'
    Step "Встановлюю міст у $dir"
    Stop-Bridge $dir
    New-Item -ItemType Directory -Force -Path $dir, $data, "$dir\python", "$dir\download" | Out-Null
    foreach ($f in 'bridge.py', 'page.html') { Copy-Item (Join-Path $Src $f) $dir -Force }
    # у налаштуваннях — паролі камер: читати їх можуть лише система й адміністратори
    & icacls.exe $data /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
    if (-not (Test-Path "$dir\python\python.exe")) {
        Step 'Завантажую Python (11 МБ)'
        Get-Checked $PyUrl "$dir\download\python.zip" $PySum
        Expand-Archive "$dir\download\python.zip" "$dir\python" -Force
    }
    if (-not (Test-Path "$dir\ffmpeg.exe") -or -not (Test-Path "$dir\ffprobe.exe")) {
        Step 'Завантажую ffmpeg (120 МБ)'
        Get-Checked $FfUrl "$dir\download\ffmpeg.zip" $FfSum
        Expand-One "$dir\download\ffmpeg.zip" 'ffmpeg.exe' "$dir\ffmpeg.exe"
        Expand-One "$dir\download\ffmpeg.zip" 'ffprobe.exe' "$dir\ffprobe.exe"
    }
    Get-ChildItem "$dir\download" -Filter *.zip | Remove-Item -Force
    Step 'Відкриваю порти для пристроїв цієї мережі: 8090, 8554, 8101–8132'
    Remove-Rules
    New-NetFirewallRule -DisplayName 'IP-camera bridge (TCP)' -Direction Inbound -Action Allow -Protocol TCP `
        -LocalPort 8090, 8554, '8101-8132' -RemoteAddress LocalSubnet | Out-Null
    New-NetFirewallRule -DisplayName 'IP-camera bridge (UDP)' -Direction Inbound -Action Allow -Protocol UDP `
        -Program "$dir\python\python.exe" -RemoteAddress LocalSubnet | Out-Null
    Step 'Додаю завдання: міст запускається разом із Windows, вхід у систему не потрібен'
    $arg = '-u "{0}\bridge.py" "BRIDGE_DATA={1}" BRIDGE_LOG=1 "FFMPEG={0}\ffmpeg.exe"' -f $dir, $data
    $act = New-ScheduledTaskAction -Execute "$dir\python\python.exe" -Argument $arg -WorkingDirectory $dir
    # другий тригер — раз на 5 хв: якщо міст колись зупиниться, він запуститься знову (працюючий не дублюється)
    $trg = (New-ScheduledTaskTrigger -AtStartup), (New-ScheduledTaskTrigger -Once -At (Get-Date) -RepetitionInterval (New-TimeSpan -Minutes 5))
    $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
        -MultipleInstances IgnoreNew -ExecutionTimeLimit ([TimeSpan]::Zero)
    $who = New-ScheduledTaskPrincipal -UserId 'S-1-5-18' -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName $Task -Action $act -Trigger $trg -Settings $set -Principal $who -Force | Out-Null
    Start-ScheduledTask -TaskName $Task
    Step 'Чекаю на запуск моста'
    for ($i = 0; $i -lt 30; $i++) {
        Start-Sleep -Seconds 2
        try { $r = Invoke-RestMethod 'http://127.0.0.1:8090/api/info' -TimeoutSec 3 } catch { $r = $null }
        if ($r) { break }
    }
    if (-not $r) { throw "міст не відповів за хвилину. Журнал: $data\bridge.log" }
    $ip = (Get-NetIPConfiguration | Where-Object { $_.IPv4DefaultGateway } | Select-Object -First 1).IPv4Address.IPAddress
    Write-Host ''
    Write-Host "ГОТОВО. Сторінка моста: http://$($ip):8090" -ForegroundColor Green
    Write-Host "Поки міст увімкнено, комп'ютер не засинає сам."
    Start-Process 'http://127.0.0.1:8090'
}

function Remove-Local {
    $dir = Join-Path $env:ProgramFiles 'ipcam-bridge'
    Stop-Bridge $dir
    Unregister-ScheduledTask -TaskName $Task -Confirm:$false -ErrorAction SilentlyContinue
    Remove-Rules
    if (Test-Path "$dir\bridge.py") { Remove-Item $dir -Recurse -Force }
    Write-Host "Міст прибрано. Камери й паролі лишилися в $env:ProgramData\ipcam-bridge" -ForegroundColor Green
}

function Install-Remote($target, $user, $port) {
    if ("$user@$target" -notmatch '^[A-Za-z0-9._][A-Za-z0-9._-]*@[A-Za-z0-9][A-Za-z0-9._-]*$') { throw 'в адресі або імені є неприпустимі знаки' }
    if ("$port" -notmatch '^\d{1,5}$') { throw 'порт SSH — це число' }
    $ssh = (Get-Command ssh -ErrorAction SilentlyContinue).Source
    if (-not $ssh) { throw 'немає клієнта SSH: Параметри → Програми → Додаткові можливості → «Клієнт OpenSSH»' }
    $tgz = Join-Path ([IO.Path]::GetTempPath()) 'ipcam-bridge.tgz'
    & tar -czf $tgz -C $Src @Files
    if ($LASTEXITCODE -ne 0) { throw 'не вийшло зібрати архів (tar)' }
    # base64: двійкові дані через перенаправлений ввід різні версії PowerShell псують
    $b64 = "$tgz.txt"
    [IO.File]::WriteAllText($b64, ([Convert]::ToBase64String([IO.File]::ReadAllBytes($tgz)) -replace '(.{76})', "`$1`n") + "`n")
    Step "Крок 1 з 2: копіюю міст на $target. SSH попросить пароль користувача $user (символи не показуються)"
    $copy = 'rm -rf $HOME/ipcam-bridge-setup && mkdir -p $HOME/ipcam-bridge-setup && base64 -d | tar xzf - -C $HOME/ipcam-bridge-setup'
    $p = Start-Process $ssh -ArgumentList "-p $port -o StrictHostKeyChecking=accept-new $user@$target `"$copy`"" `
        -RedirectStandardInput $b64 -NoNewWindow -Wait -PassThru
    Remove-Item $tgz, $b64 -Force
    if ($p.ExitCode -ne 0) { throw 'не вийшло скопіювати: перевірте адресу, ім''я, пароль і чи ввімкнено SSH' }
    Step 'Крок 2 з 2: встановлюю. Пароль знадобиться ще раз: для входу і для прав адміністратора (sudo)'
    & $ssh -t -p $port "$user@$target" 'sudo sh $HOME/ipcam-bridge-setup/install.sh'
    if ($LASTEXITCODE -ne 0) { throw 'встановлення не завершилось — причина вище' }
    Start-Process "http://$($target):8090"
}

function Show-Wizard {
    Add-Type -AssemblyName System.Windows.Forms, System.Drawing
    [Windows.Forms.Application]::EnableVisualStyles()
    $f = New-Object Windows.Forms.Form -Property @{ Text = $Title; ClientSize = '520,400'; StartPosition = 'CenterScreen'
        FormBorderStyle = 'FixedDialog'; MaximizeBox = $false; Font = New-Object Drawing.Font('Segoe UI', 10) }
    $add = { param($type, $props) $c = New-Object "Windows.Forms.$type" -Property $props; $f.Controls.Add($c); $c }
    [void](& $add Label @{ Location = '20,16'; Size = '480,64'; Text = ("Міст приймає потоки камер ESP32-CAM і віддає їх регістраторам як H.264 зі звуком. " +
            "Він має працювати постійно, тож найкраще місце — сервер або регістратор, що завжди ввімкнений.") })
    $rs = & $add RadioButton @{ Location = '24,90'; Size = '470,26'; Text = 'Synology (через SSH)'; Checked = $true }
    $rl = & $add RadioButton @{ Location = '24,118'; Size = '470,26'; Text = 'Комп''ютер або сервер із Linux (через SSH)' }
    $rw = & $add RadioButton @{ Location = '24,146'; Size = '470,26'; Text = 'Цей комп''ютер (Windows)' }
    $rr = & $add RadioButton @{ Location = '24,174'; Size = '470,26'; Text = 'Прибрати міст із цього комп''ютера' }
    $l1 = & $add Label @{ Location = '24,216'; Size = '200,24'; Text = 'Адреса сервера' }
    $th = & $add TextBox @{ Location = '230,213'; Size = '260,26'; Text = '192.168.' }
    $l2 = & $add Label @{ Location = '24,248'; Size = '200,24'; Text = 'Користувач (адміністратор)' }
    $tu = & $add TextBox @{ Location = '230,245'; Size = '260,26'; Text = 'admin' }
    $l3 = & $add Label @{ Location = '24,280'; Size = '200,24'; Text = 'Порт SSH' }
    $tp = & $add TextBox @{ Location = '230,277'; Size = '70,26'; Text = '22' }
    $hint = & $add Label @{ Location = '24,312'; Size = '470,42'; ForeColor = 'DimGray' }
    $ok = & $add Button @{ Location = '300,358'; Size = '100,30'; Text = 'Далі'; DialogResult = 'OK' }
    $no = & $add Button @{ Location = '408,358'; Size = '92,30'; Text = 'Скасувати'; DialogResult = 'Cancel' }
    $f.AcceptButton = $ok; $f.CancelButton = $no
    $upd = {
        $r = $rs.Checked -or $rl.Checked
        foreach ($c in $l1, $l2, $l3, $th, $tu, $tp) { $c.Enabled = $r }
        $hint.Text = if ($rs.Checked) { 'Спершу на Synology: Панель керування → Термінал і SNMP → «Увімкнути службу SSH» (потім можна вимкнути).' }
        elseif ($rl.Checked) { 'Підійде Ubuntu, Debian, Raspberry Pi OS, Fedora та інші системи із systemd.' }
        elseif ($rw.Checked) { 'Windows попросить дозвіл адміністратора. Буде завантажено Python і ffmpeg (разом 130 МБ).' }
        else { 'Камери й паролі моста збережуться на випадок повторного встановлення.' }
    }
    foreach ($c in $rs, $rl, $rw, $rr) { $c.Add_CheckedChanged($upd) }
    & $upd
    if ($f.ShowDialog() -ne 'OK') { return $null }
    @{ Do = $(if ($rw.Checked) { 'local' } elseif ($rr.Checked) { 'remove' } else { 'ssh' }); Target = $th.Text.Trim(); User = $tu.Text.Trim(); Port = $tp.Text.Trim() }
}

if ($MyInvocation.InvocationName -eq '.') { return }  # підключення для перевірок: лише функції
try {
    foreach ($f in $Files) { if (-not (Test-Path (Join-Path $Src $f))) { throw "поруч немає файлу $f — розпакуйте архів повністю" } }
    if ($Do) {
        $me = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
        if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
            Start-Process powershell.exe -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Do $Do -Pause"
            return
        }
        if ($Do -eq 'local') { Install-Local } else { Remove-Local }
    } else {
        $w = Show-Wizard
        if (-not $w) { return }
        if ($w.Do -eq 'ssh') { $Pause = $true; Install-Remote $w.Target $w.User $w.Port }
        else { Start-Process powershell.exe -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Do $($w.Do) -Pause" }
    }
} catch {
    Write-Host ''
    Write-Host "ПОМИЛКА: $($_.Exception.Message)" -ForegroundColor Red
    $Pause = $true
}
if ($Pause) { Write-Host ''; Read-Host 'Натисніть Enter, щоб закрити вікно' | Out-Null }
