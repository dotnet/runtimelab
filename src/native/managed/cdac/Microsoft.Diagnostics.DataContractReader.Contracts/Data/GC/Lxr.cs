// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace Microsoft.Diagnostics.DataContractReader.Data;

[CdacType(nameof(DataType.LxrHeap))]
internal sealed partial class LxrHeap : IData<LxrHeap>
{
    [FieldAddress] public partial TargetPointer Engine { get; }
    [Field] public partial byte InGC { get; }
    [FieldAddress] public partial TargetPointer FinalizerRegistry { get; }
    [FieldAddress] public partial TargetPointer OutOfMemoryInfo { get; }
    [FieldAddress] public partial TargetPointer FrozenSegments { get; }
}

[CdacType(nameof(DataType.LxrFrozenSegment))]
internal sealed partial class LxrFrozenSegment : IData<LxrFrozenSegment>
{
    [Field] public partial byte State { get; }
    [Field] public partial TargetPointer Start { get; }
    [Field] public partial TargetPointer Allocated { get; }
    [Field] public partial TargetPointer Committed { get; }
}

[CdacType(nameof(DataType.LxrOutOfMemoryInfo))]
internal sealed partial class LxrOutOfMemoryInfo : IData<LxrOutOfMemoryInfo>
{
    [Field] public partial uint Sequence { get; }
    [Field] public partial uint Reason { get; }
    [Field] public partial uint Flags { get; }
    [Field] public partial uint DetailCount { get; }
    [Field] public partial ulong RequestedSize { get; }
    [Field] public partial ulong GcCount { get; }
    [FieldAddress] public partial TargetPointer Details { get; }
}

[CdacType(nameof(DataType.LxrFinalizerRegistry))]
internal sealed partial class LxrFinalizerRegistry : IData<LxrFinalizerRegistry>
{
    [FieldAddress] public partial TargetPointer New { get; }
    [FieldAddress] public partial TargetPointer Released { get; }
    [FieldAddress] public partial TargetPointer Entries { get; }
    [FieldAddress] public partial TargetPointer Ready { get; }
    [FieldAddress] public partial TargetPointer ReadyHead { get; }
}

[CdacType(nameof(DataType.LxrAppendList))]
internal sealed partial class LxrAppendList : IData<LxrAppendList>
{
    [Field] public partial TargetPointer Head { get; }
    [Field] public partial TargetNUInt Chunks { get; }
}

[CdacType(nameof(DataType.LxrAppendChunk))]
internal sealed partial class LxrAppendChunk : IData<LxrAppendChunk>
{
    [Field] public partial TargetPointer Next { get; }
    [Field] public partial TargetNUInt Count { get; }
    [FieldAddress] public partial TargetPointer Entries { get; }
}

[CdacType(nameof(DataType.LxrWordArray))]
internal sealed partial class LxrWordArray : IData<LxrWordArray>
{
    [Field] public partial TargetPointer Data { get; }
    [Field] public partial TargetNUInt Size { get; }
    [Field] public partial TargetNUInt Capacity { get; }
}

[CdacType(nameof(DataType.LxrEngine))]
internal sealed partial class LxrEngine : IData<LxrEngine>
{
    [Field] public partial TargetPointer Arena { get; }
    [Field] public partial TargetNUInt ImmixCapacity { get; }
    [Field] public partial byte Phase { get; }
    [FieldAddress] public partial TargetPointer Counts { get; }
    [FieldAddress] public partial TargetPointer Starts { get; }
    [Field] public partial TargetPointer PinnedCursor { get; }
    [Field] public partial TargetPointer PinnedStart { get; }
    [Field] public partial TargetPointer Mutators { get; }
    [Field] public partial TargetNUInt MutatorCount { get; }
    [Field] public partial uint ForwardingMask { get; }
    [FieldAddress] public partial TargetPointer YoungSpans { get; }
    [FieldAddress] public partial TargetPointer DetachedSpans { get; }
    [Field] public partial TargetPointer LargeSpans { get; }
}

[CdacType(nameof(DataType.LxrMetadata))]
internal sealed partial class LxrMetadata : IData<LxrMetadata>
{
    [Field] public partial TargetPointer Base { get; }
    [Field] public partial byte LogBytes { get; }
    [Field] public partial byte LogBits { get; }
}

[CdacType(nameof(DataType.LxrMutator))]
internal sealed partial class LxrMutator : IData<LxrMutator>
{
    [Field] public partial byte State { get; }
    [Field] public partial TargetPointer Context { get; }
    [Field] public partial TargetPointer SpanStart { get; }
    [Field] public partial TargetPointer PublishedLimit { get; }
    [Field] public partial TargetPointer Cursor { get; }
    [Field] public partial TargetPointer OverflowStart { get; }
    [Field] public partial TargetPointer OverflowCursor { get; }
    [FieldAddress] public partial TargetPointer Spans { get; }
}

[CdacType(nameof(DataType.LxrSpanList))]
internal sealed partial class LxrSpanList : IData<LxrSpanList>
{
    [Field] public partial TargetPointer Data { get; }
    [Field] public partial TargetNUInt Count { get; }
}

[CdacType(nameof(DataType.LxrSpan))]
internal sealed partial class LxrSpan : IData<LxrSpan>
{
    [Field] public partial TargetPointer Start { get; }
    [Field] public partial TargetPointer End { get; }
}

[CdacType(nameof(DataType.LxrLargeSpan))]
internal sealed partial class LxrLargeSpan : IData<LxrLargeSpan>
{
    [Field] public partial uint Version { get; }
    [Field] public partial byte State { get; }
    [Field] public partial TargetPointer Object { get; }
    [Field] public partial TargetNUInt ObjectBytes { get; }
    [Field] public partial TargetPointer PageStart { get; }
    [Field] public partial TargetNUInt PageCount { get; }
    [Field] public partial TargetPointer Next { get; }
}
