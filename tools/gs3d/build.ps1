param([string]$Out, [switch]$Perf, [switch]$NoPgo,
      [string]$Opt = '-O2 -DNDEBUG -fno-unroll-loops -fno-peel-loops -fno-tracer -fno-ipa-cp-clone')
# mGBA 3D for the 3DS: configures and builds build-3ds/3ds/mgba.3dsx (devkitPro's
# devkitARM, libctru and citro3d installed; run from PowerShell, since cmake from
# MSYS / Git Bash drops the PGO path). -Perf: the measurement build (logs,
# hashes, A/B gates). -NoPgo: without the profile in pgo/ (slower; for A/B of
# code changes before a new profile). -Out: also copy the 3dsx there.
$Repo = Resolve-Path (Join-Path $PSScriptRoot '..\..')
$Build = Join-Path $Repo 'build-3ds'
New-Item -ItemType Directory -Force $Build | Out-Null
Set-Location $Build
Remove-Item .\3ds\CMakeFiles -Recurse -Force -ErrorAction SilentlyContinue
$perfFlag = if ($Perf) { 'ON' } else { 'OFF' }
$pgoArgs = @('-DBUILD_PGO=OFF')
if (-not $NoPgo) {
	$pgo = (Join-Path $Repo 'pgo') -replace '\\', '/'
	$pgoArgs = @('-DBUILD_PGO=ON', '-DPGO_STAGE_2=ON', "-DPGO_DIR=$pgo")
}
# Relative paths: devkitPro's cmake is an MSYS program and misreads C:\ ones.
$src = if (Test-Path .\CMakeCache.txt) { '.' } else { '..' }
cmake $src -DCMAKE_TOOLCHAIN_FILE=../src/platform/3ds/CMakeToolchain.txt @pgoArgs -DGS_DIAGNOSTICS=OFF `
	"-DGS_PERF_LOG=$perfFlag" -DGS_HOST_TIME=OFF -DGS_CODEPROF=OFF "-DCMAKE_C_FLAGS_RELEASE=$Opt" -DGS_HOT_LAYOUT=ON `
	-DCMAKE_BUILD_TYPE=Release *> cmake_last.log
if ($LASTEXITCODE -ne 0) { 'CMAKE FAILED (see build-3ds/cmake_last.log)'; exit 1 }
$before = (Get-Item .\3ds\mgba.3dsx -ErrorAction SilentlyContinue).LastWriteTime
make -j4 2>&1 | Out-File build_last.log -Encoding utf8 -Width 4000
$f = Get-Item .\3ds\mgba.3dsx -ErrorAction SilentlyContinue
if (-not $f -or $f.LastWriteTime -eq $before) { 'BUILD FAILED (see build-3ds/build_last.log)'; exit 1 }
if ($Out) { Copy-Item $f.FullName $Out -Force; $f = Get-Item $Out }
"{0} {1} {2}" -f $f.FullName, $f.Length, (Get-FileHash $f.FullName -Algorithm MD5).Hash
