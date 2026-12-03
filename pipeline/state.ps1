# v1.14 project state (项目状态): read-only and bounded output.
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
$hash = (git rev-parse HEAD).Trim()
$branch = (git branch --show-current)
$dirty = @(git status --porcelain)
$manifest = Get-Content (Join-Path $repo "project-docs/project-manifest.yaml") -Encoding UTF8
$gate = ($manifest | Select-String '^  status: (pending|enforced|waived)' | Select-Object -Last 1).Line
$count = @($manifest | Select-String '^    - id:').Count
Write-Output "branch: $branch"
Write-Output "HEAD: $hash"
Write-Output "workflow: v1.7 / bundle v1.14"
Write-Output "worktree: $(if ($dirty.Count) { 'DIRTY' } else { 'CLEAN' })"
Write-Output "test_gate: $($gate.Trim()) / suites: $count"
Write-Output "evidence: build/evidence/current/<gate>-result-<full-commit>-<RunId>.json"
Write-Output "run identity: same full commit + RunId for build/test/audit; no overwrite"
if ($count -eq 0) { Write-Output "next: register regression suites; pending means UNTESTED (exit 3)" }
else { Write-Output "next: inspect the latest candidate receipt; GREEN covers registered suites only" }
