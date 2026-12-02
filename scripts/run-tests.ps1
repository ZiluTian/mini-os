# run-tests.ps1 - build and run the mini-os test suite.
#
#   .\run-tests.ps1                 Release, all tests
#   .\run-tests.ps1 -Config Debug   Debug build (debug heap + /RTCs)
#   .\run-tests.ps1 -Filter httpd   run only tests whose name contains 'httpd'
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [string]$Filter = ''
)

$repo = Split-Path -Parent $PSScriptRoot
Push-Location $repo
try {
    cmake -B build -G "Visual Studio 17 2022" -A x64
    cmake --build build --config $Config -- /m /v:m
    if ($LASTEXITCODE -ne 0) { exit 1 }

    $exe = "build\$Config\mini-os-tests.exe"
    if ($Filter) { & $exe $Filter } else { & $exe }
    exit $LASTEXITCODE
} finally {
    Pop-Location
}
