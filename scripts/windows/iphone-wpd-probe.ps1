param(
    [ValidatePattern('^[A-Za-z0-9_]+$')]
    [string]$Folder = '202601_a',
    [ValidateRange(5, 600)]
    [int]$TimeoutSeconds = 60
)

$ErrorActionPreference = 'Stop'
$work = Join-Path ([IO.Path]::GetTempPath()) ('iphone-wpd-probe-' + [guid]::NewGuid())
$null = New-Item -ItemType Directory -Path $work
$exe = Join-Path $PSScriptRoot 'iphone-wpd-probe.exe'

if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    $compiler = Get-Command cl.exe -ErrorAction SilentlyContinue
    if (-not $compiler) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
        $install = if (Test-Path -LiteralPath $vswhere) {
            & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        }
        if ($install) {
            $devShell = Join-Path $install 'Common7\Tools\Launch-VsDevShell.ps1'
            if (Test-Path -LiteralPath $devShell) {
                & $devShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
                $compiler = Get-Command cl.exe -ErrorAction SilentlyContinue
            }
        }
        if (-not $compiler) {
            throw 'MSVC compiler (cl.exe) is unavailable. In Visual Studio Installer, install Desktop development with C++ and a Windows SDK. Then retry this command, or use the x64 Native Tools Command Prompt.'
        }
    }

    $exe = Join-Path $work 'iphone-wpd-probe.exe'
    $source = Join-Path $PSScriptRoot 'iphone-wpd-probe.cpp'

    Push-Location $work
    try {
        & $compiler.Source /nologo /std:c++17 /EHsc /W4 $source /Fe:iphone-wpd-probe.exe /link windowsapp.lib PortableDeviceGUIDs.lib ole32.lib cfgmgr32.lib bcrypt.lib propsys.lib
        if ($LASTEXITCODE -ne 0) { throw "Probe build failed (exit $LASTEXITCODE)." }
    } finally {
        Pop-Location
    }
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
