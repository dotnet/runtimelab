// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace Microsoft.Diagnostics.DataContractReader.Data;

[CdacType(nameof(DataType.SatoriHeap))]
internal sealed partial class SatoriHeap : IData<SatoriHeap>
{
    [Field] public partial TargetNUInt UsedMapLength { get; }
    [FieldAddress] public partial TargetPointer FinalizationQueue { get; }
    [FieldAddress] public partial TargetPointer OutOfMemoryInfo { get; }
}

[CdacType(nameof(DataType.SatoriOutOfMemoryInfo))]
internal sealed partial class SatoriOutOfMemoryInfo : IData<SatoriOutOfMemoryInfo>
{
    [Field] public partial uint Sequence { get; }
    [Field] public partial uint Reason { get; }
    [Field] public partial uint Flags { get; }
    [Field] public partial uint DetailCount { get; }
    [Field] public partial TargetNUInt RequestedSize { get; }
    [Field] public partial TargetNUInt GcCount { get; }
    [FieldAddress] public partial TargetPointer Details { get; }
}
