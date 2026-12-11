// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;

using Microsoft.Diagnostics.DataContractReader.Contracts;

namespace Microsoft.Diagnostics.DataContractReader.Legacy;

/// <summary>
/// Implementation of <see cref="ISOSGCHeapWalk"/>, the collector-neutral access to the GC heap.
/// </summary>
/// <remarks>
/// The interface is only exposed (see <see cref="IsGCHeapWalkSupported"/>) when the GC contract describes the
/// heap with ranges, so consumers keep using the ISOSDacInterface GC APIs with the CoreCLR GC.
/// </remarks>
public sealed unsafe partial class SOSDacImpl : ISOSGCHeapWalk
{
    private const int S_GC_FINALIZATION_PARTIAL = 2;

    private bool IsGCHeapWalkSupported()
    {
        try
        {
            return _target.Contracts.GC.GetHeapModel() == GCHeapModel.Ranges;
        }
        catch (System.Exception)
        {
            return false;
        }
    }

    int ISOSGCHeapWalk.GetGCName(uint count, char* name, uint* pNeeded)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (name is null && pNeeded is null)
                throw new ArgumentException();

            string gcName = string.Join(",", _target.Contracts.GC.GetGCIdentifiers());
            OutputBufferHelpers.CopyStringToBuffer(name, count, pNeeded, gcName);
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetHeapInfo(SOSGCHeapInfo* info)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (info is null)
                throw new ArgumentException();

            IGC gc = _target.Contracts.GC;
            info->HeapModel = (uint)gc.GetHeapModel();
            info->MaxGeneration = gc.GetMaxGeneration();
            info->HeapCount = gc.GetGCHeapCount();
            info->StructuresValid = gc.GetGCStructuresValid() ? Interop.BOOL.TRUE : Interop.BOOL.FALSE;
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetHeapRanges(uint count, SOSGCHeapRange* ranges, uint* pNeeded)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (count != 0 && ranges is null)
                throw new ArgumentException();

            List<GCHeapRange> heapRanges = _target.Contracts.GC.EnumerateHeapRanges().ToList();
            if (pNeeded is not null)
                *pNeeded = (uint)heapRanges.Count;

            int copied = (int)Math.Min(count, (uint)heapRanges.Count);
            for (int i = 0; i < copied; i++)
                ranges[i] = ToSOSGCHeapRange(heapRanges[i]);

            if (count != 0 && copied < heapRanges.Count)
                hr = HResults.S_FALSE;
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetHeapRangeObjects(ClrDataAddress rangeStart, ClrDataAddress startAt, uint count, SOSGCHeapObject* objects, uint* pFetched)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (pFetched is null || (count != 0 && objects is null))
                throw new ArgumentException();

            *pFetched = 0;
            IGC gc = _target.Contracts.GC;
            TargetPointer start = rangeStart.ToTargetPointer(_target);
            if (!gc.TryGetHeapRange(start, out GCHeapRange range) || range.Start != start)
                throw new ArgumentException();

            uint fetched = 0;
            bool done = true;
            foreach (GCHeapObject obj in gc.EnumerateObjects(range, startAt.ToTargetPointer(_target)))
            {
                if (fetched == count)
                {
                    done = false;
                    break;
                }

                objects[fetched++] = new SOSGCHeapObject
                {
                    Address = obj.Address.ToClrDataAddress(_target),
                    MethodTable = obj.MethodTable.ToClrDataAddress(_target),
                    Size = obj.Size,
                };

                if (!obj.IsValid)
                    break;
            }

            *pFetched = fetched;
            hr = done ? HResults.S_FALSE : HResults.S_OK;
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetHeapRange(ClrDataAddress address, SOSGCHeapRange* range)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (range is null)
                throw new ArgumentException();

            if (_target.Contracts.GC.TryGetHeapRange(address.ToTargetPointer(_target), out GCHeapRange heapRange))
            {
                *range = ToSOSGCHeapRange(heapRange);
            }
            else
            {
                *range = default;
                hr = HResults.S_FALSE;
            }
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.FindContainingObject(ClrDataAddress address, SOSGCHeapObject* obj)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (obj is null)
                throw new ArgumentException();

            if (_target.Contracts.GC.TryFindContainingObject(address.ToTargetPointer(_target), out GCHeapObject heapObject))
            {
                *obj = new SOSGCHeapObject
                {
                    Address = heapObject.Address.ToClrDataAddress(_target),
                    MethodTable = heapObject.MethodTable.ToClrDataAddress(_target),
                    Size = heapObject.Size,
                };
            }
            else
            {
                *obj = default;
                hr = HResults.S_FALSE;
            }
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetFinalizableObjects(uint startAt, uint count, SOSGCFinalizableObject* objects, uint* pFetched)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (pFetched is null || (count != 0 && objects is null))
                throw new ArgumentException();

            *pFetched = 0;
            GCFinalizationSnapshot snapshot = _target.Contracts.GC.GetFinalizationSnapshot();
            // This request returns snapshot status even when there are no entries.
            if (startAt == uint.MaxValue && count == 0)
                return snapshot.IsComplete ? HResults.S_OK : S_GC_FINALIZATION_PARTIAL;

            IReadOnlyList<GCFinalizableObject> finalizableObjects = snapshot.Objects;
            int start = (int)Math.Min(startAt, (uint)finalizableObjects.Count);
            int copied = (int)Math.Min(count, (uint)(finalizableObjects.Count - start));
            for (int i = 0; i < copied; i++)
            {
                GCFinalizableObject item = finalizableObjects[start + i];
                objects[i] = new SOSGCFinalizableObject
                {
                    Address = item.Address.ToClrDataAddress(_target),
                    RootAddress = item.RootAddress.ToClrDataAddress(_target),
                    Generation = item.Generation,
                    State = (uint)item.State,
                    Flags = (uint)item.Flags,
                };
            }

            *pFetched = (uint)copied;
            hr = start + copied >= finalizableObjects.Count ? HResults.S_FALSE : HResults.S_OK;
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    int ISOSGCHeapWalk.GetOutOfMemoryInfo(SOSGCOutOfMemoryInfo* info)
    {
        using Lock.Scope scope = _apiLock.EnterScope();
        int hr = HResults.S_OK;
        try
        {
            if (info is null)
                throw new ArgumentException();

            *info = default;
            if (!_target.Contracts.GC.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo oomInfo))
            {
                hr = HResults.S_FALSE;
            }
            else
            {
                if (oomInfo.Details.Count > 8)
                    throw new InvalidOperationException("The GC out-of-memory record has too many details.");

                CopyFixedString(info->Reason, 128, oomInfo.Reason);
                info->RequestedSize = oomInfo.RequestedSize;
                info->GCIndex = oomInfo.GCIndex;
                info->Flags = (oomInfo.IsLargeObject ? 1u : 0u) |
                    (oomInfo.IsPinnedObject ? 2u : 0u);
                info->DetailCount = (uint)oomInfo.Details.Count;
                for (int i = 0; i < oomInfo.Details.Count; i++)
                {
                    GCOutOfMemoryDetail detail = oomInfo.Details[i];
                    CopyFixedString(info->DetailNames + i * 64, 64, detail.Name);
                    info->DetailValues[i] = detail.Value;
                }
            }
        }
        catch (System.Exception ex)
        {
            hr = ex.HResult;
        }

        return hr;
    }

    private static void CopyFixedString(char* buffer, int capacity, string value)
    {
        int length = Math.Min(value.Length, capacity - 1);
        value.AsSpan(0, length).CopyTo(new Span<char>(buffer, capacity));
        buffer[length] = '\0';
    }

    private SOSGCHeapRange ToSOSGCHeapRange(GCHeapRange range)
        => new()
        {
            Start = range.Start.ToClrDataAddress(_target),
            End = range.End.ToClrDataAddress(_target),
            Kind = (uint)range.Kind,
            Generation = range.Generation,
            Flags = (uint)range.Flags,
        };
}
