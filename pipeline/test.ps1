# v1.14 test adapter (测试适配): no registered suite means UNTESTED, never GREEN.
param([string]$Config = "Debug", [string]$RunId = $env:DEVOS_RUN_ID)
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
$hash = (git rev-parse HEAD).Trim()
if ($hash -notmatch '^[0-9a-f]{40}$') { Write-Output "test RED: invalid candidate"; exit 1 }
if ($RunId -notmatch '^run-\d{8}-\d{2,}$') { Write-Output "test UNTESTED: invalid RunId"; exit 3 }
$skillScripts = Join-Path $env:USERPROFILE ".codex\skills\development-os-v1-7\scripts"
. (Join-Path $PSScriptRoot "Invoke-SkillPython.ps1")
$evDir = Join-Path $repo "build\evidence\current"
New-Item -ItemType Directory -Force -Path $evDir | Out-Null
$resultPath = Join-Path $evDir "test-result-$hash-$RunId.json"
$log = Join-Path $evDir "test-$hash-$RunId.log"
. (Join-Path $PSScriptRoot "Assert-Workflow.ps1")
Assert-Workflow $resultPath $log
if ((Test-Path $resultPath) -or (Test-Path $log)) { Write-Output "test RED: immutable evidence already exists"; exit 1 }
$enginePath = Join-Path $evDir "test-engine-$hash-$RunId.json" # enginePath（原始解释器结果）
Assert-Workflow $enginePath $log
$result = Invoke-SkillScript -ArgList @("$skillScripts\test-gate.py", "--repo", $repo, "--json-out", $enginePath, "--log", $log, "--run-id", $RunId)
if (-not (Test-Path $enginePath)) { Write-Output "test RED: result missing"; exit 1 }
$payload = Get-Content $enginePath -Encoding UTF8 | Out-String | ConvertFrom-Json
# Reject false GREEN (拒绝假通过): every registered suite must execute and reconcile counts.
if ($payload.status -eq "GREEN") {
    $suites = @($payload.suites) # suites（逐套件结果）
    $invalidSuites = @($suites | Where-Object { $_.result -ne "PASS" -or $null -eq $_.observed -or $_.observed -ne $_.declared }) # invalidSuites（不完整套件）
    if ($suites.Count -eq 0 -or $invalidSuites.Count -gt 0) { $payload.status = "RED" }
}
$json = $payload | ConvertTo-Json -Depth 20 # json（正式结果文本）
$stream = [IO.File]::Open($resultPath, [IO.FileMode]::CreateNew) # stream（禁止覆盖的输出流）
try { $bytes = [Text.Encoding]::UTF8.GetBytes($json); $stream.Write($bytes, 0, $bytes.Length) } finally { $stream.Dispose() }
$stamp = Invoke-SkillScript -ArgList @("$skillScripts\record-evidence.py", "--evidence-dir", "$evDir\manifest-test-$hash-$RunId", "--repo", $repo, "--label", "test", "--run-id", $RunId, $resultPath)
if (-not $stamp.Ok) { Write-Output "test RED: evidence stamping failed"; exit 1 }
Write-Output "test $($payload.status): candidate=$hash run_id=$RunId -> $resultPath"
if ($payload.status -eq "GREEN" -and $result.Ok) { exit 0 }
if ($payload.status -eq "UNTESTED") { exit 3 }
exit 1
