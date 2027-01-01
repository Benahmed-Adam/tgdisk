# Installs, tries and uninstalls tgdisk silently. Made for GitHub: it changes the PATH and the programs of the current user.
$ErrorActionPreference = "Stop"
if (-not $env:CI) { throw "this test installs and removes tgdisk: run it on a disposable machine, with CI=1" }
$app   = "$env:LOCALAPPDATA\Programs\tgdisk"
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
foreach ($pass in 1, 2) {  # the second one is an update
    Invoke-Silently $setup.FullName "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=$env:TEMP\tgdisk-setup.log"
    Assert ((Get-UserPath) -eq "C:\before;C:\after;$app") "PATH after installation $pass`: $(Get-UserPath)"
}
Assert (Test-Path $driver) "WinFsp is missing"
Assert (Test-Path "$([Environment]::GetFolderPath('Startup'))\tgdisk.lnk") "no shortcut in the Startup folder"
Assert ((Get-Item "$app\THIRD-PARTY-NOTICES.txt").Length -gt 10KB) "third-party licenses are missing"

$store = "$env:TEMP\tgdisk-store"
& "$app\tgdisk.exe" --local-store $store create Test --size 1GB
Assert ($LASTEXITCODE -eq 0) "create failed"
& "$app\tgdisk.exe" --local-store $store put "$app\README.md" /
Assert ($LASTEXITCODE -eq 0) "put failed"

Invoke-Silently "$app\unins000.exe" "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART"
for ($i = 0; (Test-Path $app) -and $i -lt 50; $i++) { Start-Sleep -Milliseconds 200 }  # it deletes itself after it ends
Assert (-not (Test-Path $app)) "$app remains after uninstalling"
Assert ((Get-UserPath) -eq "C:\before;C:\after") "PATH after uninstalling: $(Get-UserPath)"
Assert (Test-Path "$env:LOCALAPPDATA\tgdisk\data\disks\Test\index.db") "uninstalling deleted the data"
"The installer works."
