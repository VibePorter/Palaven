# A long play session on PC under RenderDoc with the useful logs on (2026-12-23). Continues from the newest save of the earlier
# "mars" sessions (always a copy; the first time from the one noted in out\pc\saves\mars.txt). F12 = capture. Settings as in console build B89, plus:
#   me3_hitch_ms            every frame of 100 ms or more, with what each thread was doing ("[hitch]", "[tex-wait]")
#   me3_frame_trace         frame time and draws once a second ("[trace]"), to match a capture's time with the log
#   me3_shader_origin_dir   where the shaders come from that no package holds ("[shader-origin]")
param([string]$Save = '', [string]$Name = 'mars', [switch]$ListOnly)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $Save) {
    $newest = Get-ChildItem "$root\out\validation\renderdoc_${Name}_*\userdata\*\4541095D\00000001\*\*.xbsav" -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -notlike 'NewGamePlus*' } | Sort-Object LastWriteTime | Select-Object -Last 1
    if ($newest) { $Save = $newest.FullName }  # else renderdoc_save.ps1 takes the one noted in out\pc\saves\<Name>.txt
}
$extra = @('--me3_particles_check_cache=true', '--me3_anim_unseen_half=true', '--me3_anim_small_half=0.2', '--me3_byte_loops=true', '--me3_script_native=1',
    '--me3_sound_native=1', '--me3_hitch_ms=100', '--me3_frame_trace=30', '--me3_shader_origin_dir=shader_origin',
    # less popping behind doors and on turns (2026-12-23, not in B89)
    '--me3_own_visibility_doors=true', '--me3_own_visibility_quick=true', '--me3_own_visibility_lead=8', '--me3_own_visibility_retest_moving=2')
"save: $Save"
if ($ListOnly) { $extra; return }
& (Join-Path $PSScriptRoot 'renderdoc_save.ps1') -Name $Name -Save $Save -ExtraArguments $extra
