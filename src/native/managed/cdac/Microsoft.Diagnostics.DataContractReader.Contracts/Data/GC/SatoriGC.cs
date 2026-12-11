// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace Microsoft.Diagnostics.DataContractReader.Data;

[CdacType(nameof(DataType.SatoriGC))]
internal sealed partial class SatoriGC : IData<SatoriGC>
{
    [Field] public partial TargetPointer Heap { get; }
    [Field] public partial TargetPointer FrozenSegments { get; }
}

[CdacType(nameof(DataType.SatoriFrozenSegment))]
internal sealed partial class SatoriFrozenSegment : IData<SatoriFrozenSegment>
{
    [Field] public partial TargetPointer Next { get; }
    [Field] public partial TargetPointer Start { get; }
    [Field] public partial TargetPointer Allocated { get; }
    [Field] public partial TargetPointer Committed { get; }
}
