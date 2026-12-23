# ME3 PC smoke test (2026-12-22): new game -> Male -> Action -> no Genesis comic -> opening video (cannot be skipped) ->
# the in-game Vancouver opening, untouched. Its own empty user data; one picture every 15 s; stops the game at the end and
# prints PASS / FAIL with the reasons. About 5 minutes. The heaviest shot (~2,000 draws a frame) is ~220 s in.
#   powershell -File tools\me3\smoke\newgame.ps1 [-Seconds 300] [-Census] [-ExtraArguments '--cvar=value',...]
param([int]$Seconds = 300, [switch]$Census, [int]$Height = 720, [int]$ShotEvery = 15, [string[]]$ExtraArguments = @(),
    [int]$Slot = 0)  # 1, 2, 3: runs side by side, as start.ps1
$ErrorActionPreference = 'Stop'
if ($Census) { $ExtraArguments = @('--me3_static_replay_compare=true', '--me3_prepass_umbra_cut=20') + $ExtraArguments }
# Seconds from the game's first pad read. START until the main menu is up (it does nothing there), then the menu path.
$script = '30:START;34:START;38:START;42:START;58:A;64:A;70:A;75:A;84:B;'
$run = & (Join-Path $PSScriptRoot 'start.ps1') -Name newgame -Height $Height -Slot $Slot -InputScript $script -ExtraArguments $ExtraArguments
$run
$id = [int](Get-Content (Join-Path $run 'pid.txt'))
$p = Get-Process -Id $id; $begin = Get-Date; $k = 0; $why = @()
while (((Get-Date) - $begin).TotalSeconds -lt $Seconds -and -not $p.HasExited) {
    Start-Sleep 1
    if (((Get-Date) - $begin).TotalSeconds -ge $ShotEvery * ($k + 1)) {
        $k++
        try { & (Join-Path $PSScriptRoot 'shot.ps1') -Run $run -Out (Join-Path $run ('t{0:d3}.png' -f ($ShotEvery * $k))) | Out-Null } catch { }
    }
}
if ($p.HasExited) { $why += "the game ended by itself after $([int]((Get-Date) - $begin).TotalSeconds) s" }
else { Stop-Process -Id $id -Force; $p.WaitForExit() }
$log = Join-Path $run 'runtime.log'
$draws = @(Select-String -LiteralPath $log -Pattern '\[game-draws\] \d+ swaps: ([\d.]+) game draws a frame \(min \d+, max (\d+)\)')
$peak = 0; foreach ($d in $draws) { $peak = [Math]::Max($peak, [int]$d.Matches[0].Groups[2].Value) }
if ($peak -lt 1500) { $why += "the heavy shot was not reached (at most $peak draws a frame)" }
if ($Census) {
    $bad = @(Select-String -LiteralPath $log -Pattern 'the same, [1-9]\d* different|, [1-9]\d* NOT exact|, [1-9]\d* did NOT')
    if ($bad.Count) { $why += "$($bad.Count) census lines with a mismatch" }
    python -I (Join-Path $PSScriptRoot 'batch_report.py') $log
}
"most draws in a frame: $peak"
if ($why.Count) { "FAIL: " + ($why -join '; '); exit 1 } else { 'PASS' }
