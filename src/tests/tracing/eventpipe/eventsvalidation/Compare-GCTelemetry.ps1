# Licensed to the .NET Foundation under one or more agreements.
# The .NET Foundation licenses this file to you under the MIT license.

#requires -Version 7.0
[CmdletBinding(DefaultParameterSetName = 'Run')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Run')][string] $CoreRoot,
    [Parameter(Mandatory, ParameterSetName = 'Run')][string] $TestAssembly,
    [Parameter(Mandatory, ParameterSetName = 'Run')][string] $SatoriPath,
    [Parameter(Mandatory, ParameterSetName = 'Compare')][string] $StandardCapture,
    [Parameter(Mandatory, ParameterSetName = 'Compare')][string] $SatoriCapture,
    [Parameter(Mandatory)][string] $OutputDirectory,
    # Run only these finding groups, for example -Finding F3, C1. All groups run by default.
    [string[]] $Finding
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$runtimeProvider = 'Microsoft-Windows-DotNETRuntime'
$rundownProvider = 'Microsoft-Windows-DotNETRuntimeRundown'
$phaseProvider = 'GCTelemetry-Phases'
$requiredCounters = @('gc-heap-size', 'gen-0-gc-count', 'gen-1-gc-count', 'gen-2-gc-count',
    'loh-size', 'poh-size', 'gen-0-gc-budget', 'time-in-gc', 'gc-fragmentation')
$requiredMeters = @('dotnet.gc.collections', 'dotnet.gc.heap.total_allocated',
    'dotnet.gc.last_collection.memory.committed_size', 'dotnet.gc.last_collection.heap.size',
    'dotnet.gc.last_collection.heap.fragmentation.size', 'dotnet.gc.pause.time')

function Invoke-Capture([string] $Name, [string] $CollectorPath) {
    $output = Join-Path $OutputDirectory "$Name.json"
    if (Test-Path -LiteralPath $output) { throw "Capture already exists: $output. Use a new output directory." }
    $start = [System.Diagnostics.ProcessStartInfo]::new($corerun)
    $start.UseShellExecute = $false
    $start.WorkingDirectory = Split-Path $TestAssembly
    $start.ArgumentList.Add($TestAssembly)
    # Isolate stress, diagnostics and GC selection without modifying the caller's environment.
    foreach ($key in @($start.Environment.Keys)) {
        if ($key -match '^(DOTNET_|COMPlus_)') { [void] $start.Environment.Remove($key) }
    }
    $start.Environment['DOTNET_gcServer'] = '0'
    $start.Environment['DOTNET_gcConcurrent'] = '1'
    $start.Environment['GCTELEMETRY_OUTPUT'] = $output
    if ($CollectorPath) { $start.Environment['DOTNET_GCPath'] = $CollectorPath }
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [System.Diagnostics.Process]::Start($start)
    try {
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        $completed = $process.WaitForExit(180000)
        if (!$completed) {
            $process.Kill($true)
            $process.WaitForExit()
        }
        $stdout.GetAwaiter().GetResult() | Set-Content (Join-Path $OutputDirectory "$Name.stdout.log")
        $stderr.GetAwaiter().GetResult() | Set-Content (Join-Path $OutputDirectory "$Name.stderr.log")
        if (!$completed) { throw "$Name capture timed out after 180 seconds (PID $($process.Id))." }
        if ($process.ExitCode -ne 100) {
            throw "$Name test returned $($process.ExitCode), expected 100. See $OutputDirectory."
        }
    }
    finally { $process.Dispose() }
    return $output
}

function Get-Events($Capture, [int] $Id, [string] $Provider = $runtimeProvider) {
    return ,@($Capture.Events | Where-Object { $_.Provider -eq $Provider -and $_.Id -eq $Id })
}

function Get-Phase($Capture, [string] $Name) {
    $markers = @((Get-Events $Capture 1 $phaseProvider) | Where-Object { $_.Fields.name -eq $Name })
    if ($markers.Count -ne 1) { throw "Expected one phase marker '$Name', found $($markers.Count)." }
    return $markers[0].UtcTicks
}

function Get-WindowEvents($Capture, [int] $Id, [string] $Begin, [string] $End) {
    $first = Get-Phase $Capture $Begin
    $last = Get-Phase $Capture $End
    return ,@((Get-Events $Capture $Id) | Where-Object { $_.UtcTicks -gt $first -and $_.UtcTicks -lt $last })
}

function Assert-Fields($Record, [string[]] $Names, [string] $Context) {
    foreach ($name in $Names) {
        if (!$Record.ContainsKey($name) -or $null -eq $Record[$name]) {
            throw "Missing field '$name' in $Context."
        }
    }
}

function Read-Capture([string] $Path, [bool] $Satori) {
    $capture = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json -AsHashtable
    if ($capture.SchemaVersion -ne 2 -or $capture.ValidationExitCode -ne 100 -or $capture.EventsLost -ne 0) {
        throw "Invalid or incomplete capture: $Path."
    }
    $collectorModules = @($capture.Modules | Where-Object { [IO.Path]::GetFileNameWithoutExtension($_) -in 'satorigc', 'libsatorigc' })
    if (($Satori -and $collectorModules.Count -ne 1) -or (!$Satori -and $collectorModules.Count -ne 0)) {
        throw "Loaded Satori module identity does not match the requested collector: $Path."
    }
    if (!$Satori -and $capture.ServerGC) { throw "Expected workstation mode for the standard-GC control: $Path." }
    foreach ($id in 1, 2, 4, 9, 3) {
        if ((Get-Events $capture $id).Count -eq 0) { throw "Missing runtime event $id in $Path." }
    }
    foreach ($event in $capture.Events) {
        $fields = if ($event.Provider -eq $runtimeProvider) {
            switch ($event.Id) {
                1 { @('Count', 'Depth', 'Reason', 'Type') }
                2 { @('Count', 'Depth') }
                4 { @('GenerationSize0', 'GenerationSize1', 'GenerationSize2', 'GenerationSize3', 'GenerationSize4',
                    'TotalPromotedSize2', 'FinalizationPromotedSize', 'PinnedObjectCount', 'GCHandleCount', 'TotalHeapSize') }
                239 { @('Count', 'Collected', 'OccupancyBefore', 'OccupancyAfter', 'DurationNs',
                    'EscapedBytesBefore', 'EscapedBytesAfter') }
                default { @() }
            }
        } elseif ($event.Provider -eq $rundownProvider -and $event.Id -eq 10) {
            @('HardLimit', 'LOHThreshold', 'PhysicalMemoryConfig', 'Gen0MinBudgetConfig',
                'Gen0MaxBudgetConfig', 'HighMemPercentConfig', 'BitSettings')
        } else { @() }
        Assert-Fields $event.Fields $fields "event $($event.Id) in $Path"
    }
    if ((Get-Events $capture 10 $rundownProvider).Count -eq 0) { throw "Missing GC settings rundown in $Path." }
    foreach ($name in $requiredCounters) {
        if (@($capture.Counters | Where-Object Name -eq $name).Count -eq 0) { throw "Missing counter '$name' in $Path." }
        $null = Get-CounterValues $capture $name
    }
    foreach ($name in $requiredMeters) {
        $samples = @($capture.Meters | Where-Object Name -eq $name)
        if ($samples.Count -eq 0) { throw "Missing Meter instrument '$name' in $Path." }
        foreach ($sample in $samples) {
            Assert-Fields $sample @('Value', 'Tags', 'Phase', 'UtcTicks') "Meter '$name' in $Path"
        }
    }
    foreach ($name in 'warmup', 'baseline', 'grown/gen0', 'grown/gen1', 'grown/gen2',
        'held', 'stable', 'fragmented', 'background', 'pressure', 'released', 'finished') {
        $snapshots = @($capture.Snapshots | Where-Object Phase -eq $name)
        if ($snapshots.Count -ne 1 -or $snapshots[0].Records.Count -ne 4) { throw "Missing snapshot '$name' in $Path." }
        foreach ($kind in 'Any', 'Ephemeral', 'FullBlocking', 'Background') {
            if (@($snapshots[0].Records | Where-Object Kind -eq $kind).Count -ne 1) {
                throw "Missing or duplicate '$kind' memory-info record in snapshot '$name' in $Path."
            }
        }
        foreach ($record in $snapshots[0].Records) {
            Assert-Fields $record @('Index', 'Generation', 'Concurrent', 'Compacted', 'HeapSizeBytes',
                'FragmentedBytes', 'TotalCommittedBytes', 'PromotedBytes', 'PinnedObjectsCount',
                'FinalizationPendingCount', 'MemoryLoadBytes', 'TotalAvailableMemoryBytes',
                'HighMemoryLoadThresholdBytes', 'PauseTimePercentage', 'Generations', 'PauseTicks') "memory info in $Path"
            if ($record.Generations.Count -ne 5) { throw "Incomplete generation data in $Path." }
            foreach ($generation in $record.Generations) {
                Assert-Fields $generation @('SizeBeforeBytes', 'SizeAfterBytes',
                    'FragmentationBeforeBytes', 'FragmentationAfterBytes') "generation info in $Path"
            }
        }
        $null = Get-Phase $capture $name
    }
    foreach ($name in 'baseline/collect', 'grow/gen2', 'grown/gen2', 'stable/collect', 'stable',
        'fragment/collect', 'fragmented', 'background/collect', 'alloctick/start', 'alloctick/end',
        'finished', 'precise/start', 'precise/end', 'pressure/start', 'pressure/end', 'release/collect', 'apis') {
        $null = Get-Phase $capture $name
    }
    Assert-Fields $capture @('HeapGrowth', 'NoGCRegion', 'FullGCNotification', 'PreciseQueryCountsAfter') "capture $Path"
    $starts = Get-WindowEvents $capture 1 'baseline/collect' 'finished'
    $stops = Get-WindowEvents $capture 2 'baseline/collect' 'finished'
    foreach ($start in $starts) {
        $matching = @($stops | Where-Object { $_.Fields['Count'] -eq $start.Fields['Count'] })
        if ($matching.Count -ne 1 -or $matching[0].Fields.Depth -ne $start.Fields.Depth -or
            $matching[0].UtcTicks -lt $start.UtcTicks) {
            throw "GC $($start.Fields['Count']) has no unique, consistent end event in $Path."
        }
    }
    if ($starts.Count -lt 6 -or $starts.Count -ne $stops.Count) { throw "Incomplete collection timeline in $Path." }
    return $capture
}

function Get-CounterValues($Capture, [string] $Name) {
    return ,@($Capture.Counters | Where-Object Name -eq $Name | ForEach-Object {
        if ($_.Fields.ContainsKey('Mean') -and $null -ne $_.Fields.Mean) { $_.Fields.Mean }
        elseif ($_.Fields.ContainsKey('Increment') -and $null -ne $_.Fields.Increment) { $_.Fields.Increment }
        else { throw "Counter '$Name' has neither Mean nor Increment." }
    })
}

function Get-AnyRecord($Capture, [string] $Phase) {
    return ($Capture.Snapshots | Where-Object Phase -eq $Phase).Records | Where-Object Kind -eq 'Any'
}

function Get-Maximum($Values) {
    if (@($Values).Count -eq 0) { throw 'Cannot summarize missing values.' }
    return ($Values | Measure-Object -Maximum).Maximum
}

function Get-Record($Capture, [string] $Phase, [string] $Kind) {
    return ($Capture.Snapshots | Where-Object Phase -eq $Phase).Records | Where-Object Kind -eq $Kind
}

function Get-Snapshot($Capture, [string] $Phase) {
    return $Capture.Snapshots | Where-Object Phase -eq $Phase
}

function Get-Sum($Values) {
    $sum = 0
    foreach ($value in @($Values)) { $sum += $value }
    return $sum
}

function Get-MeterSum($Capture, [string] $Name, [string] $Phase) {
    return Get-Sum @($Capture.Meters | Where-Object { $_.Name -eq $Name -and $_.Phase -eq $Phase } | ForEach-Object Value)
}

function Get-FieldNames($Events) {
    return ,@($Events | ForEach-Object { $_.Fields.Keys } | Sort-Object -Unique)
}

# Records one sub-test. INVALID means the standard GC (or a shared precondition) did not meet the oracle,
# so the sub-test cannot judge Satori; it still fails the run so a broken probe is never silently ignored.
function Add-Test([string] $Name, [string] $Level, $Standard, $Satori, [bool] $Control, [bool] $Pass, [string] $Rule) {
    $status = if (!$Control) { 'INVALID' } elseif ($Pass) { 'PASS' } else { 'FAIL' }
    $results.Add([pscustomobject][ordered]@{
        Finding = $script:currentFinding; Test = "$script:currentFinding.$Name"; Level = $Level
        Result = $status; Standard = $Standard; Satori = $Satori; Rule = $Rule
    })
}

# Applies the same oracle to both collectors: the standard GC is the control and Satori is judged.
function Test-Both([string] $Name, [string] $Level, $Standard, $Satori, [scriptblock] $Oracle, [string] $Rule) {
    $check = { param($value) try { [bool](& $Oracle $value) } catch { $false } }
    Add-Test $Name $Level $Standard $Satori (& $check $Standard) (& $check $Satori) $Rule
}

function Test-Close([string] $Name, $Standard, $Satori, [string] $Rule) {
    $close = $Standard -gt 0 -and [math]::Abs($Satori - $Standard) -le $closeTolerance * $Standard
    Add-Test $Name 'closeness' $Standard $Satori ($Standard -gt 0) $close "$Rule Satori must be within ±$($closeTolerance * 100)% of the standard GC."
}

function Test-Present([string] $Name, [int] $Id, [string] $Provider = $runtimeProvider) {
    $stdEvents = Get-Events $standard $Id $Provider
    $satEvents = Get-Events $satori $Id $Provider
    $missing = @((Get-FieldNames $stdEvents) | Where-Object { $_ -notin (Get-FieldNames $satEvents) })
    Add-Test $Name 'presence' "$($stdEvents.Count) events" "$($satEvents.Count) events$(if ($missing) { "; missing fields $($missing -join ',')" })" `
        ($stdEvents.Count -gt 0) ($satEvents.Count -gt 0 -and $missing.Count -eq 0) `
        "Satori must emit event $Provider/$Id with every field the standard GC emits."
}

function Invoke-Finding([string] $Id, [scriptblock] $Body) {
    if ($Finding -and $Id -notin $Finding) { return }
    $script:currentFinding = $Id
    try { & $Body }
    catch { Add-Test 'harness' 'harness' $null $null $false $false "Probe failed: $($_.Exception.Message)" }
}

function Format-Value($Value) {
    if ($null -eq $Value) { return '' }
    $text = if ($Value -is [string] -or $Value -is [ValueType]) { "$Value" } else { ConvertTo-Json $Value -Compress -Depth 5 }
    if ($text.Length -gt 48) { $text = $text.Substring(0, 45) + '...' }
    return $text
}

# Pairs each GC suspension with the GCStart fired before the matching restart and returns start.Count - suspend.Count.
function Get-SuspendCountOffsets($Capture) {
    $starts = Get-WindowEvents $Capture 1 'baseline/collect' 'finished'
    $restarts = Get-WindowEvents $Capture 3 'baseline/collect' 'finished'
    $suspends = @((Get-WindowEvents $Capture 9 'baseline/collect' 'finished') | Where-Object {
        $_.Fields.Reason -in 1, 6 -and $_.Fields.Count -ne [uint32]::MaxValue })
    $offsets = foreach ($suspend in $suspends) {
        $restart = $restarts | Where-Object { $_.UtcTicks -gt $suspend.UtcTicks } | Select-Object -First 1
        if ($null -eq $restart) { continue }
        $start = $starts | Where-Object { $_.UtcTicks -ge $suspend.UtcTicks -and $_.UtcTicks -le $restart.UtcTicks } | Select-Object -First 1
        if ($null -ne $start) { [long]$start.Fields.Count - [long]$suspend.Fields.Count }
    }
    return ,@($offsets | Sort-Object -Unique)
}

function Get-PauseDurations($Capture, [string] $Begin, [string] $End) {
    $restarts = Get-WindowEvents $Capture 3 $Begin $End
    return ,@((Get-WindowEvents $Capture 9 $Begin $End) | ForEach-Object {
        $suspend = $_
        $restart = $restarts | Where-Object { $_.UtcTicks -gt $suspend.UtcTicks } | Select-Object -First 1
        if ($null -ne $restart) { $restart.UtcTicks - $suspend.UtcTicks }
    })
}

function Get-HeapStatsTiming($Capture, [string] $Begin, [string] $End, [string] $Previous) {
    $starts = Get-WindowEvents $Capture 1 $Begin $End
    $stats = Get-WindowEvents $Capture 4 $Begin $End
    $current = Get-AnyRecord $Capture $End
    $prior = Get-AnyRecord $Capture $Previous
    $eligible = $starts.Count -eq 1 -and $stats.Count -eq 1 -and $starts[0].Fields['Count'] -eq $current.Index
    return [ordered]@{
        Eligible = $eligible; Phase = $End; Index = $current.Index; PreviousHeapBytes = $prior.HeapSizeBytes
        CurrentHeapBytes = $current.HeapSizeBytes; EventHeapBytes = $(if ($eligible) { $stats[0].Fields.TotalHeapSize } else { $null })
    }
}

# Each event payload field is summarized separately; the original captures retain every value and raw bytes.
function Get-FieldSummary($Capture) {
    foreach ($group in ($Capture.Events | Group-Object { "$($_.Provider)/$($_.Id)/$($_.Version)" })) {
        $names = @($group.Group | ForEach-Object { $_.Fields.Keys } | Sort-Object -Unique)
        foreach ($name in $names) {
            $values = @($group.Group | ForEach-Object {
                if ($_.Fields.ContainsKey($name)) { ConvertTo-Json -InputObject $_.Fields[$name] -Compress -Depth 20 }
            } | Sort-Object -Unique)
            [ordered]@{ Event = $group.Name; Field = $name; EventCount = $group.Count
                DistinctCount = $values.Count; Values = @($values | Select-Object -First 32) }
        }
    }
}

$null = New-Item -ItemType Directory -Force -Path $OutputDirectory
$OutputDirectory = (Resolve-Path -LiteralPath $OutputDirectory).Path
$provenance = $null
if ($PSCmdlet.ParameterSetName -eq 'Run') {
    $CoreRoot = (Resolve-Path -LiteralPath $CoreRoot).Path
    $TestAssembly = (Resolve-Path -LiteralPath $TestAssembly).Path
    $SatoriPath = (Resolve-Path -LiteralPath $SatoriPath).Path
    $corerun = Join-Path $CoreRoot $(if ($IsWindows) { 'corerun.exe' } else { 'corerun' })
    $runtimeLibrary = Join-Path $CoreRoot $(if ($IsWindows) { 'coreclr.dll' } elseif ($IsMacOS) { 'libcoreclr.dylib' } else { 'libcoreclr.so' })
    $provenance = @($corerun, $runtimeLibrary, (Join-Path $CoreRoot 'System.Private.CoreLib.dll'), $SatoriPath, $TestAssembly) |
        ForEach-Object { Get-FileHash -LiteralPath $_ -Algorithm SHA256 | Select-Object Path, Hash }
    $StandardCapture = Invoke-Capture 'standard' ''
    $SatoriCapture = Invoke-Capture 'satori' $SatoriPath
}
$standard = Read-Capture $StandardCapture $false
$satori = Read-Capture $SatoriCapture $true
if ($standard.RuntimeVersion -ne $satori.RuntimeVersion -or $standard.RuntimeDirectory -ne $satori.RuntimeDirectory) {
    throw 'The captures did not use the same runtime.'
}

$results = [System.Collections.Generic.List[object]]::new()
# Workload-driven byte amounts must agree within this fraction; collectors use different region and budget layouts.
$closeTolerance = 0.25
$retainedLowerBound = 2048 * 4096 + 96 * 128 * 1024 + 32 * 1MB + 2 * 1MB

Invoke-Finding F1 {
    $std = (Get-Events $standard 10 $rundownProvider)[0].Fields
    $sat = (Get-Events $satori 10 $rundownProvider)[0].Fields
    Test-Both loh_threshold exact $std.LOHThreshold $sat.LOHThreshold { param($v) $v -eq 85000 } 'GCSettings LOHThreshold must be the default 85000.'
    Test-Both hard_limit exact $std.HardLimit $sat.HardLimit { param($v) $v -eq 0 } 'No hard limit is configured, so HardLimit must be 0.'
    Test-Both high_mem_percent exact $std.HighMemPercentConfig $sat.HighMemPercentConfig { param($v) $v -eq 0 } 'GCHighMemPercent is not configured, so the value must be 0.'
    Add-Test gen0_budget_config exact $std.Gen0MaxBudgetConfig $sat.Gen0MaxBudgetConfig $true ($std.Gen0MaxBudgetConfig -eq $sat.Gen0MaxBudgetConfig) 'Unconfigured Gen0MaxBudget must match the standard GC.'
}

Invoke-Finding F2 {
    # Reason 1 is Induced; 10 is InducedCompacting (GC.Collect with compacting: true).
    $induced = { param($events, $reason) @($events | Where-Object { $_.Fields.Reason -eq $reason -and $_.Fields.Depth -eq 2 }).Count -gt 0 }
    foreach ($window in @(@('baseline/collect', 'baseline', 10), @('stable/collect', 'stable', 1), @('fragment/collect', 'fragmented', 1))) {
        $std = Get-WindowEvents $standard 1 $window[0] $window[1]
        $sat = Get-WindowEvents $satori 1 $window[0] $window[1]
        Add-Test "reason.$($window[1])" exact (@($std | ForEach-Object { $_.Fields.Reason }) -join ',') (@($sat | ForEach-Object { $_.Fields.Reason }) -join ',') `
            (& $induced $std $window[2]) (& $induced $sat $window[2]) "This GC.Collect(2) must produce a gen2 GCStart with Reason $($window[2])."
    }
    $stdBlocking = Get-WindowEvents $standard 1 'stable/collect' 'stable'
    $satBlocking = Get-WindowEvents $satori 1 'stable/collect' 'stable'
    $blocking = { param($events) @($events | Where-Object { $_.Fields.Depth -eq 2 -and $_.Fields.Type -eq 0 }).Count -gt 0 }
    Add-Test type.blocking exact (@($stdBlocking | ForEach-Object { $_.Fields.Type }) -join ',') (@($satBlocking | ForEach-Object { $_.Fields.Type }) -join ',') `
        (& $blocking $stdBlocking) (& $blocking $satBlocking) 'A blocking GC.Collect(2) must report Type 0 (NonConcurrentGC).'
    $stdBackground = Get-WindowEvents $standard 1 'background/collect' 'background'
    $satBackground = Get-WindowEvents $satori 1 'background/collect' 'background'
    $background = { param($events) @($events | Where-Object { $_.Fields.Depth -eq 2 -and $_.Fields.Type -eq 1 }).Count -gt 0 }
    Add-Test type.background exact (@($stdBackground | ForEach-Object { $_.Fields.Type }) -join ',') (@($satBackground | ForEach-Object { $_.Fields.Type }) -join ',') `
        (& $background $stdBackground) (& $background $satBackground) 'A non-blocking GC.Collect(2) with concurrent GC enabled must report Type 1 (BackgroundGC).'
}

Invoke-Finding F3 {
    $stdStats = Get-WindowEvents $standard 4 'baseline/collect' 'finished'
    $satStats = Get-WindowEvents $satori 4 'baseline/collect' 'finished'
    foreach ($field in 'GenerationSize3', 'GenerationSize4', 'PinnedObjectCount', 'GCHandleCount', 'FinalizationPromotedSize') {
        $stdMax = Get-Maximum @($stdStats | ForEach-Object { $_.Fields[$field] })
        $satMax = Get-Maximum @($satStats | ForEach-Object { $_.Fields[$field] })
        Test-Both $field consistency $stdMax $satMax { param($v) $v -gt 0 } "The workload retains LOH, POH, pinned and finalizable objects, so the maximum $field must be above 0."
    }
    $promotion = { param($stats) @($stats | Where-Object { $_.Fields.TotalPromotedSize2 -gt $_.Fields.GenerationSize2 }).Count -eq 0 -and
        @($stats | Where-Object { $_.Fields.GenerationSize2 -gt 0 -and $_.Fields.TotalPromotedSize2 -ne $_.Fields.GenerationSize2 }).Count -gt 0 }
    $describe = { param($stats) "$(@($stats | Where-Object { $_.Fields.TotalPromotedSize2 -eq $_.Fields.GenerationSize2 }).Count)/$($stats.Count) equal" }
    Add-Test promoted consistency (& $describe $stdStats) (& $describe $satStats) (& $promotion $stdStats) (& $promotion $satStats) `
        'Gen2 promoted bytes must never exceed the gen2 size and must not simply copy it.'
    $stdStable = Get-WindowEvents $standard 4 'stable/collect' 'stable'
    $satStable = Get-WindowEvents $satori 4 'stable/collect' 'stable'
    if ($stdStable.Count -eq 0 -or $satStable.Count -eq 0) { throw 'No HeapStats event after the stable collection.' }
    Test-Close gen2_close $stdStable[-1].Fields.GenerationSize2 $satStable[-1].Fields.GenerationSize2 'Gen2 size after the stable full GC.'
    Test-Close loh_close $stdStable[-1].Fields.GenerationSize3 $satStable[-1].Fields.GenerationSize3 'LOH size after the stable full GC.'
    Test-Close total_close $stdStable[-1].Fields.TotalHeapSize $satStable[-1].Fields.TotalHeapSize 'Total heap size after the stable full GC.'
}

Invoke-Finding F4 {
    foreach ($name in 'loh-size', 'poh-size') {
        $stdMax = Get-Maximum (Get-CounterValues $standard $name)
        $satMax = Get-Maximum (Get-CounterValues $satori $name)
        Test-Both $name consistency $stdMax $satMax { param($v) $v -gt 0 } "The workload holds $name objects, so the counter must report above 0."
        Test-Close "$name.close" $stdMax $satMax "Maximum $name counter value."
    }
}

Invoke-Finding F5 {
    $std = (Get-Snapshot $standard 'stable').Gen0BudgetBytes
    $sat = (Get-Snapshot $satori 'stable').Gen0BudgetBytes
    Test-Both budget_bytes policy $std $sat { param($v) $v -gt 0 } 'GC.GetGenerationBudget(0) must report a positive gen0 budget in bytes.'
    $stdCounter = Get-Maximum (Get-CounterValues $standard 'gen-0-gc-budget')
    $satCounter = Get-Maximum (Get-CounterValues $satori 'gen-0-gc-budget')
    Add-Test counter policy $stdCounter $satCounter ($stdCounter -gt 0) ($satCounter -gt 0 -or ($sat -gt 0 -and $sat -lt 1000000)) `
        'gen-0-gc-budget (whole MB) must be above 0, unless the byte budget is below 1 MB.'
}

Invoke-Finding F6 {
    $std = Get-AnyRecord $standard 'fragmented'
    $sat = Get-AnyRecord $satori 'fragmented'
    $stdGenerations = Get-Sum @($std.Generations | ForEach-Object SizeAfterBytes)
    $satGenerations = Get-Sum @($sat.Generations | ForEach-Object SizeAfterBytes)
    Test-Both generation_sizes consistency $stdGenerations $satGenerations { param($v) $v -gt 0 } 'GenerationInfo SizeAfterBytes must be filled in.'
    $sums = { param($record, $sum) $record.HeapSizeBytes -gt 0 -and [math]::Abs($sum - $record.HeapSizeBytes) -le $closeTolerance * $record.HeapSizeBytes }
    Add-Test generations_add_up consistency "$stdGenerations/$($std.HeapSizeBytes)" "$satGenerations/$($sat.HeapSizeBytes)" `
        (& $sums $std $stdGenerations) (& $sums $sat $satGenerations) 'The generation sizes must add up to HeapSizeBytes (±25%).'
    $stdFragmentation = Get-Sum @($std.Generations | ForEach-Object FragmentationAfterBytes)
    $satFragmentation = Get-Sum @($sat.Generations | ForEach-Object FragmentationAfterBytes)
    Test-Both generation_fragmentation consistency $stdFragmentation $satFragmentation { param($v) $v -gt 0 } 'Per-generation fragmentation must be reported after holes are created.'
    Test-Both fragmented_bytes consistency $std.FragmentedBytes $sat.FragmentedBytes { param($v) $v -gt 0 } 'FragmentedBytes must be above 0 after holes are created.'
    $stdStable = Get-AnyRecord $standard 'stable'
    $satStable = Get-AnyRecord $satori 'stable'
    Test-Both promoted_bytes consistency $stdStable.PromotedBytes $satStable.PromotedBytes { param($v) $v -gt 0 } 'A full GC with live data must report promoted bytes.'
    Test-Both pinned_objects consistency $stdStable.PinnedObjectsCount $satStable.PinnedObjectsCount { param($v) $v -gt 0 } 'A pinned handle is alive, so PinnedObjectsCount must be above 0.'
    $stdMeter = Get-MeterSum $standard 'dotnet.gc.last_collection.heap.fragmentation.size' 'fragmented'
    $satMeter = Get-MeterSum $satori 'dotnet.gc.last_collection.heap.fragmentation.size' 'fragmented'
    Test-Both fragmentation_meter consistency $stdMeter $satMeter { param($v) $v -gt 0 } 'The fragmentation Meter instrument must be above 0 after holes are created.'
    $stdHeapMeter = Get-MeterSum $standard 'dotnet.gc.last_collection.heap.size' 'fragmented'
    $satHeapMeter = Get-MeterSum $satori 'dotnet.gc.last_collection.heap.size' 'fragmented'
    Test-Close heap_meter_close $stdHeapMeter $satHeapMeter 'Heap-size Meter instrument after the fragmenting GC.'
}

Invoke-Finding F7 {
    $std = Get-Maximum (Get-CounterValues $standard 'time-in-gc')
    $sat = Get-Maximum (Get-CounterValues $satori 'time-in-gc')
    Test-Both counter policy $std $sat { param($v) $v -gt 0 -and $v -le 100 } 'time-in-gc must be a percentage above 0.'
    $stdPercent = (Get-AnyRecord $standard 'stable').PauseTimePercentage
    $satPercent = (Get-AnyRecord $satori 'stable').PauseTimePercentage
    Test-Both pause_percentage policy $stdPercent $satPercent { param($v) $v -gt 0 -and $v -le 100 } 'GCMemoryInfo.PauseTimePercentage must be a percentage above 0.'
    $total = { param($capture) (Get-Snapshot $capture 'finished').TotalPauseTicks - (Get-Snapshot $capture 'baseline').TotalPauseTicks }
    $events = { param($capture) Get-Sum (Get-PauseDurations $capture 'baseline' 'finished') }
    $stdTotal = & $total $standard; $satTotal = & $total $satori
    $stdEvents = & $events $standard; $satEvents = & $events $satori
    Add-Test total_pause policy "$stdTotal/$stdEvents" "$satTotal/$satEvents" ($stdEvents -gt 0 -and $stdTotal -ge 0.5 * $stdEvents) `
        ($satEvents -gt 0 -and $satTotal -ge 0.5 * $satEvents) 'GC.GetTotalPauseDuration must cover at least half of the suspend-to-restart time seen in events.'
}

Invoke-Finding F8 {
    $stdStarts = (Get-WindowEvents $standard 1 'precise/start' 'precise/end').Count
    $satStarts = (Get-WindowEvents $satori 1 'precise/start' 'precise/end').Count
    $stdSuspends = (Get-WindowEvents $standard 9 'precise/start' 'precise/end').Count
    $satSuspends = (Get-WindowEvents $satori 9 'precise/start' 'precise/end').Count
    Add-Test suspends_without_gc consistency "$stdSuspends suspends, $stdStarts GCs" "$satSuspends suspends, $satStarts GCs" `
        ($stdStarts -eq 0) ($satSuspends -le $stdSuspends + $satStarts) 'Precise allocated-byte queries must not suspend the runtime more often than the standard GC.'
}

Invoke-Finding F9 { Test-Present generation_range 23 }
Invoke-Finding F10 { Test-Present moved_ranges 22; Test-Present surviving_ranges 21 }
Invoke-Finding F11 { Test-Present per_heap_history 204; Test-Present global_heap_history 205 }
Invoke-Finding F12 { Test-Present mark_with_type 202; Test-Present pin_object 33 }
Invoke-Finding F13 { Test-Present create_segment 5; Test-Present free_segment 6 }
Invoke-Finding F14 { Test-Present committed_usage 65524 }

Invoke-Finding F15 {
    $std = Get-AnyRecord $standard 'fragmented'
    $sat = Get-AnyRecord $satori 'fragmented'
    Test-Both fragmentation consistency $std.FragmentedBytes $sat.FragmentedBytes { param($v) $v -gt 0 } 'Heap size must include free space left by the freed arrays.'
    Test-Close fragmentation_close $std.FragmentedBytes $sat.FragmentedBytes 'FragmentedBytes after the fragmenting GC.'
    $stdStable = (Get-AnyRecord $standard 'stable').HeapSizeBytes
    $satStable = (Get-AnyRecord $satori 'stable').HeapSizeBytes
    Test-Both retained_bound closeness $stdStable $satStable { param($v) $v -ge $retainedLowerBound } `
        "HeapSizeBytes after a full GC must cover the $retainedLowerBound bytes the workload keeps alive, including the 32 MiB array."
    Test-Close heap_close $stdStable $satStable 'HeapSizeBytes after the stable full GC.'
}

Invoke-Finding F16 {
    foreach ($window in @(@('stable/collect', 'stable', 'held'), @('fragment/collect', 'fragmented', 'stable'))) {
        $std = Get-HeapStatsTiming $standard $window[0] $window[1] $window[2]
        $sat = Get-HeapStatsTiming $satori $window[0] $window[1] $window[2]
        Add-Test "current.$($window[1])" consistency "$($std.EventHeapBytes)/$($std.CurrentHeapBytes)" "$($sat.EventHeapBytes)/$($sat.CurrentHeapBytes)" `
            ($std.Eligible -and $std.EventHeapBytes -eq $std.CurrentHeapBytes) ($sat.Eligible -and $sat.EventHeapBytes -eq $sat.CurrentHeapBytes) `
            'HeapStats TotalHeapSize must equal GetGCMemoryInfo HeapSizeBytes for the same, single collection.'
    }
}

Invoke-Finding F17 {
    $std = Get-SuspendCountOffsets $standard
    $sat = Get-SuspendCountOffsets $satori
    Add-Test suspend_count exact ($std -join ',') ($sat -join ',') ($std.Count -eq 1) ($sat.Count -eq 1 -and $sat[0] -eq $std[0]) `
        'SuspendEEStart Count must relate to the following GCStart Count the same way as in the standard GC.'
}

Invoke-Finding F18 {
    $stdBackground = Get-Record $standard 'background' 'Background'
    $satBackground = Get-Record $satori 'background' 'Background'
    $backgroundStarts = { param($capture) @((Get-WindowEvents $capture 1 'background/collect' 'background') | Where-Object { $_.Fields.Type -eq 1 }) }
    $matchesStart = { param($capture, $record) $starts = @(& $backgroundStarts $capture); $record.Concurrent -and $starts.Count -gt 0 -and $record.Index -eq $starts[-1].Fields['Count'] }
    Add-Test background_kind exact "Index $($stdBackground.Index), Concurrent $($stdBackground.Concurrent)" "Index $($satBackground.Index), Concurrent $($satBackground.Concurrent)" `
        (& $matchesStart $standard $stdBackground) (& $matchesStart $satori $satBackground) 'GCKind.Background must describe the background GC that just ran.'
    $stdBlocking = Get-Record $standard 'stable' 'FullBlocking'
    $satBlocking = Get-Record $satori 'stable' 'FullBlocking'
    $isBlocking = { param($record) !$record.Concurrent -and $record.Generation -eq 2 -and $record.Index -gt 0 }
    Add-Test full_blocking_kind exact "Gen $($stdBlocking.Generation), Concurrent $($stdBlocking.Concurrent)" "Gen $($satBlocking.Generation), Concurrent $($satBlocking.Concurrent)" `
        (& $isBlocking $stdBlocking) (& $isBlocking $satBlocking) 'GCKind.FullBlocking must describe a blocking gen2 GC.'
    $empty = { param($capture) @((Get-Snapshot $capture 'warmup').Records | Where-Object { $_.Index -eq 0 -and ($_.HeapSizeBytes -ne 0 -or $_.Generation -ne 0) }).Count -eq 0 }
    Test-Both empty_kind exact (& $empty $standard) (& $empty $satori) { param($v) $v } 'A GCKind with no collection yet must return an all-zero record.'
}

Invoke-Finding F19 {
    $stdBlocking = (Get-Record $standard 'stable' 'FullBlocking').PauseTicks
    $satBlocking = (Get-Record $satori 'stable' 'FullBlocking').PauseTicks
    Test-Both blocking_pauses exact ($stdBlocking -join ',') ($satBlocking -join ',') { param($v) $p = $v -split ','; [long]$p[0] -gt 0 -and [long]$p[1] -eq 0 } `
        'A blocking GC must report its single pause in PauseDurations[0].'
    $stdBackground = (Get-Record $standard 'background' 'Background').PauseTicks
    $satBackground = (Get-Record $satori 'background' 'Background').PauseTicks
    Test-Both background_pauses exact ($stdBackground -join ',') ($satBackground -join ',') { param($v) [long]($v -split ',')[0] -gt 0 } `
        'A background GC must report its initial pause in PauseDurations[0].'
}

Invoke-Finding F20 {
    $growth = { param($capture) $capture.HeapGrowth.HeapAfter - $capture.HeapGrowth.HeapBefore }
    $retained = $standard.HeapGrowth.RetainedBytes
    Test-Both heap_growth consistency (& $growth $standard) (& $growth $satori) { param($v) $v -ge 0.5 * $retained } `
        "GC.GetTotalMemory must grow by at least half of the $retained bytes retained after the last GC."
}

Invoke-Finding F21 {
    foreach ($phase in 'stable', 'fragmented', 'released') {
        $std = Get-AnyRecord $standard $phase
        $sat = Get-AnyRecord $satori $phase
        Add-Test "committed.$phase" consistency "$($std.TotalCommittedBytes)/$($std.HeapSizeBytes)" "$($sat.TotalCommittedBytes)/$($sat.HeapSizeBytes)" `
            ($std.TotalCommittedBytes -ge $std.HeapSizeBytes) ($sat.TotalCommittedBytes -ge $sat.HeapSizeBytes) 'Committed bytes must be at least the heap size.'
    }
}

Invoke-Finding F22 {
    $kinds = { param($capture) @((Get-WindowEvents $capture 10 'alloctick/start' 'alloctick/end') | ForEach-Object { $_.Fields.AllocationKind }) }
    $std = & $kinds $standard; $sat = & $kinds $satori
    $small = { param($values) $values.Count -gt 0 -and @($values | Where-Object { $_ -ne 0 }).Count -eq 0 }
    Add-Test allocation_kind exact (($std | Sort-Object -Unique) -join ',') (($sat | Sort-Object -Unique) -join ',') (& $small $std) (& $small $sat) `
        'AllocationTick for 48 KiB arrays must report AllocationKind 0 (Small).'
}

Invoke-Finding C1 {
    $evidence = { param($capture)
        $delta = (Get-Snapshot $capture 'pressure').Counts[0] - $capture.PreciseQueryCountsAfter[0]
        [ordered]@{ Delta = $delta; Starts = (Get-WindowEvents $capture 1 'precise/end' 'pressure').Count }
    }
    $std = & $evidence $standard; $sat = & $evidence $satori
    Add-Test gen0_count consistency "$($std.Delta)/$($std.Starts)" "$($sat.Delta)/$($sat.Starts)" ($std.Delta -eq $std.Starts) ($sat.Delta -eq $sat.Starts) `
        'GC.CollectionCount(0) must increase by the number of GCStart events (thread-local collections must not count).'
}

Invoke-Finding M1 {
    $ratio = { param($g) ($g.ImpreciseAllocatedAfter - $g.AllocatedBefore) / ($g.PreciseAllocatedAfter - $g.AllocatedBefore) }
    Test-Both imprecise_allocated consistency (& $ratio $standard.HeapGrowth) (& $ratio $satori.HeapGrowth) { param($v) [math]::Abs($v - 1) -le $closeTolerance } `
        'GetTotalAllocatedBytes(precise: false) must be within 25% of the precise value after 2 MiB of allocations.'
}

Invoke-Finding M4 {
    Test-Both no_gc_region exact $standard.NoGCRegion $satori.NoGCRegion { param($v) $v -eq 'True' } 'GC.TryStartNoGCRegion(1 MB) must succeed.'
    Test-Both full_gc_notification exact $standard.FullGCNotification $satori.FullGCNotification { param($v) $v -eq 'True' } 'GC.RegisterForFullGCNotification must be supported.'
}

Invoke-Finding M7 {
    $std = (Get-AnyRecord $standard 'stable').TotalAvailableMemoryBytes
    $sat = (Get-AnyRecord $satori 'stable').TotalAvailableMemoryBytes
    Test-Close total_available $std $sat 'TotalAvailableMemoryBytes on the same machine.'
    $stdLoad = (Get-AnyRecord $standard 'stable').HighMemoryLoadThresholdBytes
    $satLoad = (Get-AnyRecord $satori 'stable').HighMemoryLoadThresholdBytes
    Test-Close high_memory_threshold $stdLoad $satLoad 'HighMemoryLoadThresholdBytes on the same machine.'
}

Invoke-Finding M8 {
    Test-Both server_gc exact $standard.ServerGC $satori.ServerGC { param($v) $v -eq $false } 'DOTNET_gcServer=0, so GCSettings.IsServerGC must be false.'
}

# Generic presence: everything the standard GC emits in this run must also come from Satori.
Invoke-Finding P {
    $ids = @($standard.Events | Where-Object Provider -ne $phaseProvider | ForEach-Object { "$($_.Provider)|$($_.Id)" } | Sort-Object -Unique)
    foreach ($key in $ids) {
        $provider, $id = $key -split '\|'
        $short = if ($provider -eq $rundownProvider) { 'rundown' } else { 'runtime' }
        Test-Present "event.$short.$id" ([int]$id) $provider
    }
    foreach ($name in @($standard.Counters | ForEach-Object Name | Sort-Object -Unique)) {
        $stdValues = Get-CounterValues $standard $name
        $satValues = Get-CounterValues $satori $name
        Add-Test "counter.$name" presence $stdValues.Count $satValues.Count ($stdValues.Count -gt 0) ($satValues.Count -gt 0) 'Satori must publish every System.Runtime counter.'
    }
    foreach ($name in @($standard.Meters | ForEach-Object Name | Sort-Object -Unique)) {
        $stdCount = @($standard.Meters | Where-Object Name -eq $name).Count
        $satCount = @($satori.Meters | Where-Object Name -eq $name).Count
        Add-Test "meter.$name" presence $stdCount $satCount ($stdCount -gt 0) ($satCount -gt 0) 'Satori must publish every System.Runtime Meter instrument.'
    }
}

$notCovered = @(
    [ordered]@{ Finding = 'F23'; Reason = 'Needs an ETW session with client sequence numbers; EventPipe does not expose them.' },
    [ordered]@{ Finding = 'F24'; Reason = 'Needs a native profiler (ICorProfiler) attached to the process.' },
    [ordered]@{ Finding = 'F25'; Reason = 'Frozen segments only show up in a heap dump or diagnostic heap walk.' },
    [ordered]@{ Finding = 'M2'; Reason = 'Naming difference with no observable runtime value.' },
    [ordered]@{ Finding = 'M3'; Reason = 'Whether a concurrent GC is in progress cannot be read from managed code.' },
    [ordered]@{ Finding = 'M5'; Reason = 'GetPromotedBytes is internal and has no public or counter surface.' },
    [ordered]@{ Finding = 'M6'; Reason = 'Requires a native hosting or GC API that the test cannot call.' }
) | Where-Object { !$Finding -or $_.Finding -in $Finding }

if ($results.Count -eq 0 -and @($notCovered).Count -eq 0) { throw "No finding matches -Finding $($Finding -join ', ')." }

$results | Select-Object Test, Level, Result, @{ n = 'Standard'; e = { Format-Value $_.Standard } }, @{ n = 'Satori'; e = { Format-Value $_.Satori } } |
    Format-Table -AutoSize | Out-String -Width 220 | Write-Host
$rollup = foreach ($group in ($results | Group-Object Finding)) {
    $statuses = @($group.Group.Result)
    [pscustomobject][ordered]@{
        Finding = $group.Name
        Result = if ('FAIL' -in $statuses) { 'FAIL' } elseif ('INVALID' -in $statuses) { 'INVALID' } else { 'PASS' }
        Passed = @($statuses | Where-Object { $_ -eq 'PASS' }).Count; Total = $statuses.Count
    }
}
$rollup | Format-Table -AutoSize | Out-String | Write-Host
foreach ($item in $notCovered) { Write-Host "$($item.Finding): NOT COVERED - $($item.Reason)" }

$report = [ordered]@{
    SchemaVersion = 2; StandardCapture = (Resolve-Path $StandardCapture).Path; SatoriCapture = (Resolve-Path $SatoriCapture).Path
    BinaryHashes = $provenance; CloseTolerance = $closeTolerance; Findings = $rollup; Tests = $results; NotCovered = $notCovered
    RuntimeSettings = @{ Standard = @{ ServerGC = $standard.ServerGC; LatencyMode = $standard.LatencyMode }
        Satori = @{ ServerGC = $satori.ServerGC; LatencyMode = $satori.LatencyMode } }
    EventFields = @{ Standard = @(Get-FieldSummary $standard); Satori = @(Get-FieldSummary $satori) }
    Counters = @{ Standard = $standard.Counters; Satori = $satori.Counters }
    Meters = @{ Standard = $standard.Meters; Satori = $satori.Meters }
    Snapshots = @{ Standard = $standard.Snapshots; Satori = $satori.Snapshots }
}
$report | ConvertTo-Json -Depth 30 | Set-Content (Join-Path $OutputDirectory 'comparison.json')
$failed = @($rollup | Where-Object Result -ne 'PASS').Count
Write-Host "$(@($rollup).Count - $failed) of $(@($rollup).Count) findings pass. Details: $OutputDirectory"
exit $(if ($failed -gt 0) { 1 } else { 0 })
