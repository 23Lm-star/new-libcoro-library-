# pipeline/artifacts.ps1 -- record where the deployed binaries came from.
#
# A binary is compiled from ONE checkout. The directory a user actually runs from is
# gitignored and owned by nobody: build.ps1 stops in build/, and dist/ (or deploy/, or an
# install prefix) is written by hand. So nothing on screen says which commit the exe in front
# of you was compiled from -- and every conclusion drawn from running it is a guess.
#
# Measured, on one project: the main worktree sat on a feature branch while a fix had merged
# to master in another worktree. A rebuild in the main worktree overwrote dist/ with binaries
# that did not contain the fix, and the owner concluded three times in a row that the fix had
# not been made, or had not been merged. It had been both.
#
# This script closes that loop. Two halves:
#   artifacts.ps1 -Deploy <dir>   after a build: copy into the deploy dir AND record provenance
#   artifacts.ps1 -Verify         at session opening: is what I run still what HEAD builds?
#
# PS 5.1 traps (same as the other gate scripts):
#   $ErrorActionPreference = "Continue"; judge by exit codes only. Repo root from
#   $PSScriptRoot, NOT `git rev-parse --show-toplevel` (console-codepath mojibake on non-ASCII
#   paths).
param(
  [string]$Deploy = "",   # e.g. "dist" -- deploy target, repo-root relative
  [switch]$Verify,        # check-only mode, called by state.ps1
  [string[]]$Binary = @() # explicit binaries; default = every exe under build/bin-<Config>-<full-commit>/
)
$ErrorActionPreference = "Continue"
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

$skillScripts = @(
    "$env:USERPROFILE\.codex\skills\development-os-v1-7\scripts",
    "$env:USERPROFILE\.claude\skills\development-os-v1-7\scripts",
    "$env:USERPROFILE\.agents\skills\development-os-v1-7\scripts"
) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $skillScripts) {
    Write-Output "artifacts: development-os-v1-7 scripts not found - provenance NOT recorded"
    exit 0
}
# One interpreter decision for all skill scripts (see Invoke-SkillPython.ps1 for why).
. (Join-Path (Split-Path $skillScripts) "templates\pipeline\Invoke-SkillPython.ps1")
$tracer = Join-Path $skillScripts "artifact-trace.py"

# --- Verify mode: read-only, safe to call from state.ps1 on every session opening ---
if ($Verify) {
    $v = Invoke-SkillScript -ArgList @($tracer, "verify", "--repo", $repo)
    # Never fails a session -- it is information. STALE lines are printed so the
    # "the fix didn't work" misdiagnosis cannot come back quietly.
    if ($v.Output.Count -gt 0) { $v.Output | ForEach-Object { Write-Output "artifacts: $_" } }
    exit 0
}

if (-not $Deploy) {
    Write-Output "artifacts: nothing to do. Use -Deploy <dir> after a build, or -Verify to check."
    exit 0
}

# --- Deploy mode: copy the fresh build into the run directory, then record provenance ---
$deployDir = Join-Path $repo $Deploy
if (-not (Test-Path $deployDir)) {
    New-Item -ItemType Directory -Force -Path $deployDir | Out-Null
}

# Find the freshly built binaries. Shadow builds put them under build/build-<Target>/...
# Generic discovery: every exe under build/bin-<Config>-<full-commit>. A project with helper tools it does
# not deploy passes -Binary with the explicit list instead.
$built = @()
if ($Binary.Count -gt 0) {
    $built = $Binary
} else {
    foreach ($d in (Get-ChildItem (Join-Path $repo "build") -Directory -Filter "bin-*-$((git rev-parse HEAD).Trim())" -ErrorAction SilentlyContinue)) {
        foreach ($exe in (Get-ChildItem $d.FullName -Recurse -Filter "*.exe" -File -ErrorAction SilentlyContinue)) {
            $built += $exe.FullName
        }
    }
}
if ($built.Count -eq 0) {
    Write-Output "artifacts: no built binaries found under build/bin-<Config>-<full-commit>; run build first"
    exit 0
}

$branch = git rev-parse --abbrev-ref HEAD
$commit = (git rev-parse HEAD).Trim()
$argsList = @($tracer, "record", "--repo", $repo, "--deploy-dir", $Deploy,
              "--branch", $branch, "--commit", $commit)

$copied = @()
foreach ($src in $built) {
    $name = Split-Path -Leaf $src
    $dst = Join-Path $deployDir $name
    try {
        # A running binary cannot be overwritten on Windows -- that is a real failure mode,
        # not a hypothetical one, so it is reported rather than swallowed.
        Copy-Item $src $dst -Force
        $copied += $name
    } catch {
        Write-Output "artifacts: could not deploy $name -- is it still running?"
    }
}
if ($copied.Count -eq 0) {
    Write-Output "artifacts: nothing deployed; provenance not recorded"
    exit 0
}

# Side-by-side DLLs the deployed app needs at runtime, when they sit next to the built exe.
foreach ($name in $copied) {
    $srcExe = $built | Where-Object { (Split-Path -Leaf $_) -eq $name } | Select-Object -First 1
    $srcDir = Split-Path -Parent $srcExe
    foreach ($dll in (Get-ChildItem $srcDir -Filter "*.dll" -File -ErrorAction SilentlyContinue)) {
        try { Copy-Item $dll.FullName (Join-Path $deployDir $dll.Name) -Force } catch { }
    }
}

foreach ($name in $copied) {
    $rel = "$($Deploy.Replace('\','/'))/$name"
    $argsList += @("--binary", $rel)
}
$r = Invoke-SkillScript -ArgList $argsList
if ($r.Output.Count -gt 0) { $r.Output | ForEach-Object { Write-Output "artifacts: $_" } }
Write-Output "artifacts: deployed $($copied.Count) binary/binaries to $Deploy @ $commit"
exit 0
