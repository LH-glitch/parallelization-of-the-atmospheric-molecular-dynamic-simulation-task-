# ============================================================================
# runtime_write_audit.ps1 -- static source audit for RuntimeAIManager
# (Prompt 3, Section 16; extended by the RuntimeAIManager gap-closure task to
# derive its parameter list automatically instead of a hand-maintained list --
# a hardcoded list is exactly what let params.phase14_load_ratio_threshold's
# two direct writes go undetected in the original audit).
#
# Authoritative source of truth: Simulation::runtime_ai_manager_bind()
# (simulation.cpp) is the ONE place that declares which params.* fields are
# runtime-controlled -- every bind_phase_flag()/bind_int()/bind_dbl()/
# bind_bool() call there names a field. This script PARSES that function
# (not a copy of it) to build its target list, so adding a new ParamId +
# bind_*() call automatically extends what the audit checks, with no
# parallel list to keep in sync.
#
# Finds every assignment (not comparison) to a runtime-controlled target and
# classifies each hit into one of:
#
#   1. declaration        -- a type-prefixed member/local declaration line,
#                            not a runtime write (e.g. "uint32_t x = 0;").
#   2. cli_startup_init   -- ConsoleApplication1.cpp transferring a parsed CLI
#                            flag into Params ONCE, before Simulation is
#                            constructed.
#   3. config_load        -- Params' own default member initializers
#                            (params.h) or file-based config loading.
#   4. test_setup         -- test-only fixtures (e.g. --test-decision-gate,
#                            --test-runtime-ai-manager harnesses).
#   5. rai_manager_apply  -- RuntimeAIManager::apply_decision_plan(),
#                            ParamAccessor::write(), and the bind_*() calls
#                            themselves in runtime_ai_manager_bind() (binding
#                            a pointer is not a write) -- the ONE legitimate
#                            live-runtime writer.
#   6. shadow_resync      -- p37_current_combo_ mirrored FROM the (already
#                            RuntimeAIManager-authoritative) params.enable_phaseNN
#                            flags. Read-only with respect to params.enable_phaseNN
#                            itself; this is the pre-existing Task-1 MPI-deadlock
#                            fix ("resync the shadow copy from the actual flags
#                            before it's read or broadcast") and must not be
#                            removed -- see simulation.cpp lines ~8066/8173.
#   7. ILLEGAL            -- anything else: a direct runtime write outside the
#                            manager. Must always be empty after this refactor.
#
# Usage:  powershell -File runtime_write_audit.ps1
# Exit code: 0 if illegal_runtime_flag_writes == 0 AND
#            illegal_runtime_parameter_writes == 0; 1 otherwise.
# ============================================================================

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot

$simCppPath = Join-Path $root "simulation.cpp"
$bindSource = Get-Content -LiteralPath $simCppPath -Raw

# Isolate just the runtime_ai_manager_bind() function body so parsing can't
# accidentally pick up an unrelated bind_int/bind_dbl-named identifier
# elsewhere in the file.
$bindMatch = [regex]::Match($bindSource, 'void Simulation::runtime_ai_manager_bind\(\)\s*\{(.*?)\n\}', 'Singleline')
if (-not $bindMatch.Success) {
    throw "Could not locate Simulation::runtime_ai_manager_bind() in simulation.cpp -- audit cannot derive its parameter list."
}
$bindBody = $bindMatch.Groups[1].Value

# Phase-enable flags: bind_phase_flag(<bit>, &params.enable_phaseNN)
$phaseFlags = [regex]::Matches($bindBody, 'bind_phase_flag\(\s*\d+\s*,\s*&params\.(\w+)\s*\)') |
    ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique

# Controlled tunables: bind_int/bind_dbl/bind_bool(ParamId::X, &params.fieldname, ...)
$controlledParams = [regex]::Matches($bindBody, 'bind_(?:int|dbl|bool)\(\s*ParamId::\w+\s*,\s*&params\.(\w+)') |
    ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique

$comboVar = "p37_current_combo_"

if ($phaseFlags.Count -eq 0 -or $controlledParams.Count -eq 0) {
    throw "Derived phase-flag or controlled-parameter list is empty -- runtime_ai_manager_bind() parsing regex is stale relative to simulation.cpp."
}

# Files to scan: everything the manager's writers/callers live in, plus main().
$files = @("simulation.cpp","simulation.h","ConsoleApplication1.cpp","runtime_ai_manager.h") |
    ForEach-Object { Join-Path $root $_ } | Where-Object { Test-Path $_ }

# Content-based (not line-number-based) signature for the shadow_resync
# category: both legitimate sites assign p37_current_combo_ from a FRESH
# re-derivation (either the literal 0, immediately followed by |= lines
# rebuilding it bit-by-bit from params.enable_phaseN, or a freshly-built local
# like "init37" computed the same way) -- never from a Recommendation/
# DecisionPlan-derived value (e.g. "plan.final_combo_mask" or "best37_mask").
# A hardcoded line-number allowlist was tried first and broke twice in one
# session as unrelated edits shifted line numbers -- it failed SAFE (fell
# through to ILLEGAL, forcing a re-check) but needed manual upkeep. This
# regex-on-content approach does not need updating when the surrounding code
# moves, only if the RESYNC PATTERN ITSELF changes.
$shadowResyncPattern = '^\s*' + [regex]::Escape($comboVar) + '\s*=\s*(0|init37)\s*;\s*$'

function Get-Category($file, $lineNum, $lineText) {
    $base = [System.IO.Path]::GetFileName($file)

    if ($base -eq "runtime_ai_manager.h") {
        return "rai_manager_apply"
    }
    if ($base -eq "simulation.cpp") {
        # The bind_*() calls in runtime_ai_manager_bind() itself bind a
        # pointer -- they do not write through it -- so they must not be
        # flagged even though the parameter name legitimately appears there.
        if ($lineText -match '^\s*(runtime_ai_manager_\.bind_phase_flag|bind_int|bind_dbl|bind_bool)\(') {
            return "rai_manager_apply"
        }
        if ($lineText -match $shadowResyncPattern) {
            return "shadow_resync"
        }
        return "ILLEGAL"
    }
    if ($base -eq "ConsoleApplication1.cpp") {
        # CLI parsing assigns params.enable_phaseNN from a same-named local
        # bool ONCE, before `Simulation sim(` is constructed further down.
        if ($lineText -match "params\.\w+\s*=\s*\w+;\s*$") {
            return "cli_startup_init"
        }
        # rai_tests namespace (--test-runtime-ai-manager) binds its own
        # FakeRuntimeState, never touching a real params.* field, so it never
        # matches $qualifiedPattern in the first place; nothing to allowlist
        # here for it specifically.
        return "ILLEGAL"
    }
    return "ILLEGAL"
}

# The derived phase flags + controlled params are Params struct members and
# are only ever runtime-relevant when written through a `params.` (or
# `this->params.`) qualifier -- a bare identifier with the same name (e.g. a
# local CLI-parsing bool "enable_phase23" before it's copied into
# params.enable_phase23) is a different variable, not the runtime-controlled
# field, and must not be flagged. p37_current_combo_ has no such qualifier
# (it's a Simulation member referenced bare throughout simulation.cpp) so it
# is matched unqualified.
$qualifiedTargets = @($phaseFlags) + @($controlledParams) | Select-Object -Unique
$qualifiedPattern = '(?<![=!<>])\bparams(\.|->)(' + ($qualifiedTargets -join '|') + ')\b\s*(=[^=]|[-+*/]=)'
$comboPattern     = '(?<![=!<>])\b' + [regex]::Escape($comboVar) + '\b\s*(=[^=]|[-+*/]=)'
$declPattern      = '^\s*(static\s+)?(constexpr\s+)?(const\s+)?(bool|int|double|uint32_t|uint64_t|int64_t|long long|std::string|std::vector<[^>]*>)\s+\**\w+\s*='

$results = New-Object System.Collections.Generic.List[object]

foreach ($f in $files) {
    $lines = Get-Content -LiteralPath $f
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        $trimmed = $line.TrimStart()
        if ($trimmed.StartsWith("//") -or $trimmed.StartsWith("*")) { continue }

        $isMatch = ($line -match $qualifiedPattern) -or ($line -match $comboPattern)
        if (-not $isMatch) { continue }

        $lineNum = $i + 1
        if ($line -match $declPattern) {
            $category = "declaration"
        } else {
            $category = Get-Category -file $f -lineNum $lineNum -lineText $line
        }
        $results.Add([pscustomobject]@{
            File     = [System.IO.Path]::GetFileName($f)
            Line     = $lineNum
            Category = $category
            Text     = $line.Trim()
        })
    }
}

$illegal = $results | Where-Object { $_.Category -eq "ILLEGAL" }
$illegalFlagWrites = $illegal | Where-Object {
    $t = $_.Text
    (@($phaseFlags) + @($comboVar)) | Where-Object { $t -match [regex]::Escape($_) } | Select-Object -First 1
}
$illegalParamWrites = $illegal | Where-Object {
    $t = $_.Text
    @($controlledParams) | Where-Object { $t -match [regex]::Escape($_) } | Select-Object -First 1
}

Write-Output "[RUNTIME_WRITE_AUDIT]"
Write-Output "derived_phase_flag_count=$($phaseFlags.Count)"
Write-Output "derived_controlled_param_count=$($controlledParams.Count)"
Write-Output "total_matches=$($results.Count)"
foreach ($cat in @("declaration","cli_startup_init","config_load","test_setup","rai_manager_apply","shadow_resync","ILLEGAL")) {
    $n = @($results | Where-Object { $_.Category -eq $cat }).Count
    Write-Output "count_$($cat)=$n"
}
Write-Output "illegal_runtime_flag_writes=$($illegalFlagWrites.Count)"
Write-Output "illegal_runtime_parameter_writes=$($illegalParamWrites.Count)"
Write-Output ""

Write-Output "[RUNTIME_WRITE_AUDIT_PARAMETER_LIST]"
Write-Output "phase_flags=$($phaseFlags -join ',')"
Write-Output "controlled_params=$($controlledParams -join ',')"
Write-Output ""

if ($illegal.Count -gt 0) {
    Write-Output "[RUNTIME_WRITE_AUDIT_ILLEGAL_DETAIL]"
    foreach ($r in $illegal) {
        Write-Output "$($r.File):$($r.Line): $($r.Text)"
    }
    Write-Output ""
}

Write-Output "[RUNTIME_WRITE_AUDIT_ALL_MATCHES]"
foreach ($r in $results) {
    Write-Output "$($r.File):$($r.Line) [$($r.Category)] $($r.Text)"
}

if ($illegalFlagWrites.Count -gt 0 -or $illegalParamWrites.Count -gt 0) {
    exit 1
} else {
    exit 0
}
