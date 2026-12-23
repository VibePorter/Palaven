# ME3 PC smoke test (2026-12-22): resumes a COPY of one save and stands still; a picture every ShotEvery s, then stops the game.
#   powershell -File tools\me3\smoke\resume.ps1 -Save <...\career\Save_0006.xbsav> [-Seconds 170] [-MoreInput '80:RX+:3;84:LY+:2;'] [-ExtraArguments '--cvar=value',...]
param([Parameter(Mandatory)][string]$Save, [int]$Seconds = 170, [int]$Height = 360, [int]$ShotEvery = 15, [string]$MoreInput = '', [string[]]$ExtraArguments = @(), [int]$Slot = 0)
$ErrorActionPreference = 'Stop'
$script = '30:START;34:START;38:START;42:START;58:A;' + $MoreInput
$run = & (Join-Path $PSScriptRoot 'start.ps1') -Name resume -Height $Height -InputScript $script -ExtraArguments $ExtraArguments -Save $Save -Slot $Slot
$run
$id = [int](Get-Content (Join-Path $run 'pid.txt'))
$p = Get-Process -Id $id; $begin = Get-Date; $k = 0
while (((Get-Date) - $begin).TotalSeconds -lt $Seconds -and -not $p.HasExited) {
    Start-Sleep 1
    if (((Get-Date) - $begin).TotalSeconds -ge $ShotEvery * ($k + 1)) {
        $k++
        try { & (Join-Path $PSScriptRoot 'shot.ps1') -Run $run -Out (Join-Path $run ('t{0:d3}.png' -f ($ShotEvery * $k))) | Out-Null } catch { }
    }
}
$self = $p.HasExited
if (-not $self) { Stop-Process -Id $id -Force; $p.WaitForExit() }
$draws = @(Select-String -LiteralPath (Join-Path $run 'runtime.log') -Pattern '\[game-draws\] \d+ swaps: ([\d.]+) game draws a frame \(min \d+, max (\d+)\)')
$draws | Select-Object -Last 4 | ForEach-Object { "draws a frame $($_.Matches[0].Groups[1].Value), most $($_.Matches[0].Groups[2].Value)" }
if ($self) { 'FAIL: the game ended by itself'; exit 1 } else { 'RAN' }
