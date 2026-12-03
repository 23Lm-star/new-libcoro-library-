# pipeline/build.ps1 -- clean-candidate structured build gate.
# v1.13: RunId format gate + git-unavailable interception + human-readable BLOCKED reasons.
param([string]$Config = "Debug", [string]$RunId = $env:DEVOS_RUN_ID)

$ErrorActionPreference = "Stop"
function Write-ExclusiveText([string]$Path, [string]$Content) {
    if (Test-Path -LiteralPath $Path) { throw "evidence file already exists: $Path" }
    $tmp = "$Path.$PID.tmp"
    [IO.File]::WriteAllText($tmp, $Content, (New-Object Text.UTF8Encoding($false)))
    try { [IO.File]::Move($tmp, $Path) } catch { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue; throw }
}
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
$hash = (git rev-parse HEAD).Trim()
# v1.13: git-unavailable interception -- a short/empty hash used to flow into evidence
# filenames (measured: "build--<runid>.log" double dash) and mismatched identities later.
if ($hash -notmatch '^[0-9a-f]{40}$') {
    Write-Output "build RED: git is unavailable or not a repo (hash='$hash'). Fix git access first; do not run the gates."
    exit 1
}
# v1.13: RunId format gate -- agents invent formats (measured: "20261010-output-cleanup"),
# which breaks cross-script evidence matching. Canonical: run-YYYYMMDD-NN.
if ($RunId -notmatch '^run-\d{8}-\d{2,}$') {
    Write-Output "build RED: RunId '$RunId' does not match run-YYYYMMDD-NN (e.g. run-20261010-01). Use the canonical format in ALL three gates."
    exit 3
}
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$evDir = Join-Path $repo "build\evidence\current"
$out = Join-Path $repo "build\bin-$Config-$hash"
$log = Join-Path $evDir "build-$hash-$RunId.log"
$resultPath = Join-Path $evDir "build-result-$hash-$RunId.json"
. (Join-Path $PSScriptRoot "Assert-Workflow.ps1")
Assert-Workflow $resultPath $log
New-Item -ItemType Directory -Force -Path $evDir | Out-Null
New-Item -ItemType Directory -Force -Path $out | Out-Null
$skillScripts = @(
    "$env:USERPROFILE\.codex\skills\development-os-v1-7\scripts",
    "$env:USERPROFILE\.claude\skills\development-os-v1-7\scripts",
    "$env:USERPROFILE\.agents\skills\development-os-v1-7\scripts"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $RunId -or -not $skillScripts) {
    Write-ExclusiveText $log "build UNTESTED: run id or skill scripts missing"
    @{ status = "UNTESTED"; candidate_run_status = "BLOCKED"; reason = "run-id-or-skill-missing" } |
        ConvertTo-Json | ForEach-Object { Write-ExclusiveText $resultPath $_ }
    exit 3
}
# One interpreter decision for all skill scripts (see Invoke-SkillPython.ps1 for why).
. (Join-Path (Split-Path $skillScripts) "templates\pipeline\Invoke-SkillPython.ps1")

$identityPath = Join-Path $evDir "worktree-build-$hash-$RunId.json"
$wg = Invoke-SkillScript -ArgList @("$skillScripts\worktree-gate.py", "--repo", $repo, "--check",
    "--identity-path", "project-docs/project-manifest.yaml", "--out", $identityPath)
if (-not $wg.Ok) {
    Write-ExclusiveText $log "build BLOCKED: candidate worktree is not clean"
    @{ status = "UNTESTED"; candidate_run_status = "BLOCKED"; reason = "candidate-not-clean" } |
        ConvertTo-Json | ForEach-Object { Write-ExclusiveText $resultPath $_ }
    # v1.13: the human cannot act on "not clean" alone -- list the files and give the
    # standard regroup options (measured: three consecutive sessions stalled on hygiene).
    Write-Output "build BLOCKED: worktree is not clean. Offending files:"
    git status --porcelain | Select-Object -First 15 | ForEach-Object { Write-Output "  $_" }
    Write-Output "human next step: group them into logical commits, or move backups/runtime data out of the repo / into .gitignore, then rerun all three gates with the SAME RunId"
    exit 3
}
$identity = Get-Content -LiteralPath $identityPath -Encoding UTF8 -Raw | ConvertFrom-Json

# Project adapter (项目构建适配): preserve the existing x64 MSBuild contract.
$buildPassed = $false
$buildAttempted = $false
$solution = Join-Path $repo "libcoro-master\libcoro.sln"
$msbuild = (Get-Command msbuild -ErrorAction SilentlyContinue).Source
if (-not $msbuild) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsRoot = & $vswhere -latest -products * -property installationPath | Select-Object -First 1
        if ($vsRoot) { $msbuild = Join-Path $vsRoot "MSBuild\Current\Bin\MSBuild.exe" }
    }
}
if ($msbuild -and (Test-Path $msbuild) -and (Test-Path $solution)) {
    $buildAttempted = $true
    & $msbuild $solution /m:1 "/p:Configuration=$Config" /p:Platform=x64 "/p:OutDir=$out\" "/p:ForceImportAfterCppTargets=$PSScriptRoot\libcoro-build.props" "/p:DevosBuildRoot=$repo\build\obj-$Config-$hash\" *>> $log
    $buildPassed = ($LASTEXITCODE -eq 0)
} else { "UNTESTED: MSBuild or solution unavailable" | Add-Content $log }
# Post-run identity (运行后身份): generated build files must not hide source edits.
$postPath = Join-Path $evDir "worktree-build-after-$hash-$RunId.json"
$post = Invoke-SkillScript -ArgList @("$skillScripts\worktree-gate.py", "--repo", $repo, "--snapshot", "--identity-path", "project-docs/project-manifest.yaml", "--out", $postPath)
$comparison = Invoke-SkillScript -ArgList @("$skillScripts\worktree-gate.py", "--repo", $repo, "--compare", $identityPath, $postPath)
$isStable = $post.Ok -and $comparison.Ok
$status = if (-not $isStable) { "UNTESTED" } elseif ($buildPassed) { "GREEN" } elseif ($buildAttempted) { "RED" } else { "UNTESTED" }
$result = [ordered]@{
    status = $status
    candidate_commit = $hash
    run_id = $RunId
    candidate_run_status = if ($isStable) { "CANDIDATE_VALID" } else { "BLOCKED" }
    candidate_identity = $identity
    config = $Config
    artifact_root = $out
}
$result | ConvertTo-Json -Depth 12 | ForEach-Object { Write-ExclusiveText $resultPath $_ }
if (-not (Test-Path -LiteralPath $log)) { Write-ExclusiveText $log "# build run: hash=$hash run_id=$RunId config=$Config" }
"build ${status}: candidate=$hash run_id=$RunId" | Add-Content $log
$evidence = Invoke-SkillScript -ArgList @("$skillScripts\record-evidence.py", "--evidence-dir", "$evDir\manifest-build-$hash-$RunId",
    "--repo", $repo, "--label", "build", "--run-id", $RunId, $log)
if (-not $evidence.Ok) { Write-Output "build RED: evidence stamp failed"; exit 1 }
Write-Output "build ${status}: $resultPath"

if ($status -eq "RED") { exit 1 }
if ($status -eq "GREEN") { exit 0 }
exit 3
