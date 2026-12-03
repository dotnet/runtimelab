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
payloads, measurement units/tags and snapshots.

The comparison is a parity suite. Each audit finding (F1-F25, C1, M*) is a group
of named sub-tests, such as `F3.promoted` or `F6.fragmented`. A finding passes
only if all its sub-tests pass. A sub-test uses one check level:

- presence: Satori emits every event, field, counter and API value the standard GC emits.
- exact: values fixed by settings or the workload, such as the LOH threshold or the GC reason for `GC.Collect`.
- consistency: Satori's values agree with each other, such as promoted bytes not exceeding the heap size.
- closeness: workload-driven sizes are within ±25% of the standard GC.
- policy: counts, budgets and pause times are present, non-zero and sensible.

The standard GC is the control. If it does not meet a sub-test's rule, the result
is INVALID instead of PASS or FAIL. Findings that cannot be probed are listed as
NOT COVERED with a reason. There is no list of expected failures: until Satori
reaches parity, its findings fail. The runner exits non-zero if any sub-test fails
or is INVALID, and also if a capture is incomplete or inconsistent.

`comparison.json` and the console list each sub-test with both values, followed
by a per-finding summary. Use `-Finding F3` (or a list, such as `-Finding F3,F6`)
to run only those groups.

To recompare saved captures, replace the three runtime/test path arguments with
`-StandardCapture <standard.json> -SatoriCapture <satori.json>`.
## Subdirectory layout

| Directory | Contents |
|-----------|----------|
| `common/` | Shared infrastructure (`IpcTraceTest`, `DiagnosticsClient`, helpers) |
| `eventsvalidation/` | Tests that validate specific event types and payloads |
| `providervalidation/` | Tests that validate provider registration and event counts |
| `rundownvalidation/` | Tests for rundown event correctness |
| `config/`, `diagnosticport/`, `reverse*/` | Diagnostic port and configuration tests |
