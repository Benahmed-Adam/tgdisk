# Builds build\installer\tgdisk-<version>-setup.exe from the programs already compiled. Needs Inno Setup.
$ErrorActionPreference = "Stop"
$root   = Resolve-Path "$PSScriptRoot\..\.."
$output = "$root\build\installer"
New-Item -ItemType Directory -Force $output | Out-Null
if ((Get-Content "$root\CMakeLists.txt" -Raw) -notmatch 'project\(tgdisk VERSION ([\d.]+)') { throw "version not found" }
$version = $Matches[1]

# Official installer of WinFsp, unmodified, as its license requires.
$winfsp = "$output\winfsp-2.2.26323.msi"
if (-not (Test-Path $winfsp)) {
    Invoke-WebRequest "https://github.com/winfsp/winfsp/releases/download/v2.2/winfsp-2.2.26323.msi" -OutFile $winfsp -UseBasicParsing
}
if ((Get-FileHash $winfsp).Hash -ne "36CE01F9EEDBBE6842B7FB4BEDC79D7D4F71983E8ACEB6877B46A07B331C7E19") {
    throw "$winfsp is not the expected file"
}

# The licenses of the libraries linked into the programs require their text to come along.
$notices = "$output\THIRD-PARTY-NOTICES.txt"
Get-ChildItem "$root\build\windows\vcpkg_installed\x64-windows-tgdisk\share\*\copyright" |
    Where-Object { $_.Directory.Name -notmatch '^(vcpkg-|catch2|gperf)' } |
    ForEach-Object { "==== $($_.Directory.Name) ====", (Get-Content $_ -Raw -Encoding UTF8), "" } |
    Set-Content $notices -Encoding UTF8

$iscc = Get-Item "${env:ProgramFiles(x86)}\Inno Setup *\ISCC.exe", "$env:ProgramFiles\Inno Setup *\ISCC.exe" -ErrorAction SilentlyContinue |
    Select-Object -First 1
if (-not $iscc) { throw "Inno Setup is missing: https://jrsoftware.org/isdl.php" }
& $iscc /Qp "/O$output" "/DVersion=$version" "/DPrograms=$root\build\windows\RelWithDebInfo" "/DWinFsp=$winfsp" "/DNotices=$notices" "$PSScriptRoot\tgdisk.iss"
if ($LASTEXITCODE -ne 0) { throw "ISCC failed" }
