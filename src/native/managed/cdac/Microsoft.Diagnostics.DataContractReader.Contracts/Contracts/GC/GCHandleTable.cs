// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;

namespace Microsoft.Diagnostics.DataContractReader.Contracts.GCHelpers;

/// <summary>
/// Reads the GC handle table (gc/handletable*.cpp), which is shared by the GC implementations.
/// The number of handle tables in a bucket depends on the GC and is supplied by the caller.
/// </summary>
internal sealed class GCHandleTable
{
    // Safety caps to limit traversals in case of memory corruption, matching native DAC.
    private const int MaxHandleTableRegions = 8192;
    private const int MaxSegmentListIterations = 65536;

    private enum HandleType_1
    {
        WeakShort = 0,
        WeakLong = 1,
        Strong = 2,
        Pinned = 3,
        RefCounted = 5,
        Dependent = 6,
        WeakInteriorPointer = 10,
        CrossReference = 11
    }

    private readonly Target _target;
    private readonly uint _handlesPerBlock;
    private readonly byte _blockInvalid;
    private readonly TargetPointer _debugDestroyedHandleValue;
    private readonly uint _handleMaxInternalTypes;
    private readonly uint _handleSegmentSize;

    public GCHandleTable(Target target)
    {
        _target = target;
        _handlesPerBlock = target.ReadGlobal<uint>(Constants.Globals.HandlesPerBlock);
        _blockInvalid = target.ReadGlobal<byte>(Constants.Globals.BlockInvalid);
        _debugDestroyedHandleValue = target.ReadGlobalPointer(Constants.Globals.DebugDestroyedHandleValue);
        _handleMaxInternalTypes = target.ReadGlobal<uint>(Constants.Globals.HandleMaxInternalTypes);
        _handleSegmentSize = target.ReadGlobal<uint>(Constants.Globals.HandleSegmentSize);
    }

    public List<HandleData> GetHandles(HandleType[] types, uint tableCount)
    {
        List<HandleType> typesList = types.ToList();
        typesList.Sort();
        List<HandleData> handles = new();
        TargetPointer handleTableMap = _target.ReadGlobalPointer(Constants.Globals.HandleTableMap);
        while (handleTableMap != TargetPointer.Null)
        {
            Data.HandleTableMap handleTableData = _target.ProcessedData.GetOrAdd<Data.HandleTableMap>(handleTableMap);
            foreach (TargetPointer bucketPtr in handleTableData.BucketsPtr)
            {
                if (bucketPtr == TargetPointer.Null)
                    continue;

                Data.HandleTableBucket bucket = _target.ProcessedData.GetOrAdd<Data.HandleTableBucket>(bucketPtr);
                for (uint j = 0; j < tableCount; j++)
                {
                    TargetPointer handleTablePtr = _target.ReadPointer(bucket.Table + (ulong)(j * _target.PointerSize));
                    if (handleTablePtr == TargetPointer.Null)
                        continue;

                    Data.HandleTable handleTable = _target.ProcessedData.GetOrAdd<Data.HandleTable>(handleTablePtr);
                    if (handleTable.SegmentList == TargetPointer.Null)
                        continue;
                    foreach (HandleType type in typesList)
                    {
                        TargetPointer segmentPtr = handleTable.SegmentList;
                        do
                        {
                            Data.TableSegment tableSegment = _target.ProcessedData.GetOrAdd<Data.TableSegment>(segmentPtr);
                            segmentPtr = tableSegment.NextSegment;
                            GetHandlesForSegment(tableSegment, type, handles);
                        } while (segmentPtr != TargetPointer.Null);
                    }
                }
            }
            handleTableMap = handleTableData.Next;
        }
        return handles;
    }

    public HandleType[] GetSupportedHandleTypes()
    {
        List<HandleType> supportedTypes =
        [
            HandleType.WeakShort,
            HandleType.WeakLong,
            HandleType.Strong,
            HandleType.Pinned,
            HandleType.Dependent,
            HandleType.WeakInteriorPointer
        ];
        IFeatureFlags featureFlags = _target.Contracts.FeatureFlags;
        if (featureFlags.IsEnabled(RuntimeFeature.COMInterop) || featureFlags.IsEnabled(RuntimeFeature.ComWrappers) || featureFlags.IsEnabled(RuntimeFeature.ObjCMarshal))
        {
            supportedTypes.Add(HandleType.RefCounted);
        }
        if (featureFlags.IsEnabled(RuntimeFeature.JavaMarshal))
        {
            supportedTypes.Add(HandleType.CrossReference);
        }
        return supportedTypes.ToArray();
    }

    public HandleType[] GetHandleTypes(uint[] types)
    {
        List<HandleType> handleTypes = new();
        foreach (uint type in types)
        {
            if (type >= _handleMaxInternalTypes)
                continue;

            HandleType? mappedType = type switch
            {
                (uint)HandleType_1.WeakShort => HandleType.WeakShort,
                (uint)HandleType_1.WeakLong => HandleType.WeakLong,
                (uint)HandleType_1.Strong => HandleType.Strong,
                (uint)HandleType_1.Pinned => HandleType.Pinned,
                (uint)HandleType_1.RefCounted => HandleType.RefCounted,
                (uint)HandleType_1.Dependent => HandleType.Dependent,
                (uint)HandleType_1.WeakInteriorPointer => HandleType.WeakInteriorPointer,
                (uint)HandleType_1.CrossReference => HandleType.CrossReference,
                _ => null,
            };

            if (mappedType is HandleType concreteType)
            {
                handleTypes.Add(concreteType);
            }
        }
        return handleTypes.ToArray();
    }

    private static uint GetInternalHandleType(HandleType type)
    {
        return type switch
        {
            HandleType.WeakShort => (uint)HandleType_1.WeakShort,
            HandleType.WeakLong => (uint)HandleType_1.WeakLong,
            HandleType.Strong => (uint)HandleType_1.Strong,
            HandleType.Pinned => (uint)HandleType_1.Pinned,
            HandleType.Dependent => (uint)HandleType_1.Dependent,
            HandleType.WeakInteriorPointer => (uint)HandleType_1.WeakInteriorPointer,
            HandleType.RefCounted => (uint)HandleType_1.RefCounted,
            HandleType.CrossReference => (uint)HandleType_1.CrossReference,
            _ => throw new ArgumentOutOfRangeException(nameof(type), type, null)
        };
    }

    private void GetHandlesForSegment(Data.TableSegment tableSegment, HandleType type, List<HandleData> handles)
    {
        Debug.Assert(GetInternalHandleType(type) < _handleMaxInternalTypes);
        byte uBlock = tableSegment.RgTail[(int)GetInternalHandleType(type)];
        if (uBlock == _blockInvalid)
            return;
        uBlock = tableSegment.RgAllocation[uBlock];
        byte uHead = uBlock;
        // for each block in the segment for the given handle type
        do
        {
            GetHandlesForBlock(tableSegment, uBlock, type, handles);
            uBlock = tableSegment.RgAllocation[uBlock];
        } while (uBlock != uHead);
    }

    private void GetHandlesForBlock(Data.TableSegment tableSegment, byte uBlock, HandleType type, List<HandleData> handles)
    {
        for (uint k = 0; k < _handlesPerBlock; k++)
        {
            uint offset = uBlock * _handlesPerBlock + k;
            TargetPointer handleAddress = tableSegment.RgValue + offset * (uint)_target.PointerSize;
            TargetPointer handle = _target.ReadPointer(handleAddress);
            if (handle == TargetPointer.Null || handle == _debugDestroyedHandleValue)
                continue;
            handles.Add(CreateHandleData(handleAddress, uBlock, k, tableSegment, type));
        }
    }

    private static bool IsStrongReference(HandleType type) => type == HandleType.Strong || type == HandleType.Pinned;
    private static bool HasSecondary(HandleType type) => type == HandleType.Dependent || type == HandleType.WeakInteriorPointer || type == HandleType.CrossReference;
    private static bool IsRefCounted(HandleType type) => type == HandleType.RefCounted;

    private HandleData CreateHandleData(TargetPointer handleAddress, byte uBlock, uint intraBlockIndex, Data.TableSegment tableSegment, HandleType type)
    {
        HandleData handleData = default;
        handleData.Handle = handleAddress;
        handleData.Type = GetInternalHandleType(type);
        handleData.StrongReference = IsStrongReference(type);
        if (HasSecondary(type))
        {
            byte blockIndex = tableSegment.RgUserData[uBlock];
            if (blockIndex == _blockInvalid)
                handleData.Secondary = 0;
            else
            {
                uint offset = blockIndex * _handlesPerBlock + intraBlockIndex;
                handleData.Secondary = _target.ReadPointer(tableSegment.RgValue + offset * (uint)_target.PointerSize);
            }
        }
        else
        {
            handleData.Secondary = 0;
        }

        if (_target.Contracts.FeatureFlags.IsEnabled(RuntimeFeature.COMInterop) && IsRefCounted(type))
        {
            IObject obj = _target.Contracts.Object;
            TargetPointer handle = _target.ReadPointer(handleAddress);
            obj.GetBuiltInComData(handle, out _, out TargetPointer ccw, out _);
            if (ccw != TargetPointer.Null)
            {
                IBuiltInCOM builtInCOM = _target.Contracts.BuiltInCOM;
                SimpleComCallWrapperData sccwData = builtInCOM.GetSimpleComCallWrapperData(ccw);
                handleData.RefCount = (uint)sccwData.RefCount;
                handleData.StrongReference = handleData.StrongReference || (handleData.RefCount > 0 && !sccwData.IsHandleWeak);
            }
        }

        return handleData;
    }

    public IReadOnlyList<GCMemoryRegionData> GetHandleTableMemoryRegions(uint tableCount)
    {
        List<GCMemoryRegionData> regions = new();
        uint handleSegmentSize = _handleSegmentSize;

        int maxRegions = MaxHandleTableRegions;
        TargetPointer handleTableMap = _target.ReadGlobalPointer(Constants.Globals.HandleTableMap);
        while (handleTableMap != TargetPointer.Null && maxRegions > 0)
        {
            Data.HandleTableMap map = _target.ProcessedData.GetOrAdd<Data.HandleTableMap>(handleTableMap);
            foreach (TargetPointer bucketPtr in map.BucketsPtr)
            {
                if (bucketPtr == TargetPointer.Null)
                    continue;

                Data.HandleTableBucket bucket = _target.ProcessedData.GetOrAdd<Data.HandleTableBucket>(bucketPtr);
                for (uint j = 0; j < tableCount; j++)
                {
                    TargetPointer handleTablePtr = _target.ReadPointer(bucket.Table + (ulong)(j * _target.PointerSize));
                    if (handleTablePtr == TargetPointer.Null)
                        continue;

                    Data.HandleTable handleTable = _target.ProcessedData.GetOrAdd<Data.HandleTable>(handleTablePtr);
                    if (handleTable.SegmentList == TargetPointer.Null)
                        continue;

                    TargetPointer segmentPtr = handleTable.SegmentList;
                    TargetPointer firstSegment = segmentPtr;
                    int segmentIterations = MaxSegmentListIterations;
                    do
                    {
                        Data.TableSegment segment = _target.ProcessedData.GetOrAdd<Data.TableSegment>(segmentPtr);
                        regions.Add(new GCMemoryRegionData
                        {
                            Start = segmentPtr,
                            Size = handleSegmentSize,
                            Heap = (int)j,
                        });
                        segmentPtr = segment.NextSegment;
                    } while (segmentPtr != TargetPointer.Null && segmentPtr != firstSegment && --segmentIterations > 0);
                }
            }
            handleTableMap = map.Next;
            maxRegions--;
        }

        return regions;
    }

    public TargetNUInt GetHandleExtraInfo(TargetPointer handle)
    {
        // Compute the segment base address by aligning the handle address down to the segment size.
        // Segments are always allocated aligned to HandleSegmentSize.
        ulong segmentMask = ~((ulong)_handleSegmentSize - 1);
        TargetPointer segmentBase = handle & segmentMask;

        Data.TableSegment tableSegment = _target.ProcessedData.GetOrAdd<Data.TableSegment>(segmentBase);

        // The RgValue offset within the segment equals the header size.
        uint rgValueOffset = (uint)Data.TableSegment.GetRgValueOffset(_target);

        // Compute the handle index within the segment's value area.
        uint handleIndex = (uint)((ulong)(handle - segmentBase) - rgValueOffset) / (uint)_target.PointerSize;

        uint block = handleIndex / _handlesPerBlock;
        uint intraBlockIndex = handleIndex % _handlesPerBlock;

        byte userDataBlock = tableSegment.RgUserData[block];
        if (userDataBlock == _blockInvalid)
            return new TargetNUInt(0);

        uint offset = userDataBlock * _handlesPerBlock + intraBlockIndex;
        TargetPointer extraInfoAddress = tableSegment.RgValue + offset * (uint)_target.PointerSize;

        return _target.ReadNUInt(extraInfoAddress);
    }
}
