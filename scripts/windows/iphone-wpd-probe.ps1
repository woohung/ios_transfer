param(
    [ValidatePattern('^[A-Za-z0-9_]+$')]
    [string]$Folder = '202601_a',
    [ValidateRange(5, 600)]
    [int]$TimeoutSeconds = 60
)

$ErrorActionPreference = 'Stop'
$compiler = Get-Command cl.exe -ErrorAction SilentlyContinue
if (-not $compiler) {
    throw 'Run this script from an x64 Developer PowerShell with Visual Studio Build Tools and the Windows SDK.'
}

$work = Join-Path ([IO.Path]::GetTempPath()) ('iphone-wpd-probe-' + [guid]::NewGuid())
$null = New-Item -ItemType Directory -Path $work
$exe = Join-Path $work 'iphone-wpd-probe.exe'
$source = Join-Path $PSScriptRoot 'iphone-wpd-probe.cpp'

Push-Location $work
try {
    & $compiler.Source /nologo /std:c++17 /EHsc /W4 $source /Fe:iphone-wpd-probe.exe /link windowsapp.lib PortableDeviceGUIDs.lib ole32.lib
    if ($LASTEXITCODE -ne 0) { throw "Probe build failed (exit $LASTEXITCODE)." }
} finally {
    Pop-Location
}

foreach ($backend in @('winrt', 'wpd')) {
    Write-Host "`n=== $backend / $Folder ==="
    $out = Join-Path $work "$backend.txt"
    $err = Join-Path $work "$backend-errors.txt"
    $process = Start-Process -FilePath $exe -ArgumentList @($backend, $Folder) -NoNewWindow -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err
    try {
        if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
            try { $process.Kill() } catch [InvalidOperationException] { }
            $process.WaitForExit()
            Write-Host "TIMEOUT after $TimeoutSeconds seconds. The last START below shows the stage."
        } else {
            Write-Host "Exit: $($process.ExitCode)"
        }
        Get-Content -LiteralPath $out, $err
    } finally {
        $process.Dispose()
    }
}
Write-Host "`nLogs: $work"
