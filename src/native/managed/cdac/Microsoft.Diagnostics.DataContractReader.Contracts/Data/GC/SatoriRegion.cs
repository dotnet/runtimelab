// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace Microsoft.Diagnostics.DataContractReader.Data;

[CdacType(nameof(DataType.SatoriRegion))]
internal sealed partial class SatoriRegion : IData<SatoriRegion>
{
    [Field] public partial int Generation { get; }
    [Field] public partial TargetPointer End { get; }
    [Field] public partial TargetPointer AllocStart { get; }
    [Field] public partial TargetPointer AllocEnd { get; }
    [Field] public partial TargetPointer Committed { get; }
    [Field] public partial TargetPointer LocalBitmap { get; }
    [Field] public partial int UnfinishedAllocationCount { get; }
    [Field] public partial TargetPointer FinalizableTrackers { get; }
    [Field] public partial int FinalizableTrackersLock { get; }

    [FieldAddress]
    public partial TargetPointer FirstObject { get; }
}
