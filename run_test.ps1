# dev helper: run the port for N seconds, kill it, print log tail
param([int]$secs=8,[int]$tail=40)
$b="$PSScriptRoot\build\bin"
$p=Start-Process "$b\Grabbed by the Ghoulies.exe" -WorkingDirectory $b -PassThru
Start-Sleep $secs
if(!$p.HasExited){$p.Kill()}
Get-Process "Grabbed by the Ghoulies" -ErrorAction SilentlyContinue | % { $_.Kill() }
Get-Content "$b\ghoulies.log" -Tail $tail
