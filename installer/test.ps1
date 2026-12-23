# Installs, updates and removes Yuppi for real, without windows. Usage: test.ps1 YuppiSetup.exe
# Your search data stays; a running Yuppi is closed. Refuses to run where Yuppi is installed.
param([Parameter(Mandatory)][string]$Setup)
$ErrorActionPreference = 'Stop'
$dir = "$env:LOCALAPPDATA\Programs\Yuppi"
$data = "$env:LOCALAPPDATA\Yuppi"
$link = "$([Environment]::GetFolderPath('Programs'))\Yuppi.lnk"
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$apps = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Yuppi'
if (Test-Path $dir) { throw "$dir already exists" }
if (Get-ItemProperty $run -Name Yuppi -ErrorAction SilentlyContinue) { throw 'Yuppi already starts with Windows' }

$script:bad = 0
function Check($what, $ok) { if ($ok) { "ok    $what" } else { "FAIL  $what"; $script:bad++ } }
function Go($exe, $arguments) { (Start-Process $exe $arguments -Wait -PassThru).ExitCode }
function RunValue { (Get-ItemProperty $run -ErrorAction SilentlyContinue).Yuppi }

New-Item -ItemType Directory -Force $data | Out-Null
$usage = Test-Path "$data\usage.tsv"
if (-not $usage) { Set-Content "$data\usage.tsv" '' }

Check 'install' ((Go $Setup '/S') -eq 0)
Check 'yuppi.exe is there' (Test-Path "$dir\yuppi.exe")
Check 'version matches the setup' ((Get-Item "$dir\yuppi.exe").VersionInfo.ProductVersion -eq (Get-Item $Setup).VersionInfo.ProductVersion)
Check 'start menu entry' (Test-Path $link)
Check 'starts with Windows' ((RunValue) -eq "`"$dir\yuppi.exe`" --background")
Check 'listed in the Windows apps' ((Get-ItemProperty $apps).DisplayVersion -eq (Get-Item $Setup).VersionInfo.ProductVersion)
Check 'not started by itself' (-not (Get-Process yuppi -ErrorAction SilentlyContinue))

$p = Start-Process "$dir\yuppi.exe" '--background' -PassThru
$p.WaitForExit(3000) | Out-Null
Check 'installed Yuppi runs' (-not $p.HasExited)
Remove-ItemProperty $run -Name Yuppi
[IO.File]::WriteAllText("$dir\mine.txt", 'not from Yuppi')

Check 'update while it runs' ((Go $Setup '/S') -eq 0)
Check 'the old one was closed' ($p.WaitForExit(1000))
Check 'nothing left over' (-not (Get-ChildItem "$dir\*.old", "$dir\*.new"))
Check 'autostart stays off' (-not (RunValue))

$own = (Get-ItemProperty $apps).QuietUninstallString
Check 'uninstall' ((Go "$dir\YuppiSetup.exe" '--uninstall /S') -eq 0)
Check 'uninstall command is right' ($own -eq "`"$dir\YuppiSetup.exe`" --uninstall /S")
Check 'programs are gone' (-not (Get-ChildItem "$dir\*.exe"))
Check 'foreign file stays' (Test-Path "$dir\mine.txt")
Check 'start menu and app list are clean' (-not (Test-Path $link) -and -not (Test-Path $apps))
Check 'search data stays' (Test-Path "$data\usage.tsv")
Remove-Item "$dir\mine.txt"; Remove-Item $dir
if (-not $usage) { Remove-Item "$data\usage.tsv" }
Start-Sleep 4
Check 'temp is clean' (-not (Get-ChildItem "$env:TEMP\YuppiSetup-*.exe"))
if ($script:bad) { "$script:bad failed"; exit 1 }
'all good'
