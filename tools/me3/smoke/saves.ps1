# ME3 PC smoke test over many saves (2026-12-24), logs only, no pictures: every setting of a console toml that means something on the
# PC, plus groups of built-in checks. Several games side by side. Input after the load: walk, turn, shoot, cover.
#   powershell -File tools\me3\smoke\saves.ps1 -List <file: "name|mode|save.xbsav" a line> -Out <results.txt> [-Toml out\me3_b90.toml]
# Then: python tools/me3/smoke/saves_report.py <results.txt>
param([Parameter(Mandatory)][string]$List, [Parameter(Mandatory)][string]$Out, [string]$Toml = 'out\me3_b90.toml', [int]$Seconds = 125, [int]$AtOnce = 5, [string]$MoreInput = '')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$skip = '^(log_|switch_|input_|game_overlay|me3_language|me3_title_hd|me3_switch_|me3_pipeline_seed|me3_dksh_ram|banjo_renut_ab_target|me3_shader_prep_priority)'
$base = foreach ($l in Get-Content $Toml) {
    if ($l -match '^([a-z0-9_]+)\s*=\s*("[^"]*"|[^#\s]+)' -and $Matches[1] -notmatch $skip) { '--{0}={1}' -f $Matches[1], $Matches[2].Trim('"') } }
$base += '--renut_vsync=false', '--input_rumble_async=true'
$modes = @{
    live = @()
    # none of the toml's settings: is a fault ours or the save's?
    plain = '--renut_vsync=false', '--me3_export_index=false', '--me3_native_index=false', '--me3_texture_wait_ms=9', '--me3_texture_wait_frame_ms=0',
        '--filesystem_pack_window_kb=64', '--filesystem_name_index=false', '--sa2_io_readahead=false', '--me3_shader_prep_direct=false'
    # the game thread, the sound, the job threads, files
    game = 'me3_actor_ticks_check', 'me3_actor_updates_check', 'me3_loading_check', 'me3_particle_verts_check', 'me3_particles_live_copy_check',
        'me3_particles_check_verify', 'me3_pose_buffers_check', 'me3_pose_native_check', 'me3_texture_update_check', 'sa2_io_readahead_verify' |
        ForEach-Object { "--$_=true" }
    # our own static lists and the native device code
    draw = 'me3_static_prepass_check', 'me3_static_base_check', 'me3_static_light_check', 'me3_object_table_check',
        'me3_native_setters_check', 'me3_native_mesh_params_check', 'me3_native_material_check' | ForEach-Object { "--$_=true" }
    # the static lists made on another core; the three checks above keep it from working
    # A PC is too fast for the toml's limits: with them the helpers rest all the time and nothing is tested.
    helper = '--me3_static_helper_check=true', '--me3_static_helper_rest_ms=0', '--me3_particles_alone_us=0'
    # everything as in the toml, the helpers always at work, no checks
    busy = '--me3_static_helper_rest_ms=0', '--me3_particles_alone_us=0', '--me3_particles_parallel_log=1'
    # garbage collection and level removal: ours against the game's
    gctimes = '--me3_gc_times=true', '--me3_gc_mark=true', '--me3_gc_list=true', '--me3_gc_no_wait=true'
    gctold = '--me3_gc_told_classes=true', '--me3_gc_times=true'
    gchash = '--me3_gc_times=true', '--me3_gc_told_classes=true', '--me3_gc_unhash=true', '--me3_gc_unhash_check=true', '--me3_gc_list_check=true'
    gchashtime = '--me3_gc_times=true', '--me3_gc_unhash=true'
    gcmark = '--me3_gc_times=true', '--me3_gc_first_pass=true', '--me3_gc_mark_check=true'
    gccold = '--me3_gc_times=true', '--me3_gc_first_pass=true', '--me3_gc_mark_bench=4'
    gctoldcold = '--me3_gc_times=true', '--me3_gc_told_cold=true'
    gchashcold = '--me3_gc_times=true', '--me3_gc_told_cold=true', '--me3_gc_unhash=true'
    gcplaintime = '--me3_gc_times=true'
    gctheirs = '--me3_gc_times=true', '--me3_gc_mark=false'
    # collections in a row become one, against the game's timing
    gcgap = '--me3_gc_times=true', '--me3_gc_min_gap_s=20', '--me3_level_unload_check=true'
    gcnogap = '--me3_gc_times=true', '--me3_gc_min_gap_s=0'
    gclist = 'me3_gc_times', 'me3_gc_mark', 'me3_gc_list', 'me3_gc_no_wait', 'me3_gc_list_check' | ForEach-Object { "--$_=true" }
    gc = 'me3_gc_mark_check', 'me3_gc_times', 'me3_level_unload_check', 'me3_gc_list', 'me3_gc_no_wait', 'me3_gc_list_check' | ForEach-Object { "--$_=true" }
    # the older grouping, which the static lists replace, Umbra's boxes without our own visibility, and the texture cards
    group = 'me3_prepass_batch_check', 'me3_base_batch_check', 'me3_light_lists_check', 'me3_card_blocks_check', 'me3_native_umbra_tests_check' | ForEach-Object { "--$_=true" }
}
$modes.game += '--me3_particles_parallel_log=1', '--me3_sound_native=2', '--me3_script_native=2', '--me3_native_lzx_checks=1000000'
$modes.group += '--me3_static_prepass=false', '--me3_static_base=false', '--me3_static_light=false', '--me3_static_helper=false', '--me3_own_visibility=false'
$keys = '30:START;34:START;38:START;42:START;58:A;62:A;66:A;70:A;74:A;78:A;' +
    '80:LY+:2;82:RX+:2;85:LY+:3;89:RT:2;92:RX-:3;96:LY+:4;101:RT:2;104:A;106:RX+:3;110:LY-:2;113:RT:2;116:LY+:4;' + $MoreInput
$todo = [Collections.Queue]::new(@(Get-Content $List | Where-Object { $_ -match '\|' })); $live = @{}
Set-Content $Out $null
while ($todo.Count -or $live.Count) {
    foreach ($slot in 1..$AtOnce) {
        if ($live[$slot]) {
            $r = $live[$slot]; $ended = $r.p.HasExited
            if ($ended -or ((Get-Date) - $r.t).TotalSeconds -ge $Seconds) {
                $mb = 0; if (-not $ended) { $r.p.Refresh(); $mb = [int]($r.p.PeakWorkingSet64 / 1MB); Stop-Process -Id $r.p.Id -Force; $r.p.WaitForExit() }
                "$($r.name)|$($r.mode)|$($r.run)|$(if ($ended) { "ENDED BY ITSELF after $([int]((Get-Date) - $r.t).TotalSeconds) s, code $($r.p.ExitCode)" } else { 'ran' })|$mb" | Add-Content $Out
                $live.Remove($slot)
            }
        } elseif ($todo.Count) {
            $name, $mode, $save = $todo.Dequeue() -split '\|'
            $m = if ($mode -eq 'plain') { } else { $base | Where-Object { $k = ($_ -split '=')[0]; -not ($modes[$mode] | Where-Object { ($_ -split '=')[0] -eq $k }) } }
            $run = & (Join-Path $PSScriptRoot 'start.ps1') -Name "saves_${name}_${mode}_" -Height 360 -InputScript $keys -ExtraArguments (@($m) + $modes[$mode] | Where-Object { $_ }) -Save $save -Slot $slot
            $p = Get-Process -Id ([int](Get-Content (Join-Path $run 'pid.txt'))); $null = $p.Handle
            $live[$slot] = @{ name = $name; mode = $mode; run = $run; p = $p; t = Get-Date }
            Start-Sleep 3
        }
    }
    Start-Sleep 1
}
