# demo.ps1 - boot mini-os and run a scripted shell session.
#
#   .\demo.ps1                    Release build (builds first if needed)
#   .\demo.ps1 -Config Debug      Debug build
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release'
)

$repo = Split-Path -Parent $PSScriptRoot
Push-Location $repo
try {
    if (-not (Test-Path "build\$Config\mini-os.exe")) {
        cmake -B build -G "Visual Studio 17 2022" -A x64
        cmake --build build --config $Config -- /m /v:m
        if ($LASTEXITCODE -ne 0) { Write-Error "build failed"; exit 1 }
    }
    New-Item -ItemType Directory -Force -Path disk | Out-Null
    & "build\$Config\mini-os.exe" --disk disk\demo.img --script "scripts\demo-script.txt" --ticks 20000
} finally {
    Pop-Location
}
