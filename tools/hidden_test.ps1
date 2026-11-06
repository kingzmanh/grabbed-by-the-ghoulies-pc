# Unattended hidden+muted test run in build\test (separate ini/saves from the user's build\bin).
param([int]$secs = 120, [string]$ini = "dump_every=150`r`nautopress=1", [int]$scale = 2, [string]$video = "")
$root = Split-Path $PSScriptRoot -Parent
$t = "$root\build\test"
New-Item -ItemType Directory -Force $t | Out-Null
Copy-Item "$root\build\bin\Grabbed by the Ghoulies.exe", "$root\build\bin\ghoulies.dll" $t -Force
Get-ChildItem "$t\shots" -Filter *.bmp -ErrorAction SilentlyContinue | Remove-Item
Set-Content "$t\Grabbed by the Ghoulies.ini" "[video]`r`nrender_scale=$scale`r`n$video`r`n[debug]`r`nhidden=1`r`n$ini"
$p = Start-Process "$t\Grabbed by the Ghoulies.exe" -WorkingDirectory $t -PassThru
Start-Sleep $secs
try { $p.Kill() } catch {}
Get-Content "$t\ghoulies.log" | Select-String "frame \d+|FATAL|EXCEPTION|HLSL compile|failed" | Select-Object -Last 12 | % { $_.Line }
