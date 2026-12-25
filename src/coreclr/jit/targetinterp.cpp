// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "jitpch.h"
#ifdef _MSC_VER
#pragma hdrstop
#endif

#include "interpmethod.h"

const char*            Target::g_tgtCPUName           = "interp";
const Target::ArgOrder Target::g_tgtArgOrder          = ARG_ORDER_R2L;
const Target::ArgOrder Target::g_tgtUnmanagedArgOrder = ARG_ORDER_R2L;

//-----------------------------------------------------------------------------
// InterpClassifier:
//   Construct a new instance of the interpreter ABI classifier.
//
// Parameters:
//   info - Info about the method being classified.
//
InterpClassifier::InterpClassifier(const ClassifierInfo& info)
{
}

//-----------------------------------------------------------------------------
// ArgAlignment:
//   Get the alignment of an argument on the interpreter stack.
//
// Parameters:
//   comp         - Compiler instance
//   structLayout - The layout of a struct, or nullptr for a primitive type
//
// Returns:
//   INTERP_STACK_SLOT_SIZE or INTERP_STACK_ALIGNMENT, as InterpCompiler::GetInterpTypeStackSize.
//
unsigned InterpClassifier::ArgAlignment(Compiler* comp, ClassLayout* structLayout)
{
    if ((structLayout != nullptr) && (structLayout->GetSize() > INTERP_STACK_SLOT_SIZE) &&
        (comp->info.compCompHnd->getClassAlignmentRequirement(structLayout->GetClassHandle(), false) >
         INTERP_STACK_SLOT_SIZE))
    {
        return INTERP_STACK_ALIGNMENT;
    }
    return INTERP_STACK_SLOT_SIZE;
}

//-----------------------------------------------------------------------------
// PlaceArg:
//   Find the place of the next argument on the interpreter stack. This must match how the interpreter lays out
//   arguments, which are passed by value and in order.
//
// Parameters:
//   comp         - Compiler instance
//   nextOffset   - [in, out] The end of the arguments so far
//   structLayout - The layout of a struct, or nullptr for a primitive type
//
// Returns:
//   The offset of the argument.
//
unsigned InterpClassifier::PlaceArg(Compiler* comp, unsigned* nextOffset, ClassLayout* structLayout)
{
    unsigned size   = (structLayout != nullptr) ? structLayout->GetSize() : INTERP_STACK_SLOT_SIZE;
    unsigned offset = roundUp(*nextOffset, ArgAlignment(comp, structLayout));
    *nextOffset     = offset + roundUp(size, INTERP_STACK_SLOT_SIZE);
    return offset;
}

//-----------------------------------------------------------------------------
// Classify:
//   Classify a parameter for the interpreter calling convention.
//
// Parameters:
//   comp           - Compiler instance
//   type           - The type of the parameter
//   structLayout   - The layout of the struct. Expected to be non-null if
//                    varTypeIsStruct(type) is true.
//   wellKnownParam - Well known type of the parameter (if it may affect its ABI classification)
//
// Returns:
//   Classification information for the parameter.
//
ABIPassingInformation InterpClassifier::Classify(Compiler*    comp,
                                                 var_types    type,
                                                 ClassLayout* structLayout,
                                                 WellKnownArg wellKnownParam)
{
    unsigned size = varTypeIsStruct(type) ? structLayout->GetSize() : genTypeSize(type);

    unsigned          offset = PlaceArg(comp, &m_stackArgSize, varTypeIsStruct(type) ? structLayout : nullptr);
    ABIPassingSegment seg    = ABIPassingSegment::OnStack(offset, 0, size);
    return ABIPassingInformation::FromSegmentByValue(comp, seg);
}
