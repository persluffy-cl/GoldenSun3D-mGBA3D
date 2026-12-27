param([string]$Out, [switch]$Perf, [switch]$NoPgo, [switch]$HostTime,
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
# The same devkitPro paths whoever starts it: from Git Bash DEVKITARM is
# C:/devkitPro/devkitARM, which this MSYS cmake reads as relative ("C"
# compiler); the changed compiler path also makes cmake wipe the cache.
if ($env:DEVKITPRO -match '^[A-Za-z]:' -or $env:DEVKITARM -match '^[A-Za-z]:') {
	$env:DEVKITPRO = '/opt/devkitpro'
	$env:DEVKITARM = '/opt/devkitpro/devkitARM'
}
# devkitPro's tools by full path: a fresh cache otherwise leaves 3dsxtool,
# picasso and tex3ds NOTFOUND (the 3dsx then never gets made).
# cmake (MSYS) wants a POSIX path, Test-Path a Windows one; DEVKITPRO may be
# either (/opt/devkitpro or C:/devkitPro).
$dkWin = if ($env:DEVKITPRO -and $env:DEVKITPRO -notlike '/*') { $env:DEVKITPRO } else { 'C:\devkitPro' }
$dkPosix = if ($env:DEVKITPRO -like '/*') { $env:DEVKITPRO } else { '/' + $dkWin.Substring(0, 1).ToLower() + ($dkWin.Substring(2) -replace '\\', '/') }
$toolArgs = @()
foreach ($t in '3dslink', '3dsxtool', 'bannertool', 'makerom', 'picasso', 'raw2c', 'tex3ds') {
	if (Test-Path (Join-Path $dkWin "tools\bin\$t.exe")) { $toolArgs += "-D$($t.ToUpper())=$dkPosix/tools/bin/$t.exe" }
	elseif (Test-Path (Join-Path $dkWin "msys2\usr\local\bin\$t.exe")) { $toolArgs += "-D$($t.ToUpper())=/usr/local/bin/$t.exe" }
}
$perfFlag = if ($Perf) { 'ON' } else { 'OFF' }
$pgoArgs = @('-DBUILD_PGO=OFF')
if (-not $NoPgo) {
	$pgo = (Join-Path $Repo 'pgo') -replace '\\', '/'
	$pgoArgs = @('-DBUILD_PGO=ON', '-DPGO_STAGE_2=ON', "-DPGO_DIR=$pgo")
}
# Relative paths: devkitPro's cmake is an MSYS program and misreads C:\ ones.
$src = if (Test-Path .\CMakeCache.txt) { '.' } else { '..' }
cmake $src "-DCMAKE_TOOLCHAIN_FILE=../src/platform/3ds/CMakeToolchain.txt" @pgoArgs @toolArgs -DM_CORE_GB=OFF -DENABLE_SCRIPTING=OFF -DGS_DIAGNOSTICS=OFF `
	"-DGS_PERF_LOG=$perfFlag" "-DGS_HOST_TIME=$(if ($HostTime) { 'ON' } else { 'OFF' })" -DGS_CODEPROF=OFF "-DCMAKE_C_FLAGS_RELEASE=$Opt" -DGS_HOT_LAYOUT=ON `
	-DCMAKE_BUILD_TYPE=Release *> cmake_last.log
if ($LASTEXITCODE -ne 0) { 'CMAKE FAILED (see build-3ds/cmake_last.log)'; exit 1 }
$before = (Get-Item .\3ds\mgba.3dsx -ErrorAction SilentlyContinue).LastWriteTime
make -j12 2>&1 | Out-File build_last.log -Encoding utf8 -Width 4000
$f = Get-Item .\3ds\mgba.3dsx -ErrorAction SilentlyContinue
if (-not $f -or $f.LastWriteTime -eq $before) { 'BUILD FAILED (see build-3ds/build_last.log)'; exit 1 }
# A changed function silently loses its PGO profile (ARMRunLoop did, from
# 2026-11-28 to 2026-12-27): say so for the hot ones, so pgo/ gets renewed.
if (-not $NoPgo) {
	$hot = 'ARMRunLoop', 'mTimingTick', 'GBAIOWrite', 'GBATimerUpdate', 'GBATimerUpdate0', 'GBAAudioSample', 'GBAMemoryServiceDMA',
	       'GBAVideoSoftwareRendererDrawScanline', 'gsTryGenGs2', 'gsTryGenGs2En', 'gsTryGs2OutJump', 'gsTryActorJump'
	$lost = Select-String -Path build_last.log -Pattern "(?:counters in profile data for|profile for) function '([^']+)' (?:does not match|not found)" |
		ForEach-Object { $_.Matches[0].Groups[1].Value } | Where-Object { $hot -contains $_ } | Sort-Object -Unique
	if ($lost) { "WARNING: no PGO profile for hot functions: $($lost -join ', ')$(if ($Perf) { ' (-Perf changes some of them)' }): renew pgo/" }
}
if ($Out) { Copy-Item $f.FullName $Out -Force; $f = Get-Item $Out }
"{0} {1} {2}" -f $f.FullName, $f.Length, (Get-FileHash $f.FullName -Algorithm MD5).Hash
