# Fail fast on changed translation units. The full MaaCore target remains authoritative.
$ErrorActionPreference = 'Stop'
$configuration = 'RelWithDebInfo'
$build = 'cached-build'
$changed = git -c core.quotePath=false diff --diff-filter=ACMR --name-only HEAD^ HEAD -- src/MaaCore
if ($LASTEXITCODE) {
    Write-Warning 'No parent diff available. Building the full target.'
    exit 0
}

# AsstGetVersion always embeds the current revision, including on resource-only pushes.
$files = @($changed | Where-Object { $_ -match '^src/MaaCore/.+\.cpp$' })
$files += 'src/MaaCore/AsstCaller.cpp'
$ninjaArgs = @('-C', $build, '-f', "build-$configuration.ninja")
$rules = ninja @ninjaArgs -t targets all
if ($LASTEXITCODE) {
    Write-Warning 'Could not enumerate Ninja targets. Building the full target.'
    exit 0
}

# Intersect with actual rules, so platform-specific or deleted sources never enter the command.
$objects = @{}
foreach ($line in $rules) {
    if ($line.Replace('\', '/') -match "^src/MaaCore/CMakeFiles/MaaCore\.dir/$configuration/(.+\.cpp)\.obj: ") {
        $objects["src/MaaCore/$($Matches[1])"] = $Matches[0].Substring(0, $Matches[0].Length - 2)
    }
}
$targets = @($files | Select-Object -Unique | ForEach-Object { if ($objects.ContainsKey($_)) { $objects[$_] } })
if (!$targets.Count -or $targets.Count -gt 32) {
    Write-Host "Priority group size $($targets.Count). Building the full target."
    exit 0
}

Write-Host "Checking $($targets.Count) priority object(s) before building MaaCore."
$timer = [Diagnostics.Stopwatch]::StartNew()
ninja @ninjaArgs -j $env:NUMBER_OF_PROCESSORS @targets
if ($LASTEXITCODE) { exit 1 }
Write-Host "Priority compile passed in $([math]::Round($timer.Elapsed.TotalSeconds, 2)) seconds."
