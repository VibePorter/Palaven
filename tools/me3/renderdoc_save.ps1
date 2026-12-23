# ME3 PC under RenderDoc, resuming a COPY of one save, for the user to play (2026-12-23): sound, controller and keyboard on; the menu
# presses are made by script. Parts are set as in console build B86 (-Plain: the PC defaults). F12 = capture, out\pc\captures\<Name>_frameN.rdc.
param([string]$Save = '', [string]$Name = 'london', [int]$Height = 720, [switch]$Plain, [string[]]$ExtraArguments = @())
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; $pc = "$root\out\pc"
if (-not $Save) {  # without -Save: the path written in out\pc\saves\<Name>.txt
    $noted = "$pc\saves\$Name.txt"
    if (-not (Test-Path $noted)) { throw "give -Save <...\career\Save_0006.xbsav>, or write that path into $noted" }
    $Save = (Get-Content -LiteralPath $noted -TotalCount 1).Trim()
}
if (Get-Process sa2 -ErrorAction SilentlyContinue) { throw 'sa2.exe is already running' }
$run = "$root\out\validation\renderdoc_{0}_{1}" -f $Name, (Get-Date -Format 'MMdd_HHmmss')
$file = Get-Item -LiteralPath $Save; $career = $file.Directory; $title = $career.Parent.Parent
$to = "$run\userdata\$($title.Parent.Name)\4541095D"
New-Item -ItemType Directory -Force -Path "$to\00000001\$($career.Name)", "$to\Headers\00000001", "$run\userdata\4541095D", "$pc\captures" | Out-Null
Copy-Item -LiteralPath $file.FullName -Destination "$to\00000001\$($career.Name)"
Copy-Item -LiteralPath "$($title.FullName)\Headers\00000001\$($career.Name).header" -Destination "$to\Headers\00000001"
$settings = "$($title.Parent.Parent.FullName)\4541095D\profile"
if (Test-Path $settings) { Copy-Item -Recurse -LiteralPath $settings -Destination "$run\userdata\4541095D" }
$b86 = @('light_lists=true','umbra_latent=2','umbra_shapes=2','umbra_retest_frames=8','umbra_retest_occluded=4','umbra_cpu=0','prepass_umbra_cut=20',
    'prepass_batch=true','base_batch=true','base_batch_textures=true','object_table=true','own_visibility=true','own_visibility_new_max=100',
    'static_prepass=true','static_base=true','static_light=true','static_helper=true','particles_live_copy=true','particles_parallel=true',
    'particles_parallel_pack=true','particle_verts=true','texture_update=true','occlusion_no_wait=true','game_aa=0','motion_blur=false',
    'motion_blur_shader_disable=true') | ForEach-Object { "--me3_$_" }
$arguments = @('--fullscreen=false', '--mnk_mode=true', '--mnk_mouse=false', "--sa2_dlc_dir=`"$pc\dlc_extracted`"", "--user_data_root=`"$run\userdata`"",
    "--log_file=`"$run\runtime.log`"", '--log_flush_interval=1', "--sa2_render_height_handheld=$Height", "--sa2_render_height_docked=$Height") +
    $(if (-not $Plain) { $b86 }) + $ExtraArguments
[IO.File]::WriteAllText("$run\input.txt", '30:START;34:START;38:START;42:START;58:A;')
$arguments | Set-Content -LiteralPath "$run\arguments.txt"
$env:SA2_AUTO_INPUT = "@$run\input.txt"
try {
    Start-Process 'C:\Program Files\RenderDoc\renderdoccmd.exe' -WindowStyle Hidden -WorkingDirectory $pc -ArgumentList (@('capture', '-w', '-d', "`"$pc`"",
        '-c', "`"$pc\captures\$Name`"", "`"$pc\sa2.exe`"") + $arguments)
} finally { $env:SA2_AUTO_INPUT = $null }
$run
