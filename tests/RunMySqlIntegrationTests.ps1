param(
    [ValidateSet('x64-debug', 'x64-release')]
    [string[]] $Presets = @('x64-debug', 'x64-release'),
    [string] $CTestPath = 'ctest'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$reportDirectory = Join-Path $projectRoot 'out/gl004-repository-validation'
New-Item -ItemType Directory -Path $reportDirectory -Force | Out-Null

# Only the current process environment changes. Never persist or print credentials.
# Refresh user variables for an already-running Windows terminal/IDE when needed.
foreach ($name in @('GL_TEST_DB_HOST', 'GL_TEST_DB_USER', 'GL_TEST_DB_PASSWORD', 'GL_TEST_DB_SCHEMA')) {
    $value = [Environment]::GetEnvironmentVariable($name, 'Process')
    if ($null -eq $value -and $env:OS -eq 'Windows_NT') {
        $value = [Environment]::GetEnvironmentVariable($name, 'User')
    }
    if ($null -eq $value) { throw "Missing $name. Database tests have not run; configure the environment first." }
    [Environment]::SetEnvironmentVariable($name, $value, 'Process')
}
if ($env:GL_TEST_DB_SCHEMA -cnotmatch '^gl004_test_[a-z0-9_]{0,21}$') {
    throw 'GL_TEST_DB_SCHEMA must be a gl004_test_ prefix of at most 32 lowercase ASCII characters.'
}

$runner = (Get-Command $CTestPath -ErrorAction Stop).Source
foreach ($preset in $Presets) {
    $buildDirectory = Join-Path $projectRoot "out/build/$preset"
    $log = Join-Path $reportDirectory "$preset-integration-ctest.log"
    $xml = Join-Path $reportDirectory "$preset-integration-ctest.xml"
    & $runner --test-dir $buildDirectory -L integration --verbose --output-on-failure --no-tests=error --output-junit $xml 2>&1 |
        Tee-Object -FilePath $log
    $result = $LASTEXITCODE
    if ($result -ne 0) { throw "$preset integration CTest failed with exit code $result; see $log" }
    # CTest also returns zero when a test is skipped; never report that as acceptance.
    $text = Get-Content -LiteralPath $log -Raw
    if ($text -match '\[SKIP\]|\*\*\*Skipped|Not Run' -or
        $text -notmatch 'SUMMARY total=\d+ passed=\d+ failed=0') {
        throw "$preset did not complete real database cases; see $log"
    }
}
