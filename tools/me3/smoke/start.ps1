# ME3 PC smoke run (2026-12-22), after Lazarus's tools\win\smoke_me2_pc.ps1: starts out\pc\sa2.exe with its own empty user
# data folder (the player's careers are never opened), sound off, no real controller, and input only from <run>\input.txt
# (SA2_AUTO_INPUT=@file; press.ps1 appends to it). Writes <run>\pid.txt and returns at once.
param([string]$Name = 'newgame', [int]$Height = 720, [string]$InputScript = '', [string[]]$ExtraArguments = @(), [string]$Save = '',
    [int]$Slot = 0)  # Slot 1, 2, 3: runs side by side (parallel.ps1); only slot 1 uses the shared pipeline cache file
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$pc = Join-Path $root 'out\pc'
if (-not $Slot -and (Get-Process sa2 -ErrorAction SilentlyContinue)) { throw 'sa2.exe is already running' }
$run = Join-Path $root ("out\validation\{0}_{1}" -f $(if ($Slot) { "$Name$Slot" } else { $Name }), (Get-Date -Format 'MMdd_HHmmss'))
New-Item -ItemType Directory -Force -Path (Join-Path $run 'userdata') | Out-Null
if ($Save) {  # a COPY of one save of a career (<user data>\<profile>\4541095D\00000001\<career>\x.xbsav) and its header: Resume loads it
    $file = Get-Item -LiteralPath $Save; $career = $file.Directory; $title = $career.Parent.Parent
    $to = Join-Path $run ("userdata\{0}\4541095D" -f $title.Parent.Name)
    New-Item -ItemType Directory -Force -Path "$to\00000001\$($career.Name)", "$to\Headers\00000001" | Out-Null
    Copy-Item -LiteralPath $file.FullName -Destination "$to\00000001\$($career.Name)"
    Copy-Item -LiteralPath (Join-Path $title.FullName "Headers\00000001\$($career.Name).header") -Destination "$to\Headers\00000001"
    # The player's profile settings: without them the main menu has no Resume.
    $settings = Join-Path $title.Parent.Parent.FullName '4541095D\profile'
    if (Test-Path $settings) { New-Item -ItemType Directory -Force -Path "$run\userdata\4541095D" | Out-Null; Copy-Item -Recurse -LiteralPath $settings -Destination "$run\userdata\4541095D" }
}
$live = Join-Path $run 'input.txt'
[IO.File]::WriteAllText($live, $InputScript)
$arguments = @('--fullscreen=false', '--audio_mute=true', '--mnk_mode=true', '--mnk_mouse=false', '--input_backend=none',
    "--sa2_dlc_dir=`"$pc\dlc_extracted`"", "--user_data_root=`"$run\userdata`"", "--log_file=`"$run\runtime.log`"",
    '--log_flush_interval=1', "--sa2_render_height_handheld=$Height", "--sa2_render_height_docked=$Height") + $ExtraArguments
if ($Slot -gt 1) { $arguments += '--banjo_renut_pipeline_cache=false' }
$env:SA2_AUTO_INPUT = "@$live"
try {
    $process = Start-Process -FilePath (Join-Path $pc $(if ($env:ME3_SMOKE_EXE) { $env:ME3_SMOKE_EXE } else { 'sa2.exe' })) -ArgumentList $arguments -WorkingDirectory $pc -PassThru
} finally { $env:SA2_AUTO_INPUT = $null }
$process.Id | Set-Content -LiteralPath (Join-Path $run 'pid.txt')
$arguments | Set-Content -LiteralPath (Join-Path $run 'arguments.txt')
$run
