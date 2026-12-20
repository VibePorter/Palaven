# ME3 (2026-12-10): the Switch build's shaders on Windows (Lazarus docs/building.md steps 4b-4e, for ME3), then
# tools/nx/build_switch.sh in WSL takes them (SHADER_CACHE_CPP, GLSL_DIR, DKSH_DIR: the paths printed at the end).
#
#   powershell -File tools\win\me3_switch_shaders.ps1 [-Jobs 8] [-SkipTools] [-NoEarlyAlpha] [-MaxFailures 16]
#
# 1. tools: SPIRV-Cross (vulkan-sdk-1.4.304.0), XenosRecomp (Renut flavour) and uam in out\deko3d_tools (once).
# 2. the shaders the PC build captured at run time (out\pc\shader_capture\*.bin) into out\shader_containers.
# 3. XenosRecomp over every container, as the PC build runs it: a dump pass, tools\renut_early_alpha.py, then the
#    compile with BANJO_HLSL_OVERRIDE, plus BANJO_DEKO3D_SPIRV_DIR for the deko3d SPIR-V (~10 min a pass).
# 4. tools\deko3d_shaders.py: GLSL and the precompiled DKSH, then tools\me2_scale34_patch.py on the shaders that read
#    the render-scale code (build_switch.sh refuses a conversion without it).
param(
    [int]$Jobs = 8,
    [switch]$SkipTools,
    [switch]$NoEarlyAlpha,
    [int]$MaxFailures = 16
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
. (Join-Path $PSScriptRoot 'env.ps1')
$ErrorActionPreference = 'Stop'
Set-Location $root
$tools = Join-Path $root 'out\deko3d_tools'
$containers = Join-Path $root 'out\shader_containers'
$xenosOut = Join-Path $root 'out\shaders_xenos'
$conversion = Join-Path $root 'out\me3-deko-shaders\conversion'
$python = (Get-Command python).Source

function Step($text) { Write-Host ("[{0:HH:mm:ss}] {1}" -f (Get-Date), $text) }

# 1. Tools
if (-not $SkipTools) {
    New-Item -ItemType Directory -Force $tools | Out-Null
    $cross = Join-Path $tools 'SPIRV-Cross-vulkan-sdk-1.4.304.0'
    if (-not (Test-Path $cross)) {
        Step 'cloning SPIRV-Cross vulkan-sdk-1.4.304.0'
        git clone -q --depth 1 --branch vulkan-sdk-1.4.304.0 https://github.com/KhronosGroup/SPIRV-Cross.git $cross
        if ($LASTEXITCODE) { throw 'SPIRV-Cross clone failed' }
    }
    Set-Content (Join-Path $tools 'spirv-cross-revision.txt') 'vulkan-sdk-1.4.304.0'
    Step 'building SPIRV-Cross and XenosRecomp'
    & powershell -NoProfile -File (Join-Path $PSScriptRoot 'build_deko_shader_tools.ps1') -Jobs $Jobs
    if ($LASTEXITCODE) { throw 'build_deko_shader_tools.ps1 failed' }
    Step 'building uam'
    & powershell -NoProfile -File (Join-Path $PSScriptRoot 'build_uam.ps1')
    if ($LASTEXITCODE) { throw 'build_uam.ps1 failed' }
}
$recomp = Join-Path $tools 'xenos-build\XenosRecomp\XenosRecomp.exe'
if (-not (Test-Path $recomp)) { $recomp = Get-ChildItem -Recurse -Filter XenosRecomp.exe (Join-Path $tools 'xenos-build') | Select-Object -First 1 -ExpandProperty FullName }
if (-not $recomp) { throw 'XenosRecomp.exe not built (run without -SkipTools)' }

# 2. Run-time shaders the PC build captured
$captured = Join-Path $root 'out\pc\shader_capture'
if (Test-Path $captured) {
    $n = 0
    foreach ($f in Get-ChildItem $captured -Filter *.bin) {
        $dest = Join-Path $containers $f.Name
        if (-not (Test-Path $dest)) { Copy-Item $f.FullName $dest; $n++ }
    }
    Step "captured shaders added: $n"
}

# 3. XenosRecomp
$common = Join-Path $root 'app\thirdparty\reblue-XenosRecomp\XenosRecomp\shader_common.h'
$spirvDir = Join-Path $xenosOut 'spirv'
$hlslDir = Join-Path $xenosOut 'hlsl'
Remove-Item -Recurse -Force $spirvDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $spirvDir, $hlslDir | Out-Null
$env:XENOS_RECOMP_MAX_FAILURES = "$MaxFailures"
Remove-Item Env:BANJO_HLSL_OVERRIDE -ErrorAction SilentlyContinue
if (-not $NoEarlyAlpha) {
    $alphaDir = Join-Path $xenosOut 'early_alpha_hlsl'
    Remove-Item -Recurse -Force $alphaDir -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $alphaDir | Out-Null
    Step 'XenosRecomp pass 1 (HLSL dump for the early alpha pass)'
    $env:BANJO_HLSL_DUMP_ONLY = '1'
    & $recomp $containers (Join-Path $xenosOut 'early_alpha_pass1.cpp') $common $alphaDir
    if ($LASTEXITCODE) { throw "XenosRecomp pass 1 failed ($LASTEXITCODE)" }
    Remove-Item Env:BANJO_HLSL_DUMP_ONLY
    & $python (Join-Path $root 'tools\renut_early_alpha.py') $alphaDir
    if ($LASTEXITCODE) { throw 'renut_early_alpha.py failed' }
    $env:BANJO_HLSL_OVERRIDE = $alphaDir
}
Step 'XenosRecomp (shader table + deko3d SPIR-V)'
$env:BANJO_DEKO3D_SPIRV_DIR = $spirvDir
& $recomp $containers (Join-Path $xenosOut 'shader_cache.cpp') $common $hlslDir
$rc = $LASTEXITCODE
Remove-Item Env:BANJO_DEKO3D_SPIRV_DIR, Env:BANJO_HLSL_OVERRIDE -ErrorAction SilentlyContinue
if ($rc) { throw "XenosRecomp failed ($rc)" }

# 4. GLSL + DKSH, then the render-scale patch
Step 'deko3d_shaders.py (GLSL + DKSH)'
& $python (Join-Path $root 'tools\deko3d_shaders.py') --spirv $spirvDir --out $conversion --jobs $Jobs
if ($LASTEXITCODE) { throw 'deko3d_shaders.py failed' }
$list = Join-Path $root 'out\scale34_list.txt'
Select-String -List -SimpleMatch '>> 26u) & 7u' (Join-Path $conversion 'glsl\*.glsl') | ForEach-Object Path | Set-Content $list
& $python (Join-Path $root 'tools\me2_scale34_patch.py') $list
if ($LASTEXITCODE) { throw 'me2_scale34_patch.py failed' }

function Wsl($p) { '/mnt/' + $p.Substring(0, 1).ToLower() + ($p.Substring(2) -replace '\\', '/') }
Step 'done. In WSL (Ubuntu-24.04):'
Write-Host ("  export SHADER_CACHE_CPP={0}" -f (Wsl (Join-Path $xenosOut 'shader_cache.cpp')))
Write-Host ("  export GLSL_DIR={0}" -f (Wsl (Join-Path $conversion 'glsl')))
Write-Host ("  export DKSH_DIR={0}" -f (Wsl (Join-Path $conversion 'dksh')))
Write-Host  "  bash /mnt/c/ME3_Recomp/me3-nx/tools/nx/build_switch.sh"
