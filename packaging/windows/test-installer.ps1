# Installs, tries and uninstalls tgdisk silently. Made for GitHub: it changes the PATH and the programs of the current user.
$ErrorActionPreference = "Stop"
if (-not $env:CI) { throw "this test installs and removes tgdisk: run it on a disposable machine, with CI=1" }
$app   = "$env:LOCALAPPDATA\Programs\tgdisk"
$menu  = "$([Environment]::GetFolderPath('Programs'))\tgdisk"
$local = "$env:LOCALAPPDATA\tgdisk"
$startup = "$([Environment]::GetFolderPath('Startup'))\tgdisk.lnk"
$setup = Get-Item "$PSScriptRoot\..\..\build\installer\tgdisk-*-setup.exe"
function Get-UserPath { (Get-Item HKCU:\Environment).GetValue("Path", "", "DoNotExpandEnvironmentNames") }
function Invoke-Silently($program, $arguments) {
    $process = Start-Process $program $arguments -PassThru -Wait
    if ($process.ExitCode -ne 0) { throw "$program ended with code $($process.ExitCode)" }
}
function Assert($condition, $message) { if (-not $condition) { throw $message } }

$driver = "${env:ProgramFiles(x86)}\WinFsp\bin\winfsp-x64.dll"
Assert (-not (Test-Path $driver)) "WinFsp is already there: nothing would show that the installer brings it"
[Environment]::SetEnvironmentVariable("Path", "C:\before;C:\after", "User")
function Install { Invoke-Silently $setup.FullName "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=$env:TEMP\tgdisk-setup.log" }
function Uninstall($option) {
    Invoke-Silently "$app\unins000.exe" "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=$env:TEMP\tgdisk-uninstall.log $option"
    for ($i = 0; (Test-Path $app) -and $i -lt 50; $i++) { Start-Sleep -Milliseconds 200 }  # it deletes itself after it ends
    Assert (-not (Test-Path $app)) "$app remains after uninstalling"
    Assert (-not (Test-Path $menu)) "$menu remains after uninstalling"
    Assert (-not (Test-Path $startup)) "$startup remains after uninstalling"
    Assert (-not (Get-Process tgdisk, tgdiskd, tgdiskw -ErrorAction SilentlyContinue)) "a program still runs after uninstalling"
    Assert ((Get-UserPath) -eq "C:\before;C:\after") "PATH after uninstalling: $(Get-UserPath)"
}
# The installer and the uninstaller must close the window, which would keep its program in use.
function Open-Window {
    $window = Start-Process "$app\tgdiskw.exe" -PassThru
    for ($i = 0; $window.MainWindowTitle -ne "tgdisk" -and $i -lt 100; $i++) { Start-Sleep -Milliseconds 200; $window.Refresh() }
    Assert ($window.MainWindowTitle -eq "tgdisk") "the window does not open"
}
foreach ($pass in 1, 2) {  # the second one is an update
    Install
    Assert (-not (Get-Process tgdiskw -ErrorAction SilentlyContinue)) "the window is still open after installation $pass"
    Open-Window
    Assert ((Get-UserPath) -eq "C:\before;C:\after;$app") "PATH after installation $pass`: $(Get-UserPath)"
}
Assert (Test-Path $driver) "WinFsp is missing"
foreach ($program in "tgdisk", "tgdiskd", "tgdiskw") { Assert (Test-Path "$app\$program.exe") "$program.exe is missing" }
$shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut($startup)
Assert ($shortcut.TargetPath -eq "$app\tgdiskw.exe" -and $shortcut.Arguments -eq "--startup") "the icon does not start with Windows"
Assert (Test-Path "$menu\tgdisk.lnk") "no shortcut to the window in the Start menu"
Assert (Test-Path "$menu\Uninstall tgdisk.lnk") "no uninstaller in the Start menu"
Assert ((Get-Item "$app\THIRD-PARTY-NOTICES.txt").Length -gt 10KB) "third-party licenses are missing"

$store = "$env:TEMP\tgdisk-store"
& "$app\tgdisk.exe" --local-store $store create Test --size 1GB
Assert ($LASTEXITCODE -eq 0) "create failed"
& "$app\tgdisk.exe" --local-store $store put "$app\README.md" /
Assert ($LASTEXITCODE -eq 0) "put failed"

# By default the settings and the files waiting to be sent stay, and only the cache goes.
New-Item -ItemType Directory -Force "$local\data\disks\Test\staging", "$local\cache" | Out-Null
Set-Content "$local\data\disks\Test\staging\waiting" "not sent"
Set-Content "$local\cache\frame" "downloaded"
Uninstall
Assert (Test-Path "$local\data\disks\Test\index.db") "uninstalling deleted the data"
Assert (Test-Path "$local\data\disks\Test\staging\waiting") "uninstalling deleted a file not sent yet"
Assert (Test-Path "$env:APPDATA\tgdisk\config.toml") "uninstalling deleted the settings"
Assert (-not (Test-Path "$local\cache")) "the cache remains after uninstalling"
Assert (Select-String "$env:TEMP\tgdisk-uninstall.log" -Pattern "files not sent to Telegram yet: 1\." -Quiet) "no warning about the file not sent yet"

Install
Uninstall "/DELETEDATA"
Assert (-not (Test-Path $local)) "$local remains after /DELETEDATA"
Assert (-not (Test-Path "$env:APPDATA\tgdisk")) "the settings remain after /DELETEDATA"
"The installer and the uninstaller work."
