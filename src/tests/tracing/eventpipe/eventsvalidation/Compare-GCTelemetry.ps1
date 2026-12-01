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
    [Parameter(Mandatory)][string] $OutputDirectory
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
    if ($capture.SchemaVersion -ne 1 -or $capture.ValidationExitCode -ne 100 -or $capture.EventsLost -ne 0) {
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
        'held', 'stable', 'fragmented', 'pressure', 'released', 'finished') {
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
        'fragment/collect', 'fragmented', 'finished', 'precise/start', 'precise/end', 'pressure/start', 'pressure/end') {
        $null = Get-Phase $capture $name
    }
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

function Add-Observation([string] $Id, [string] $Probe, $Standard, $Satori, [string] $Status, [string] $Limit) {
    $observations.Add([pscustomobject][ordered]@{
        Finding = $Id; Probe = $Probe; Status = $Status
        Standard = $Standard; Satori = $Satori; Limit = $Limit
    })
}

function Get-DifferenceStatus([bool] $Control, [bool] $Difference) {
    if (!$Control) { return 'Inconclusive: control precondition not met' }
    if ($Difference) { return 'Observed audit difference' }
    return 'Audit difference not observed'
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
$observations = [System.Collections.Generic.List[object]]::new()

$stdSettings = (Get-Events $standard 10 $rundownProvider)[0].Fields
$satSettings = (Get-Events $satori 10 $rundownProvider)[0].Fields
Add-Observation F1.origin 'GCSettingsRundown' $stdSettings $satSettings 'Inconclusive: memory origin requires source analysis' `
    'All settings are preserved. Implausible values support a settings bug; plausible values cannot disprove uninitialized memory.'
Add-Observation F1.settings 'LOHThreshold with no GC configuration overrides' $stdSettings.LOHThreshold $satSettings.LOHThreshold `
    (Get-DifferenceStatus ($stdSettings.LOHThreshold -eq 85000) ($satSettings.LOHThreshold -ne 85000)) `
    'The paired runner clears GC configuration. This checks an exposed setting, not the origin of its memory.'

$stdStarts = Get-Events $standard 1
$satStarts = Get-Events $satori 1
$stdReasons = @((Get-WindowEvents $standard 1 'grow/gen2' 'grown/gen2') | ForEach-Object { $_.Fields.Reason } | Sort-Object -Unique)
$satReasons = @((Get-WindowEvents $satori 1 'grow/gen2' 'grown/gen2') | ForEach-Object { $_.Fields.Reason } | Sort-Object -Unique)
Add-Observation F2.reason 'GCStart reasons during a forced non-compacting gen2 collection' $stdReasons $satReasons `
    (Get-DifferenceStatus ($stdReasons -contains 1) ($satReasons.Count -eq 1 -and $satReasons[0] -ne 1)) `
    'Reason 1 is Induced; reason_empty is 3 in gc.h, correcting the audit text that called it 0.'
$stdTypes = @($stdStarts | ForEach-Object { $_.Fields.Type } | Sort-Object -Unique)
$satTypes = @($satStarts | ForEach-Object { $_.Fields.Type } | Sort-Object -Unique)
$satConcurrent = @($satori.Snapshots.Records | Where-Object { $_.Index -gt 0 -and $_.Concurrent }).Count -gt 0
Add-Observation F2.type 'GCStart type values' $stdTypes $satTypes `
    (Get-DifferenceStatus (($stdTypes -contains 1) -and $satConcurrent) ($satTypes.Count -eq 1 -and $satTypes[0] -eq 0)) `
    'Requires background work in the control and a concurrent record in Satori; no concurrent cycle means inconclusive.'

$stdStats = Get-Events $standard 4
$satStats = Get-Events $satori 4
foreach ($field in 'GenerationSize3', 'GenerationSize4', 'PinnedObjectCount', 'GCHandleCount', 'FinalizationPromotedSize') {
    $stdMax = Get-Maximum @($stdStats | ForEach-Object { $_.Fields[$field] })
    $satMax = Get-Maximum @($satStats | ForEach-Object { $_.Fields[$field] })
    Add-Observation "F3.$field" "HeapStats maximum $field" $stdMax $satMax `
        (Get-DifferenceStatus ($stdMax -gt 0) ($satMax -eq 0)) 'Workload retains large/pinned arrays and a pinned handle; finalization is asynchronous.'
}
$stdDistinctPromotion = @($stdStats | Where-Object {
    $_.Fields.GenerationSize2 -gt 0 -and $_.Fields.GenerationSize2 -ne $_.Fields.TotalPromotedSize2
}).Count
$satDistinctPromotion = @($satStats | Where-Object {
    $_.Fields.GenerationSize2 -gt 0 -and $_.Fields.GenerationSize2 -ne $_.Fields.TotalPromotedSize2
}).Count
Add-Observation F3.promotion 'HeapStats gen2 size differs from promoted bytes (event count)' $stdDistinctPromotion $satDistinctPromotion `
    (Get-DifferenceStatus ($stdDistinctPromotion -gt 0) ($satDistinctPromotion -eq 0)) 'Equal bytes in one collection alone do not prove a bug.'
foreach ($name in 'loh-size', 'poh-size', 'gen-0-gc-budget', 'gc-fragmentation') {
    $stdValues = Get-CounterValues $standard $name
    $satValues = Get-CounterValues $satori $name
    $id = switch ($name) { 'gen-0-gc-budget' { 'F5' } 'gc-fragmentation' { 'F6.counter' } default { "F4.$name" } }
    Add-Observation $id "System.Runtime/$name" $stdValues $satValues `
        (Get-DifferenceStatus ((Get-Maximum $stdValues) -gt 0) ((Get-Maximum $satValues) -eq 0)) `
        'Values retain the EventCounter units and sampling intervals in the captures; collector heap classifications can differ.'
}
$stdInfo = Get-AnyRecord $standard 'fragmented'
$satInfo = Get-AnyRecord $satori 'fragmented'
$stdGenerationBytes = ($stdInfo.Generations | Measure-Object SizeAfterBytes -Sum).Sum
$satGenerationBytes = ($satInfo.Generations | Measure-Object SizeAfterBytes -Sum).Sum
Add-Observation F6.generations 'Sum of GenerationInfo sizes after fragmented collection' $stdGenerationBytes $satGenerationBytes `
    (Get-DifferenceStatus ($stdGenerationBytes -gt 0) ($satGenerationBytes -eq 0)) 'Snapshots include all four GCKind queries with collection indices.'
$stdGrown = Get-AnyRecord $standard 'grown/gen2'
$stdHeld = Get-AnyRecord $standard 'held'
$satGrown = Get-AnyRecord $satori 'grown/gen2'
$satHeld = Get-AnyRecord $satori 'held'
Add-Observation F6.mixed 'Committed bytes change without a new collection index' `
    @($stdGrown.Index, $stdHeld.Index, $stdGrown.TotalCommittedBytes, $stdHeld.TotalCommittedBytes) `
    @($satGrown.Index, $satHeld.Index, $satGrown.TotalCommittedBytes, $satHeld.TotalCommittedBytes) `
    (Get-DifferenceStatus ($stdGrown.Index -eq $stdHeld.Index -and $stdGrown.TotalCommittedBytes -eq $stdHeld.TotalCommittedBytes -and
        $satGrown.Index -eq $satHeld.Index) ($satGrown.TotalCommittedBytes -ne $satHeld.TotalCommittedBytes)) `
    'The interval allocates telemetry data but performs no explicit collection; equal indices are required.'
foreach ($name in 'dotnet.gc.last_collection.heap.size', 'dotnet.gc.last_collection.heap.fragmentation.size') {
    $stdValues = @($standard.Meters | Where-Object { $_.Name -eq $name -and $_.Phase -eq 'fragmented' })
    $satValues = @($satori.Meters | Where-Object { $_.Name -eq $name -and $_.Phase -eq 'fragmented' })
    $id = if ($name.EndsWith('fragmentation.size')) { 'F6.fragmentation-meter' } else { 'F6.heap-size-meter' }
    Add-Observation $id $name $stdValues $satValues `
        (Get-DifferenceStatus ((Get-Maximum $stdValues.Value) -gt 0) ((Get-Maximum $satValues.Value) -eq 0)) `
        'Measurements are requested immediately after the corresponding snapshot; compare indices before assuming the same collection.'
}
Add-Observation F7 'time-in-gc samples' (Get-CounterValues $standard 'time-in-gc') (Get-CounterValues $satori 'time-in-gc') `
    'Inconclusive: timing semantics' 'Pause totals, phase times, and samples are captured; this workload does not establish concurrent worker time.'
$stdQuietStarts = (Get-WindowEvents $standard 1 'precise/start' 'precise/end').Count
$satQuietStarts = (Get-WindowEvents $satori 1 'precise/start' 'precise/end').Count
$stdSuspends = (Get-WindowEvents $standard 9 'precise/start' 'precise/end').Count
$satSuspends = (Get-WindowEvents $satori 9 'precise/start' 'precise/end').Count
$quietStatus = 'Inconclusive: collection or unpaired suspension in query window'
if ($stdQuietStarts -eq 0 -and $satQuietStarts -eq 0 -and
    $stdSuspends -eq (Get-WindowEvents $standard 3 'precise/start' 'precise/end').Count -and
    $satSuspends -eq (Get-WindowEvents $satori 3 'precise/start' 'precise/end').Count) {
    $quietStatus = if ($stdSuspends -gt 0 -and $satSuspends -gt 0) { 'Observed in both collectors, not Satori-only' }
        else { Get-DifferenceStatus ($stdSuspends -eq 0) ($satSuspends -gt 0) }
}
Add-Observation F8 'Suspension pairs during 50 precise allocated-byte queries' $stdSuspends $satSuspends $quietStatus `
    'No collection in the window is required. Suspension reasons and query collection-count deltas remain in the captures.'
foreach ($probe in @(
    @{ Id = 'F9'; Event = 23; Name = 'GenerationRange' },
    @{ Id = 'F10.moved'; Event = 22; Name = 'BulkMovedObjectRanges' },
    @{ Id = 'F10.surviving'; Event = 21; Name = 'BulkSurvivingObjectRanges' },
    @{ Id = 'F11.perHeap'; Event = 204; Name = 'PerHeapHistory' },
    @{ Id = 'F11.global'; Event = 205; Name = 'GlobalHeapHistory' },
    @{ Id = 'F12.mark'; Event = 202; Name = 'MarkWithType' },
    @{ Id = 'F12.pin'; Event = 33; Name = 'PinObjectAtGCTime' },
    @{ Id = 'F13.create'; Event = 5; Name = 'CreateSegment' },
    @{ Id = 'F13.free'; Event = 6; Name = 'FreeSegment' },
    @{ Id = 'F14'; Event = 65524; Name = 'CommittedUsage (TraceEvent synthetic ID)' }
)) {
    $stdCount = (Get-Events $standard $probe.Event).Count
    $satCount = (Get-Events $satori $probe.Event).Count
    Add-Observation $probe.Id $probe.Name $stdCount $satCount `
        (Get-DifferenceStatus ($stdCount -gt 0) ($satCount -eq 0)) `
        'GC verbose and survival/movement keywords enabled. Only claims absence for this workload when the control emits the event.'
}
Add-Observation F15.fragmentation 'FragmentedBytes after holes are introduced' $stdInfo.FragmentedBytes $satInfo.FragmentedBytes `
    (Get-DifferenceStatus ($stdInfo.FragmentedBytes -gt 0) ($satInfo.FragmentedBytes -eq 0)) `
    'Does not prove live-only accounting or huge-region omission. Committed minus live is not a fragmentation oracle.'
Add-Observation F15.huge 'Huge-region accounting' (Get-AnyRecord $standard 'held') (Get-AnyRecord $satori 'held') `
    'Inconclusive: requires collector-region attribution' 'A retained 32 MiB array is present; aggregate size mismatches alone do not identify omitted regions.'
foreach ($window in @(
    @{ Begin = 'stable/collect'; End = 'stable'; Previous = 'held' },
    @{ Begin = 'fragment/collect'; End = 'fragmented'; Previous = 'stable' }
)) {
    $stdTiming = Get-HeapStatsTiming $standard $window.Begin $window.End $window.Previous
    $satTiming = Get-HeapStatsTiming $satori $window.Begin $window.End $window.Previous
    Add-Observation "F16.$($window.End)" 'HeapStats match previous rather than current heap size' $stdTiming $satTiming `
        (Get-DifferenceStatus ($stdTiming.Eligible -and $stdTiming.EventHeapBytes -eq $stdTiming.CurrentHeapBytes -and $satTiming.Eligible) `
            ($satTiming.CurrentHeapBytes -ne $satTiming.PreviousHeapBytes -and $satTiming.EventHeapBytes -eq $satTiming.PreviousHeapBytes)) `
        'Requires one collection in the phase, a matching memory-info index, and exact equality with the previous snapshot, not merely a size mismatch.'
}
$countEvidence = foreach ($capture in $standard, $satori) {
    $pressureSnapshot = $capture.Snapshots | Where-Object Phase -eq 'pressure'
    $globalCount = (Get-WindowEvents $capture 1 'precise/end' 'pressure').Count
    $localEvents = Get-WindowEvents $capture 239 'precise/end' 'pressure'
    $delta = $pressureSnapshot.Counts[0] - $capture.PreciseQueryCountsAfter[0]
    [ordered]@{
        Gen0CountDelta = $delta; GlobalStarts = $globalCount; LocalAttempts = $localEvents.Count
        LocalSucceeded = @($localEvents | Where-Object { $_.Fields.Collected }).Count
        CountBeyondGlobalStarts = $delta - $globalCount
    }
}
$localStatus = 'Inconclusive: no exact count attribution in this run'
if ($countEvidence[0].CountBeyondGlobalStarts -eq 0 -and $countEvidence[1].LocalAttempts -gt 0 -and
    $countEvidence[1].CountBeyondGlobalStarts -eq $countEvidence[1].LocalAttempts) {
    $localStatus = 'Observed local attempts included in gen0 count'
}
Add-Observation C1 'Gen0 count delta versus global starts and local attempts' $countEvidence[0] $countEvidence[1] $localStatus `
    'Requires exact count attribution within the marked interval. A collector classification difference is not automatically a defect.'

$report = [ordered]@{
    SchemaVersion = 1; StandardCapture = (Resolve-Path $StandardCapture).Path; SatoriCapture = (Resolve-Path $SatoriCapture).Path
    BinaryHashes = $provenance; Findings = $observations
    RuntimeSettings = @{ Standard = @{ ServerGC = $standard.ServerGC; LatencyMode = $standard.LatencyMode }
        Satori = @{ ServerGC = $satori.ServerGC; LatencyMode = $satori.LatencyMode } }
    EventFields = @{ Standard = @(Get-FieldSummary $standard); Satori = @(Get-FieldSummary $satori) }
    # Counter fields, measurement units/tags and every memory-info field stay paired without claiming equal byte/timing values.
    Counters = @{ Standard = $standard.Counters; Satori = $satori.Counters }
    Meters = @{ Standard = $standard.Meters; Satori = $satori.Meters }
    Snapshots = @{ Standard = $standard.Snapshots; Satori = $satori.Snapshots }
}
$report | ConvertTo-Json -Depth 30 | Set-Content (Join-Path $OutputDirectory 'comparison.json')
$observations | ForEach-Object { Write-Host "$($_.Finding): $($_.Status)" }
Write-Host "Captures and field-level comparison: $OutputDirectory"
