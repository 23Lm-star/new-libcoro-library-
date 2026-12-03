# Assert-Workflow (工作流前检): fail before changing any immutable run evidence.
function Assert-Workflow([string]$ResultPath, [string]$LogPath) {
    foreach ($path in @($ResultPath, $LogPath)) {
        if (Test-Path -LiteralPath $path) { throw "Immutable evidence exists: $path" }
    }
    $manifestPath = Join-Path $repo "project-docs/project-manifest.yaml"
    $lines = Get-Content $manifestPath -Encoding UTF8
    $revision = ($lines | Select-String '^workflow_bundle_revision: v1.14').Count
    $expected = (($lines | Select-String '^workflow_skill_sha256:').Line -split '"')[1]
    $entry = Join-Path $env:USERPROFILE ".codex/skills/development-os-v1-7/SKILL.md"
    if (-not $revision -or (Get-FileHash $entry -Algorithm SHA256).Hash.ToLowerInvariant() -ne $expected) {
        throw "Workflow v1.14 skill identity differs from the project pin"
    }
}
