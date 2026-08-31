#Requires -Version 5.1
<#
.SYNOPSIS
    Runs the full static analysis suite for the database engine project.

.DESCRIPTION
    Executes two independent analysis passes and writes their results into
    reports\static-analysis\:

      1. clang-tidy over every C++ translation unit owned by this project
         (vendor dependencies fetched by CMake FetchContent are excluded).
      2. semgrep over the non-C++ assets (PowerShell/Python scripts and the
         CI workflow definitions) using the project's own secrets and
         anonymity rule set.

    Neither pass modifies source files; both are read-only.

.PARAMETER SkipCppAnalysis
    Skip the clang-tidy pass entirely and run semgrep only. Useful for a fast
    check, because the C++ pass compiles 70 translation units and is slow.

.PARAMETER FailOnFindings
    Exit with code 1 when at least one finding was reported. Without this
    switch a successful run always exits with 0, even if findings exist.

.PARAMETER BuildDir
    Name of (or path to) the CMake build directory that holds
    compile_commands.json. Defaults to "build-analysis". Exposed mainly so
    the missing-environment path can be exercised without moving files.

.OUTPUTS
    System.Int32 via exit code:
      0 - analysis completed (findings may exist)
      1 - findings exist and -FailOnFindings was supplied
      2 - environment incomplete (missing tool or compile_commands.json)
#>
[CmdletBinding()]
param(
    [switch]$SkipCppAnalysis,
    [switch]$FailOnFindings,
    [string]$BuildDir = 'build-analysis'
)

# WHY: stop on unexpected runtime errors so the script never limps on with a
# half-built state, but native tools that return a non-zero exit code (which is
# normal for analyzers that found something) must not be treated as failures.
$ErrorActionPreference = 'Stop'

# Exit codes used throughout; named so the intent is readable at each throw site.
$EXIT_OK          = 0
$EXIT_FINDINGS    = 1
$EXIT_ENVIRONMENT = 2

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

function Write-Section {
    <#
    .SYNOPSIS
        Prints a visually separated section header to the console.

    .PARAMETER Title
        Header text to display.

    .OUTPUTS
        None. Writes to the host only.
    #>
    param([Parameter(Mandatory = $true)][string]$Title)

    Write-Host ''
    Write-Host ('=' * 72) -ForegroundColor DarkGray
    Write-Host $Title -ForegroundColor Cyan
    Write-Host ('=' * 72) -ForegroundColor DarkGray
}

function Get-MinGwIncludePath {
    <#
    .SYNOPSIS
        Discovers the MinGW C++ system include directories at run time.

    .DESCRIPTION
        Asks the installed C++ driver to dump its search list and returns the
        directories listed between the "#include <...> search starts here:" and
        "End of search list." markers.

    .OUTPUTS
        System.String - the directories joined with ';', ready to be assigned to
        the CPLUS_INCLUDE_PATH environment variable. Empty string when the
        driver could not be queried.
    #>
    [CmdletBinding()]
    param()

    # WHY: these directories are machine specific (they embed the toolchain
    # install location and the account name), so they must never be hard-coded
    # into this script. They are derived on every run from the compiler itself,
    # which keeps the script portable and free of personal data.
    $lines = @()
    try {
        # WHY: the preprocessor prints its search list on stderr; routing the
        # whole command through cmd.exe merges both streams into plain text and
        # avoids PowerShell 5.1 wrapping native stderr into error records.
        $lines = & cmd.exe /c "echo. | c++ -E -x c++ - -v 2>&1"
    }
    catch {
        return ''
    }

    if (-not $lines) { return '' }

    $paths     = New-Object System.Collections.Generic.List[string]
    $collecting = $false
    foreach ($line in $lines) {
        if ($line -match 'End of search list') { $collecting = $false; continue }
        if ($collecting) {
            # WHY: the compiler indents each directory by one space; trim it so
            # the value can be concatenated into a valid path list.
            $trimmed = $line.Trim()
            if ($trimmed) { [void]$paths.Add($trimmed) }
            continue
        }
        if ($line -match '#include <\.\.\.> search starts here:') { $collecting = $true }
    }

    return ($paths -join ';')
}

function Get-AnalysisTarget {
    <#
    .SYNOPSIS
        Reads the compilation database and returns the project's own translation
        units.

    .PARAMETER CompileCommandsPath
        Full path to compile_commands.json produced by CMake.

    .OUTPUTS
        System.String[] - absolute source file paths to analyze.
    #>
    param([Parameter(Mandatory = $true)][string]$CompileCommandsPath)

    $entries = Get-Content -LiteralPath $CompileCommandsPath -Raw | ConvertFrom-Json

    # WHY: CMake FetchContent unpacks third-party sources (GoogleTest, spdlog,
    # Dear ImGui, GLFW) under <build>/_deps and CMake records them in the same
    # compilation database. Analyzing vendor code produces hundreds of findings
    # nobody in this project can fix, so every entry whose path contains _deps
    # is dropped and only first-party translation units are kept.
    $own = $entries | Where-Object { $_.file -notmatch '_deps' }

    return @($own | ForEach-Object { $_.file } | Sort-Object -Unique)
}

function Invoke-ClangTidyAnalysis {
    <#
    .SYNOPSIS
        Runs clang-tidy over the supplied translation units.

    .PARAMETER ClangTidyExe
        Full path to clang-tidy.exe.

    .PARAMETER BuildPath
        Directory containing compile_commands.json (passed to clang-tidy -p).

    .PARAMETER Files
        Translation units to analyze.

    .PARAMETER OutputFile
        File that receives the complete, unfiltered clang-tidy output.

    .OUTPUTS
        System.String[] - every output line produced by clang-tidy.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$ClangTidyExe,
        [Parameter(Mandatory = $true)][string]$BuildPath,
        [Parameter(Mandatory = $true)][string[]]$Files,
        [Parameter(Mandatory = $true)][string]$OutputFile
    )

    # WHY: clang-tidy writes its diagnostics to stderr and exits non-zero when it
    # reports something. Under the script-wide 'Stop' preference PowerShell would
    # turn that into a terminating NativeCommandError, so the preference is
    # relaxed for the duration of this function (function-scoped, auto-reverted).
    $ErrorActionPreference = 'Continue'

    # WHY: clang-tidy needs the libstdc++ headers on CPLUS_INCLUDE_PATH. Without
    # them it cannot open <vector>, <string> and friends and every translation
    # unit fails before a single check runs.
    $includePath = Get-MinGwIncludePath
    if ($includePath) {
        $env:CPLUS_INCLUDE_PATH = $includePath
        Write-Host ("Derived {0} MinGW system include directories." -f ($includePath -split ';').Count)
    }
    else {
        Write-Warning 'Could not derive MinGW include directories from the C++ driver; clang-tidy may report header errors.'
    }

    # WHY: on Windows clang defaults to an MSVC target triple and then refuses to
    # parse MinGW/libstdc++ headers. Forcing the MinGW triple is what turns a
    # verified 20 parse errors into 0.
    $extraArg = '--extra-arg=--target=x86_64-w64-mingw32'

    $total = $Files.Count
    $lines = New-Object System.Collections.Generic.List[string]

    # WHY: ForEach-Object -Parallel only exists in PowerShell 7+. This machine
    # runs Windows PowerShell 5.1, where the same switch is a parameter binding
    # error, so the version is inspected and the sequential loop is used instead.
    if ($PSVersionTable.PSVersion.Major -ge 7) {
        Write-Host ("PowerShell {0}: analyzing {1} files in parallel." -f $PSVersionTable.PSVersion, $total)

        $throttle = [Math]::Max(2, [Environment]::ProcessorCount)
        $results = $Files | ForEach-Object -ThrottleLimit $throttle -Parallel {
            $exe   = $using:ClangTidyExe
            $build = $using:BuildPath
            $extra = $using:extraArg
            # WHY: each parallel runspace gets a fresh environment block, so the
            # include path has to be re-applied inside the worker.
            $env:CPLUS_INCLUDE_PATH = $using:includePath
            $out = & $exe '-p' $build $extra $_ 2>&1 | ForEach-Object { $_.ToString() }
            , @($out)
        }
        foreach ($chunk in $results) {
            foreach ($line in $chunk) { [void]$lines.Add($line) }
        }
    }
    else {
        Write-Host ("PowerShell {0}: -Parallel is unavailable, analyzing {1} files sequentially." -f $PSVersionTable.PSVersion, $total)

        $index = 0
        foreach ($file in $Files) {
            $index++
            Write-Progress -Activity 'clang-tidy' -Status ("[{0}/{1}] {2}" -f $index, $total, (Split-Path -Leaf $file)) `
                           -PercentComplete ([int](100 * $index / [Math]::Max(1, $total)))

            # WHY: analyzers exit non-zero when they report something; that is a
            # normal result, not a script failure, so errors are captured as text
            # instead of being allowed to terminate the run.
            $out = & $ClangTidyExe '-p' $BuildPath $extraArg $file 2>&1 | ForEach-Object { $_.ToString() }
            foreach ($line in $out) { [void]$lines.Add($line) }
        }
        Write-Progress -Activity 'clang-tidy' -Completed
    }

    Set-Content -LiteralPath $OutputFile -Value $lines -Encoding utf8
    return $lines.ToArray()
}

function Invoke-SemgrepAnalysis {
    <#
    .SYNOPSIS
        Runs semgrep over the non-C++ parts of the repository.

    .PARAMETER SemgrepExe
        Full path to semgrep.exe.

    .PARAMETER RulesFile
        Path to the project's semgrep rule file.

    .PARAMETER Targets
        Directories to scan.

    .PARAMETER OutputFile
        File that receives the complete semgrep output.

    .OUTPUTS
        System.String[] - every output line produced by semgrep.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$SemgrepExe,
        [Parameter(Mandatory = $true)][string]$RulesFile,
        [Parameter(Mandatory = $true)][string[]]$Targets,
        [Parameter(Mandatory = $true)][string]$OutputFile
    )

    # WHY: --metrics=off is mandatory for every invocation. It stops semgrep from
    # uploading scan telemetry (file names, rule hits) to a third-party service,
    # which would leak repository structure. For the same reason the scan always
    # uses the local rule file and never "--config auto" or a logged-in account.
    $arguments = @('scan', '--config', $RulesFile, '--metrics=off') + $Targets

    # WHY: analyzers write progress and diagnostics to stderr and exit non-zero
    # when they find something. Under the script-wide 'Stop' preference that
    # would abort the run, so the preference is relaxed for the duration of this
    # function (the assignment is function-scoped and reverts on return).
    $ErrorActionPreference = 'Continue'

    $out = & $SemgrepExe @arguments 2>&1 | ForEach-Object { $_.ToString() }
    $lines = @($out)

    Set-Content -LiteralPath $OutputFile -Value $lines -Encoding utf8
    return $lines
}

function Get-CheckFindingSummary {
    <#
    .SYNOPSIS
        Counts clang-tidy findings per check name.

    .PARAMETER Lines
        Raw clang-tidy output lines.

    .OUTPUTS
        System.Collections.Generic.List[psobject] - objects with Check and Count
        properties, ordered from the most frequent check to the rarest.
    #>
    param([string[]]$Lines)

    $counts = @{}
    foreach ($line in $Lines) {
        # WHY: clang-tidy reports one diagnostic per line and appends the
        # responsible check in square brackets, e.g.
        #   file.cpp:12:5: warning: message [bugprone-use-after-move]
        # A single line can list several comma-separated checks. Driver level
        # diagnostics carry no file prefix at all, so the location part is
        # optional in the pattern. Only warning/error lines are counted, so the
        # trailing note: lines of the same diagnostic are not double counted.
        if ($line -match '\b(warning|error):\s+.*\[([a-zA-Z0-9_.,\-]+)\]\s*$') {
            foreach ($check in ($Matches[2] -split ',')) {
                $name = $check.Trim()
                if (-not $name) { continue }
                if ($counts.ContainsKey($name)) { $counts[$name]++ } else { $counts[$name] = 1 }
            }
        }
    }

    $summary = New-Object System.Collections.Generic.List[psobject]
    foreach ($entry in ($counts.GetEnumerator() | Sort-Object -Property @{Expression = 'Value'; Descending = $true}, @{Expression = 'Key'; Descending = $false})) {
        [void]$summary.Add([pscustomobject]@{ Check = $entry.Key; Count = $entry.Value })
    }
    return $summary
}

function Get-SemgrepFindingCount {
    <#
    .SYNOPSIS
        Extracts the number of findings reported by semgrep.

    .PARAMETER Lines
        Raw semgrep output lines.

    .OUTPUTS
        System.Int32 - number of findings, or 0 when none were reported.
    #>
    param([string[]]$Lines)

    # WHY: semgrep's text report ends with a summary such as
    # "Findings: 3 (2 blocking)" or with a "No findings" style line. Reading the
    # summary is more robust than trying to re-parse the individual result
    # blocks, whose layout changes between semgrep releases.
    foreach ($line in $Lines) {
        if ($line -match '^\s*(?:.\s*)?Findings:\s*(\d+)') { return [int]$Matches[1] }
        if ($line -match '(\d+)\s+findings?\b')            { return [int]$Matches[1] }
    }
    return 0
}

# ---------------------------------------------------------------------------
# Environment validation
# ---------------------------------------------------------------------------

# WHY: the script must work regardless of the caller's current directory, and no
# absolute path may be baked in, so the repository root is derived from the
# script's own location (scripts\ lives directly under the root).
$scriptDir   = Split-Path -Parent $MyInvocation.MyCommand.Path
$projectRoot = Split-Path -Parent $scriptDir

if ([System.IO.Path]::IsPathRooted($BuildDir)) {
    $buildPath = $BuildDir
}
else {
    $buildPath = Join-Path $projectRoot $BuildDir
}

$compileCommands = Join-Path $buildPath 'compile_commands.json'
$clangTidyExe    = Join-Path $projectRoot '.venv\Scripts\clang-tidy.exe'
$semgrepExe      = Join-Path $projectRoot '.venv\Scripts\semgrep.exe'
$semgrepRules    = Join-Path $projectRoot '.semgrep\rules\minidb-secrets-and-anonymity.yml'
$reportDir       = Join-Path $projectRoot 'reports\static-analysis'

Write-Section 'Static analysis'
Write-Host ("Project root : {0}" -f $projectRoot)
Write-Host ("Build dir    : {0}" -f $buildPath)
Write-Host ("Report dir   : {0}" -f $reportDir)

if (-not $SkipCppAnalysis) {
    if (-not (Test-Path -LiteralPath $clangTidyExe -PathType Leaf)) {
        Write-Host ''
        Write-Host 'ERROR: clang-tidy was not found in the project virtual environment.' -ForegroundColor Red
        Write-Host ("       Expected at: {0}" -f $clangTidyExe)
        Write-Host '       Install it with:'
        Write-Host '           .venv\Scripts\python.exe -m pip install clang-tidy==22.1.8'
        Write-Host '       Or re-run with -SkipCppAnalysis to run the semgrep pass only.'
        exit $EXIT_ENVIRONMENT
    }

    if (-not (Test-Path -LiteralPath $compileCommands -PathType Leaf)) {
        Write-Host ''
        Write-Host 'ERROR: compile_commands.json was not found, so there is nothing to analyze.' -ForegroundColor Red
        Write-Host ("       Expected at: {0}" -f $compileCommands)
        Write-Host '       Configure the analysis build directory first:'
        Write-Host '           cmake -S . -B build-analysis -G Ninja'
        Write-Host '       Or re-run with -SkipCppAnalysis to run the semgrep pass only.'
        exit $EXIT_ENVIRONMENT
    }
}

if (-not (Test-Path -LiteralPath $semgrepExe -PathType Leaf)) {
    Write-Host ''
    Write-Host 'ERROR: semgrep was not found in the project virtual environment.' -ForegroundColor Red
    Write-Host ("       Expected at: {0}" -f $semgrepExe)
    Write-Host '       Install it with:'
    Write-Host '           .venv\Scripts\python.exe -m pip install semgrep'
    exit $EXIT_ENVIRONMENT
}

if (-not (Test-Path -LiteralPath $semgrepRules -PathType Leaf)) {
    Write-Host ''
    Write-Host 'ERROR: the semgrep rule file is missing.' -ForegroundColor Red
    Write-Host ("       Expected at: {0}" -f $semgrepRules)
    exit $EXIT_ENVIRONMENT
}

# WHY: the report directory is created but never cleared - other analysis runs
# may be writing their own files here at the same time, and wiping the folder
# would destroy their output. Only this script's own three files are replaced.
if (-not (Test-Path -LiteralPath $reportDir -PathType Container)) {
    [void](New-Item -ItemType Directory -Path $reportDir -Force)
}

$clangTidyReport = Join-Path $reportDir 'clang-tidy.txt'
$semgrepReport   = Join-Path $reportDir 'semgrep.txt'
$summaryReport   = Join-Path $reportDir 'summary.txt'

# ---------------------------------------------------------------------------
# C++ pass
# ---------------------------------------------------------------------------

$analyzedFiles   = @()
$clangTidyLines  = @()
$checkSummary    = New-Object System.Collections.Generic.List[psobject]

if ($SkipCppAnalysis) {
    Write-Section 'clang-tidy - skipped (-SkipCppAnalysis)'
}
else {
    Write-Section 'clang-tidy'
    # WHY: PowerShell unrolls a returned collection, so a single result would
    # arrive as a bare object and .Count would be misleading. @() forces array
    # semantics for the 0-, 1- and n-element cases alike.
    $analyzedFiles = @(Get-AnalysisTarget -CompileCommandsPath $compileCommands)
    Write-Host ("Translation units after excluding vendor (_deps) sources: {0}" -f $analyzedFiles.Count)

    if ($analyzedFiles.Count -eq 0) {
        Write-Warning 'No first-party translation units found in the compilation database.'
    }
    else {
        $clangTidyLines = Invoke-ClangTidyAnalysis -ClangTidyExe $clangTidyExe `
                                                   -BuildPath $buildPath `
                                                   -Files $analyzedFiles `
                                                   -OutputFile $clangTidyReport
        # WHY: @() for the same unrolling reason as above - the summary may hold
        # zero, one or many checks and all three must behave as an array.
        $checkSummary = @(Get-CheckFindingSummary -Lines $clangTidyLines)
        Write-Host ("clang-tidy output written to: {0}" -f $clangTidyReport)
    }
}

# ---------------------------------------------------------------------------
# Non-C++ pass
# ---------------------------------------------------------------------------

Write-Section 'semgrep'

# WHY: only directories that actually exist are handed to semgrep; passing a
# missing path makes semgrep abort the whole scan with a usage error.
$semgrepTargets = @()
foreach ($candidate in @('scripts', '.github')) {
    $full = Join-Path $projectRoot $candidate
    if (Test-Path -LiteralPath $full) { $semgrepTargets += $full }
    else { Write-Host ("Skipping missing scan target: {0}" -f $candidate) -ForegroundColor DarkYellow }
}

$semgrepLines = @()
$semgrepCount = 0
if ($semgrepTargets.Count -eq 0) {
    Write-Warning 'No semgrep scan targets exist; skipping the semgrep pass.'
    Set-Content -LiteralPath $semgrepReport -Value 'No scan targets existed for this run.' -Encoding utf8
}
else {
    $semgrepLines = Invoke-SemgrepAnalysis -SemgrepExe $semgrepExe `
                                           -RulesFile $semgrepRules `
                                           -Targets $semgrepTargets `
                                           -OutputFile $semgrepReport
    $semgrepCount = Get-SemgrepFindingCount -Lines $semgrepLines
    Write-Host ("semgrep output written to: {0}" -f $semgrepReport)
}

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------

$clangTidyFindings = 0
foreach ($row in $checkSummary) { $clangTidyFindings += $row.Count }
$totalFindings = $clangTidyFindings + $semgrepCount

$summaryLines = New-Object System.Collections.Generic.List[string]
[void]$summaryLines.Add('Static analysis summary')
[void]$summaryLines.Add(('Generated: {0}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')))
[void]$summaryLines.Add('')
[void]$summaryLines.Add(('Translation units analyzed : {0}' -f $analyzedFiles.Count))
[void]$summaryLines.Add(('clang-tidy findings        : {0}' -f $clangTidyFindings))
[void]$summaryLines.Add(('semgrep findings           : {0}' -f $semgrepCount))
[void]$summaryLines.Add(('Total findings             : {0}' -f $totalFindings))
[void]$summaryLines.Add('')
[void]$summaryLines.Add('Findings per clang-tidy check (most frequent first):')
if ($checkSummary.Count -eq 0) {
    [void]$summaryLines.Add('  (none)')
}
else {
    foreach ($row in $checkSummary) {
        [void]$summaryLines.Add(('  {0}: {1}' -f $row.Check, $row.Count))
    }
}
Set-Content -LiteralPath $summaryReport -Value $summaryLines -Encoding utf8

Write-Section 'Summary'
Write-Host ("Translation units analyzed : {0}" -f $analyzedFiles.Count)
Write-Host ("clang-tidy findings        : {0}" -f $clangTidyFindings)
Write-Host ("semgrep findings           : {0}" -f $semgrepCount)
Write-Host ("Total findings             : {0}" -f $totalFindings)
Write-Host ''
Write-Host 'Top 5 checks:'
if ($checkSummary.Count -eq 0) {
    Write-Host '  (no clang-tidy findings)'
}
else {
    foreach ($row in ($checkSummary | Select-Object -First 5)) {
        Write-Host ('  {0}: {1}' -f $row.Check, $row.Count)
    }
}
Write-Host ''
Write-Host ("Reports written to: {0}" -f $reportDir)

if ($FailOnFindings -and $totalFindings -gt 0) {
    Write-Host ''
    Write-Host ("Failing because {0} finding(s) were reported and -FailOnFindings was supplied." -f $totalFindings) -ForegroundColor Yellow
    exit $EXIT_FINDINGS
}

exit $EXIT_OK
