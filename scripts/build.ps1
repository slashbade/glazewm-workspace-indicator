param([string]$Windhawk = 'C:\Program Files\Windhawk', [switch]$Test)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$compiler = Join-Path $Windhawk 'Compiler\bin\clang++.exe'
$engine = Get-ChildItem (Join-Path $Windhawk 'Engine') -Directory |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (!(Test-Path $compiler) -or !$engine) { throw 'Install Windhawk including its compiler first.' }
$build = Join-Path $root 'build'
New-Item -ItemType Directory -Force $build | Out-Null
$flags = @('-target', 'x86_64-w64-mingw32', '-std=c++23', '-O2', '-DUNICODE', '-D_UNICODE',
    '-DWH_MOD',
    '-include', 'windhawk_api.h', '-Wall', '-Wextra', '-Wno-unused-parameter')
$source = Join-Path $root 'glazewm-workspace-indicator.wh.cpp'
$header = Get-Content -LiteralPath $source -TotalCount 12
function Get-ModMetadataValue([string]$Key) {
    $line = $header -match "^// @$Key\s+"
    if ($line.Count -ne 1) { throw "Missing or duplicate @$Key" }
    return ($line[0] -replace "^// @$Key\s+", '').Trim()
}
$libs = (Get-ModMetadataValue 'compilerOptions') -split '\s+'
if ($Test) {
    $flags += @('-static', '-DWH_EDITING')
    & $compiler @flags '-shared' (Join-Path $root 'tests\host-exit.cpp') @libs '-o' (Join-Path $build 'host-exit-test.dll')
    if ($LASTEXITCODE -ne 0) { throw "Test DLL build failed: $LASTEXITCODE" }
    $output = Join-Path $build 'tests.exe'
    # WindowsXamlManager requires a desktop application manifest with maxversiontested.
    Copy-Item (Join-Path $root 'tests\tests.exe.manifest') $build -Force
    & $compiler @flags (Join-Path $root 'tests\tests.cpp') @libs '-o' $output
} else {
    $flags += @('-DWH_MOD_ID=L"{0}"' -f (Get-ModMetadataValue 'id'))
    $flags += @('-DWH_MOD_VERSION=L"{0}"' -f (Get-ModMetadataValue 'version'))
    $output = Join-Path $build 'glazewm-workspace-indicator.dll'
    & $compiler @flags '-shared' $source (Join-Path $engine.FullName '64\windhawk.lib') @libs '-o' $output
}
if ($LASTEXITCODE -ne 0) { throw "Compiler failed: $LASTEXITCODE" }
Write-Output "Built $output"
if ($Test) {
    $previousPath = $env:PATH
    try {
        $env:PATH = (Join-Path $engine.FullName '64') + ';' + (Join-Path $Windhawk 'Compiler\x86_64-w64-mingw32\bin') + ';' + $env:PATH
        & $output --host-exit
        if ($LASTEXITCODE -ne 0) { throw "Host exit test failed: $LASTEXITCODE" }
        Write-Output 'PASS: host exit without mod unload'
        & $output --xaml
        if ($LASTEXITCODE -ne 0) { throw "XAML layout test failed: $LASTEXITCODE" }
        & $output
        if ($LASTEXITCODE -ne 0) { throw "Tests failed: $LASTEXITCODE" }
    } finally { $env:PATH = $previousPath }
}
