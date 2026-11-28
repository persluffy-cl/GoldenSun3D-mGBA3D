# Patches the backslash path separators that this Windows-hosted devkitARM
# GCC bakes into every gcov profile filename (-fprofile-generate=DIR) back
# to forward slashes, which the 3DS/Azahar sdmc virtual filesystem actually
# accepts. Without this, __gcov_dump() silently writes nothing -- confirmed
# via direct fopen() tests: a path with even a single literal backslash
# fails, while the same path with "/" succeeds. GCC's own path-joining
# logic always inserts the host OS's native separator (backslash on
# Windows) between the compiled-in prefix and the (otherwise correctly
# "#"-flattened) relative filename, and this is not controllable via any
# combination of -fprofile-generate/-fprofile-prefix-path flag value, since
# the insertion happens unconditionally regardless of the prefix's own
# trailing character.
#
# Usage: run after building a BUILD_PGO=ON (stage 1) .elf, before running
# 3dsxtool, so the regenerated .3dsx carries the patched strings.
#   powershell -File scripts\patch-pgo-separators.ps1 -ElfPath build-3ds\3ds\mgba.elf
#
# Then regenerate the .3dsx:
#   & "C:\devkitPro\tools\bin\3dsxtool.exe" build-3ds\3ds\mgba.elf build-3ds\3ds\mgba.3dsx

param(
    [Parameter(Mandatory=$true)]
    [string]$ElfPath
)

$bytes = [System.IO.File]::ReadAllBytes($ElfPath)
$pattern = [System.Text.Encoding]::ASCII.GetBytes("sdmc:/3ds/mgba/pgo")
$count = 0
for ($i = 0; $i -le $bytes.Length - $pattern.Length; $i++) {
    $match = $true
    for ($j = 0; $j -lt $pattern.Length; $j++) {
        if ($bytes[$i + $j] -ne $pattern[$j]) { $match = $false; break }
    }
    if ($match) {
        $count++
        $p = $i + $pattern.Length
        while ($p -lt $bytes.Length -and $bytes[$p] -ne 0) {
            if ($bytes[$p] -eq 0x5C) { $bytes[$p] = 0x2F }
            $p++
        }
    }
}
Write-Host "Patched $count gcov path occurrences in $ElfPath"
[System.IO.File]::WriteAllBytes($ElfPath, $bytes)
