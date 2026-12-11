// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace Microsoft.Diagnostics.DataContractReader.Data;

[CdacType(nameof(DataType.SatoriWorkChunk))]
internal sealed partial class SatoriWorkChunk : IData<SatoriWorkChunk>
{
    [Field] public partial TargetNUInt Top { get; }
    [Field] public partial TargetPointer Next { get; }
    [FieldAddress] public partial TargetPointer Data { get; }
}

[CdacType(nameof(DataType.SatoriFinalizationQueue))]
internal sealed partial class SatoriFinalizationQueue : IData<SatoriFinalizationQueue>
{
    [Field] public partial TargetNUInt Enqueue { get; }
    [Field] public partial TargetNUInt Dequeue { get; }
    [Field] public partial TargetNUInt SizeMask { get; }
    [Field] public partial TargetPointer Data { get; }
}

[CdacType(nameof(DataType.SatoriFinalizationEntry))]
internal sealed partial class SatoriFinalizationEntry : IData<SatoriFinalizationEntry>
{
    [Field] public partial TargetPointer Value { get; }
    [Field] public partial TargetNUInt Version { get; }
}
