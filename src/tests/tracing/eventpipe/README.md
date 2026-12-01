# EventPipe Tests

This directory contains tests for the EventPipe diagnostics subsystem. Most
tests use the shared `IpcTraceTest` infrastructure located in `common/`.

## How the tests work

Each test is a self-contained managed application that:

1. Creates a `DiagnosticsClient` connected to its own process.
2. Starts an EventPipe session with one or more providers.
3. Runs an event-generating action (e.g., GC collections, CPU work, exceptions).
4. Reads the event stream back and validates event counts and/or payloads.
5. Returns exit code **100** on success or a non-zero value on failure.

The orchestration is handled by `IpcTraceTest.RunAndValidateEventCounts()` in
`common/IpcTraceTest.cs`.

## Writing a new test

Use an existing test as a template. `eventsvalidation/GCEvents.cs` and
`GCEvents.csproj` are good starting points.

### Project file

```xml
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <RequiresProcessIsolation>true</RequiresProcessIsolation>
    <TargetFrameworkIdentifier>.NETCoreApp</TargetFrameworkIdentifier>
    <AllowUnsafeBlocks>true</AllowUnsafeBlocks>
    <CLRTestPriority>1</CLRTestPriority>
    <UnloadabilityIncompatible>true</UnloadabilityIncompatible>
    <GCStressIncompatible>true</GCStressIncompatible>
    <JitOptimizationSensitive>true</JitOptimizationSensitive>
  </PropertyGroup>
  <ItemGroup>
    <Compile Include="MyTest.cs" />
    <ProjectReference Include="../common/eventpipe_common.csproj" />
    <ProjectReference Include="../common/Microsoft.Diagnostics.NETCore.Client/Microsoft.Diagnostics.NETCore.Client.csproj" />
    <ProjectReference Include="$(TestLibraryProjectPath)" />
  </ItemGroup>
</Project>
```

### Test structure

```csharp
var providers = new List<EventPipeProvider>()
{
    new EventPipeProvider("Microsoft-DotNETCore-SampleProfiler", EventLevel.Verbose)
};

return IpcTraceTest.RunAndValidateEventCounts(
    expectedEventCounts,
    eventGeneratingAction,
    providers,
    1024,
    optionalTraceValidator);
```

### Accessing event payloads

Register a handler via `source.Dynamic.All` and filter by `ProviderName`:

```csharp
source.Dynamic.All += (eventData) =>
{
    if (eventData.ProviderName != "Microsoft-DotNETCore-SampleProfiler")
        return;

    // Read the raw payload bytes (works for all events):
    Span<byte> data = eventData.EventData().AsSpan();
    uint value = BitConverter.ToUInt32(data.Slice(0, 4));

    // Or use named fields (only for events with well-known TraceEvent schemas):
    // object obj = eventData.PayloadByName("fieldName");
};
```

### Validation callback

The optional validator has the signature `Func<EventPipeEventSource, Func<int>>`.
Register event handlers in the outer function, then return an inner `Func<int>`
that checks the collected data and returns `100` (pass) or `-1` (fail).

### Non-lossy (Block) buffering

By default a session drops events when its buffer fills. Passing a `bufferingMode`
of `EventPipeBufferingMode.Block` instead parks the producer until the drain thread
frees capacity, so no events are lost. Pair it with a small `circularBufferMB` to
exercise the parking path and `failOnEventsLost` to assert that nothing was dropped:

```csharp
return IpcTraceTest.RunAndValidateEventCounts(
    expectedEventCounts,
    eventGeneratingAction,
    providers,
    circularBufferMB: 1,
    bufferingMode: EventPipeBufferingMode.Block,
    failOnEventsLost: true);
```

## Common providers

| Provider | Purpose |
|----------|---------|
| `Microsoft-DotNETCore-SampleProfiler` | CPU sampling (ThreadSample events) |
| `Microsoft-Windows-DotNETRuntime` | CLR runtime events (GC, exceptions, JIT, etc.) |
| `Microsoft-Windows-DotNETRuntimeRundown` | Rundown events (method symbols, modules) |

## Comparing standard GC and Satori telemetry

`eventsvalidation/GCTelemetry.csproj` captures GC events, System.Runtime
EventCounters and Meter measurements, and `GC.GetGCMemoryInfo()` snapshots.
Its ordinary test entry point checks capture completeness, not collector parity.
The workload retains small, large, huge and pinned arrays, creates fragmentation,
forces collections, and marks allocation-pressure and precise-allocation-query phases.

On Windows, build CoreCLR and libraries with Satori enabled, generate Core_Root,
then build the managed test:

```powershell
.\build.cmd clr.runtime+clr.jit+clr.hosts+clr.iltools+clr.corelib+clr.nativecorelib+clr.tools+libs -lc Release -rc Checked -cmakeargs "-DCLR_CMAKE_ENABLE_SATORI_GC=ON"
src\tests\build.cmd -GenerateLayoutOnly x64 Checked
src\tests\build.cmd -Test tracing\eventpipe\eventsvalidation\GCTelemetry.csproj x64 Checked -Priority 1 -SkipNative

.\src\tests\tracing\eventpipe\eventsvalidation\Compare-GCTelemetry.ps1 `
    -CoreRoot artifacts\tests\coreclr\windows.x64.Checked\Tests\Core_Root `
    -TestAssembly artifacts\tests\coreclr\windows.x64.Checked\tracing\eventpipe\eventsvalidation\GCTelemetry\GCTelemetry.dll `
    -SatoriPath artifacts\bin\coreclr\windows.x64.Checked\satorigc.dll `
    -OutputDirectory artifacts\gc-telemetry
```

The PowerShell 7 runner starts separate processes using the same runtime, clears
inherited runtime settings, and verifies the loaded Satori module. Each process
has a 180-second limit. Use a new output directory for each run. Captures contain
addresses and local module paths; do not commit them.

`standard.json` and `satori.json` preserve event fields and raw bytes, counter
payloads, measurement units/tags and snapshots. `comparison.json` summarizes
each event field separately and reports probes tied to audit IDs F1-F16 and C1.
Known differences include blank generation data, zero LOH/POH/budget counters,
constant start reasons/types, missing GC history events and stale heap statistics.
These observations do not fail the runner; invalid captures, dropped events,
missing required signals and inconsistent collection timelines do. Fixes should
change the findings, not require adding exceptions to the capture checks.

To recompare saved captures, replace the three runtime/test path arguments with
`-StandardCapture <standard.json> -SatoriCapture <satori.json>`.
Byte counts and timing are not expected to match across collectors. Event absence
is meaningful only when the standard-GC control emits it. Results explicitly leave
unproven memory origins, timing semantics and huge-region attribution inconclusive.
Satori reports server mode even though the runner requests workstation mode for
the standard-GC control; the reported settings are preserved rather than equated.

## Subdirectory layout

| Directory | Contents |
|-----------|----------|
| `common/` | Shared infrastructure (`IpcTraceTest`, `DiagnosticsClient`, helpers) |
| `eventsvalidation/` | Tests that validate specific event types and payloads |
| `providervalidation/` | Tests that validate provider registration and event counts |
| `rundownvalidation/` | Tests for rundown event correctness |
| `config/`, `diagnosticport/`, `reverse*/` | Diagnostic port and configuration tests |
