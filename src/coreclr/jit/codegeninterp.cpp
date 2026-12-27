// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "jitpch.h"
#ifdef _MSC_VER
#pragma hdrstop
#endif

#include "codegen.h"
#include "codegeninterp.h"
#include "jitstd/algorithm.h"
#include "interpdump.h"

#define INTERPRETER_COMPILER_INTERNAL
#include "interpmethod.h"

struct InterpHelperDataBits
{
    uint32_t addressDataItemIndex : 29;
    uint32_t accessType           : 3;
};

static const char* InterpOperName(genTreeOps oper)
{
    static const char* const names[] = {
#define GTNODE(en, st, cm, ivn, ok) #en,
#include "gtlist.h"
    };
    return names[oper];
}

//------------------------------------------------------------------------
// genInterpCode: Generate interpreter bytecode for the method from rationalized LIR.
//
void Compiler::genInterpCode(void** methodCodePtr, uint32_t* methodCodeSize)
{
    InterpCodeGen codeGen(this);
    codeGen.CompileMethod(methodCodePtr, methodCodeSize);
}

InterpCodeGen::InterpCodeGen(Compiler* compiler)
    : m_compiler(compiler)
    , m_freeTemps{jitstd::vector<int32_t>(compiler->getAllocator(CMK_Codegen)),
                  jitstd::vector<int32_t>(compiler->getAllocator(CMK_Codegen)),
                  jitstd::vector<int32_t>(compiler->getAllocator(CMK_Codegen))}
    , m_structTemps(compiler->getAllocator(CMK_Codegen))
    , m_consts(compiler->getAllocator(CMK_Codegen))
    , m_zeroedSlots(compiler->getAllocator(CMK_Codegen))
    , m_code(compiler->getAllocator(CMK_Codegen))
    , m_dataItems(compiler->getAllocator(CMK_Codegen))
    , m_nodes(compiler->getAllocator(CMK_Codegen))
    , m_relocs(compiler->getAllocator(CMK_Codegen))
    , m_argRanges(compiler->getAllocator(CMK_Codegen))
    , m_ilMappings(compiler->getAllocator(CMK_Codegen))
    , m_toRelease(compiler->getAllocator(CMK_Codegen))
{
    for (int i = 0; i < TK_Count; i++)
    {
        m_tempBase[i] = m_tempMax[i] = m_tempCur[i] = 0;
    }
}

//------------------------------------------------------------------------
// Bailout: Stop generating bytecode for this method. The JIT returns CORJIT_SKIPPED.
//
void InterpCodeGen::Bailout(const char* reason)
{
    JITDUMP("Interpreter codegen bailout: %s\n", reason);
    fatal(CORJIT_SKIPPED);
}

//------------------------------------------------------------------------
// Bytecode buffer
//
void InterpCodeGen::Op(InterpOpcode op)
{
    if (op == INTOP_INVALID)
    {
        Bailout("no opcode");
    }
    JoinLastInstrs();
    m_prevInstr = m_lastInstr;
    m_lastInstr = (int32_t)m_code.size();
    m_code.push_back((int32_t)op);
}
void InterpCodeGen::Emit(int32_t value)
{
    m_code.push_back(value);
}
void InterpCodeGen::Emit(InterpOpcode op, int32_t a)
{
    Op(op);
    Emit(a);
}
void InterpCodeGen::Emit(InterpOpcode op, int32_t a, int32_t b)
{
    Emit(op, a);
    Emit(b);
}
void InterpCodeGen::Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c)
{
    Emit(op, a, b);
    Emit(c);
}
void InterpCodeGen::Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c, int32_t d)
{
    Emit(op, a, b, c);
    Emit(d);
}
void InterpCodeGen::Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c, int32_t d, int32_t e)
{
    Emit(op, a, b, c, d);
    Emit(e);
}

void InterpCodeGen::EmitTarget(int32_t instrIndex, BasicBlock* target)
{
    BranchReloc reloc;
    reloc.patchIndex = (int32_t)m_code.size();
    reloc.instrIndex = instrIndex;
    reloc.target     = target;
    m_relocs.push_back(reloc);
    Emit(0);
}

// A branch to a block that has already been emitted needs a poll for GC.
bool InterpCodeGen::IsBackEdge(BasicBlock* target)
{
    return m_blockOffset[target->bbNum] >= 0;
}

void InterpCodeGen::EmitJump(BasicBlock* target)
{
    if (m_block->NextIs(target))
    {
        return;
    }
    Op(IsBackEdge(target) ? INTOP_J_BR_POLL : INTOP_BR);
    EmitTarget(m_lastInstr, target);
}

int32_t InterpCodeGen::NewDataItem(void* value)
{
    m_dataItems.push_back(value);
    return (int32_t)m_dataItems.size() - 1;
}

int32_t InterpCodeGen::DataItem(void* value)
{
    for (size_t i = 0; i < m_dataItems.size(); i++)
    {
        if ((m_dataItems[i] == value) && (value != nullptr))
        {
            return (int32_t)i;
        }
    }
    return NewDataItem(value);
}

int32_t InterpCodeGen::HelperData(CorInfoHelpFunc helper)
{
    CORINFO_CONST_LOOKUP lookup;
    m_compiler->info.compCompHnd->getHelperFtn(helper, &lookup, nullptr);
    InterpHelperDataBits bits;
    bits.accessType           = lookup.accessType;
    bits.addressDataItemIndex = (uint32_t)DataItem(lookup.addr);
    int32_t packed;
    memcpy(&packed, &bits, sizeof(packed));
    return packed;
}

//------------------------------------------------------------------------
// Temporaries
//
InterpCodeGen::TempKind InterpCodeGen::KindOf(var_types type)
{
    return (type == TYP_REF) ? TK_Ref : (type == TYP_BYREF) ? TK_Byref : TK_Other;
}

int32_t InterpCodeGen::AllocTemp(TempKind kind)
{
    if (!m_freeTemps[kind].empty())
    {
        int32_t offset = m_freeTemps[kind].back();
        m_freeTemps[kind].pop_back();
        return offset;
    }
    if (m_final && (m_tempCur[kind] == m_tempMax[kind]))
    {
        Bailout("more temps than in the first pass");
    }
    int32_t offset = m_tempBase[kind] + m_tempCur[kind] * (int32_t)INTERP_STACK_SLOT_SIZE;
    m_tempCur[kind]++;
    m_tempMax[kind] = max(m_tempMax[kind], m_tempCur[kind]);
    return offset;
}

// Struct temps are shared only between values of the same layout.
int32_t InterpCodeGen::AllocStructTemp(ClassLayout* layout)
{
    for (size_t i = 0; i < m_structTemps.size(); i++)
    {
        if (!m_structTemps[i].inUse && (m_structTemps[i].layout == layout))
        {
            m_structTemps[i].inUse = true;
            return (int32_t)i;
        }
    }
    if (m_final)
    {
        Bailout("more struct temps than in the first pass");
    }
    StructTemp temp;
    temp.layout = layout;
    temp.offset = 0;
    temp.inUse  = true;
    m_structTemps.push_back(temp);
    return (int32_t)m_structTemps.size() - 1;
}

// Released entries are encoded as kind << 28 | offset (or the index of a struct temp).
static int32_t EncodeRelease(int kind, int32_t value)
{
    return (kind << 28) | value;
}

void InterpCodeGen::ReleaseConsumed(size_t mark)
{
    while (m_toRelease.size() > mark)
    {
        int32_t e = m_toRelease.back();
        m_toRelease.pop_back();
        int     kind  = e >> 28;
        int32_t value = e & 0xFFFFFFF;
        if (kind == TK_Count)
        {
            m_structTemps[value].inUse = false;
        }
        else
        {
            m_freeTemps[kind].push_back(value);
        }
    }
}

//------------------------------------------------------------------------
// Combined instructions
//
// An instruction can take over the work of the ones right before it. That does not change the order in which anything
// happens, and no operand can have been overwritten in between.

bool InterpCodeGen::IsInstr(int32_t instr, int32_t end, InterpOpcode op, int32_t length)
{
    return (instr >= 0) && (m_code[instr] == op) && (instr + length == end);
}

bool InterpCodeGen::IsLastInstr(InterpOpcode op, int32_t length)
{
    return IsInstr(m_lastInstr, (int32_t)m_code.size(), op, length);
}

void InterpCodeGen::RemoveLastInstr()
{
    m_code.resize((size_t)m_lastInstr, 0);
    while (!m_ilMappings.empty() && (m_ilMappings.back().slot > m_lastInstr))
    {
        m_ilMappings.pop_back(); // the mapping of the removed instruction covers the combined one
    }
    m_lastInstr = m_prevInstr;
    m_prevInstr = -1;
}

//------------------------------------------------------------------------
// JoinLastInstrs: Combine the last two instructions if they copy neighbouring 4-byte fields between memory and
// neighbouring slots. Called before anything is added, because the next instruction could have taken over the work of
// the last one until then.
//
void InterpCodeGen::JoinLastInstrs()
{
    const int32_t first = m_prevInstr;
    const int32_t last  = m_lastInstr;
    if (!m_final || (first < 0))
    {
        return;
    }

    const InterpOpcode op     = (InterpOpcode)m_code[last];
    const bool         isLoad = (op == INTOP_LDIND_I4);
    if (!isLoad && (op != INTOP_STIND_I4))
    {
        return;
    }
    const InterpOpcode ops[] = {op, isLoad ? INTOP_J_LDIND_I4_X2 : INTOP_J_STIND_I4_X2,
                                isLoad ? INTOP_J_LDIND_I4_X3 : INTOP_J_STIND_I4_X3,
                                isLoad ? INTOP_J_LDIND_I4_X4 : INTOP_J_STIND_I4_X4};
    int32_t            count = 0; // the number of fields that the first instruction copies
    while (m_code[first] != ops[count])
    {
        if (++count == (int32_t)ArrLen(ops))
        {
            return;
        }
    }
    count++;

    const int32_t slotArg = isLoad ? 1 : 2;
    const int32_t baseArg = isLoad ? 2 : 1;
    const int32_t base    = m_code[last + baseArg];
    const int32_t slot    = m_code[first + slotArg];
    if ((count == (int32_t)ArrLen(ops)) || (m_code[first + baseArg] != base) ||
        (m_code[last + slotArg] != slot + 8 * count) || (m_code[last + 3] != m_code[first + 3] + 4 * count))
    {
        return;
    }
    if (isLoad && ((slot + 8 * (count - 1) == base) || IsTempSlot(m_code[last + slotArg])))
    {
        // The base has been overwritten, or TryEmitAddToField can still use the last instruction
        return;
    }

    RemoveLastInstr();
    m_code[first] = ops[count];
}

// If the address of the base of the last store has been taken, the store before it can have changed the base.
void InterpCodeGen::KeepStoreApart(const AddrMode& am)
{
    if ((am.base != nullptr) && am.base->OperIsLocalRead() &&
        IsExposed(m_compiler->lvaGetDesc(am.base->AsLclVarCommon())))
    {
        m_prevInstr = -1;
    }
}

// Temps hold the values of nodes, which have a single user. Their slots are known in the second pass only.
bool InterpCodeGen::IsTempSlot(int32_t offset)
{
    return m_final && (offset >= m_tempBase[0]) && (offset < m_localsEnd);
}

// If the last instruction loads a field into the temp that holds an operand, remove it and return the address.
bool InterpCodeGen::TryFoldLoad(InterpOpcode load, int32_t operand, int32_t* base, int32_t* offset)
{
    if (!IsTempSlot(operand) || !IsLastInstr(load, 4) || (m_code[m_lastInstr + 1] != operand))
    {
        return false;
    }
    *base   = m_code[m_lastInstr + 2];
    *offset = m_code[m_lastInstr + 3];
    RemoveLastInstr();
    return true;
}

// If the last instruction loads a float constant into the temp that holds an operand, remove it and return the value.
bool InterpCodeGen::TryFoldConstant(int32_t operand, int32_t* bits)
{
    if (!IsTempSlot(operand) || !IsLastInstr(INTOP_LDC_I4, 3) || (m_code[m_lastInstr + 1] != operand))
    {
        return false;
    }
    *bits = m_code[m_lastInstr + 2];
    if ((*bits & INT32_MAX) > 0x7F800000)
    {
        return false; // The bits of a NaN depend on the order of the operands
    }
    RemoveLastInstr();
    return true;
}

// If the last instruction is the range check of this array element, remove it.
bool InterpCodeGen::TryFoldBoundsCheck(int32_t array, int32_t index)
{
    if (!IsLastInstr(INTOP_J_BOUNDS_ARR, 3) || (m_code[m_lastInstr + 1] != index) || (m_code[m_lastInstr + 2] != array))
    {
        return false;
    }
    RemoveLastInstr();
    return true;
}

//------------------------------------------------------------------------
// Operands
//
// Value numbers are not used any more at this point, so they hold the index of the node in its block.
static void SetNodeIndex(GenTree* node, unsigned index)
{
    node->SetVNs(ValueNumPair((ValueNum)index, (ValueNum)index));
}
static unsigned NodeIndex(GenTree* node)
{
    return (unsigned)node->GetVN(VNK_Liberal);
}

InterpCodeGen::NodeInfo& InterpCodeGen::Info(GenTree* node)
{
    unsigned index = NodeIndex(node);
    assert(m_nodes[index].node == node);
    return m_nodes[index];
}

int32_t InterpCodeGen::LocalOffset(GenTreeLclVarCommon* node)
{
    int32_t offset = m_lclOffset[node->GetLclNum()];
    if (offset < 0)
    {
        Bailout("local without a home");
    }
    return offset + (int32_t)node->GetLclOffs();
}

// Fields that live inside a struct do not have a slot of their own, so small stores must not touch the rest.
bool InterpCodeGen::IsSmallInPlace(LclVarDsc* varDsc)
{
    return varTypeIsSmall(varDsc) && varDsc->lvIsStructField;
}

// Does the local live inside of the struct that it is a field of, instead of in slots of its own?
bool InterpCodeGen::IsInParent(LclVarDsc* varDsc)
{
    return varDsc->lvIsStructField &&
           (m_compiler->lvaGetDesc(varDsc->lvParentLcl)->lvIsParam ||
            (m_compiler->lvaGetPromotionType(varDsc->lvParentLcl) == Compiler::PROMOTION_TYPE_DEPENDENT));
}

// Calls write their result in full slots. May a result of this size be written to a local address without touching
// anything behind it?
bool InterpCodeGen::FillsSlots(GenTree* addr, unsigned size)
{
    if ((size % 8) == 0)
    {
        return true;
    }
    if (!addr->OperIs(GT_LCL_ADDR))
    {
        return false;
    }
    LclVarDsc* varDsc = m_compiler->lvaGetDesc(addr->AsLclFld());
    unsigned   offset = addr->AsLclFld()->GetLclOffs();
    return !IsInParent(varDsc) && ((offset % 8) == 0) && (offset + size == varDsc->lvExactSize());
}

bool InterpCodeGen::IsImm(GenTree* node, int32_t* value)
{
    if (node->OperIs(GT_CNS_INT) && FitsIn<int32_t>(node->AsIntCon()->IconValue()))
    {
        *value = (int32_t)node->AsIntCon()->IconValue();
        return true;
    }
    return false;
}

int32_t InterpCodeGen::Constant(int64_t value, bool is8)
{
    if (!is8)
    {
        value = (int64_t)(int32_t)value;
    }
    if (m_inLoop)
    {
        for (size_t i = 0; i < m_consts.size(); i++)
        {
            if ((m_consts[i].value == value) && (m_consts[i].is8 == is8))
            {
                return m_constBase + (int32_t)i * 8;
            }
        }
        if (!m_final && (m_consts.size() < 24))
        {
            ConstSlot slot;
            slot.value = value;
            slot.is8   = is8;
            m_consts.push_back(slot);
            return m_constBase;
        }
    }
    int32_t temp = AllocTemp(TK_Other);
    m_toRelease.push_back(EncodeRelease(TK_Other, temp));
    EmitConstant(temp, value, is8);
    return temp;
}

void InterpCodeGen::EmitConstant(int32_t dst, int64_t value, bool is8)
{
    if (is8)
    {
        if (value == 0)
        {
            Emit(INTOP_LDC_I8_0, dst);
        }
        else
        {
            Emit(INTOP_LDC_I8, dst, (int32_t)value, (int32_t)(value >> 32));
        }
    }
    else if (value == 0)
    {
        Emit(INTOP_LDC_I4_0, dst);
    }
    else
    {
        Emit(INTOP_LDC_I4, dst, (int32_t)value);
    }
}

static int64_t ConstantBits(GenTree* node)
{
    if (node->OperIs(GT_CNS_INT))
    {
        return node->AsIntCon()->IconValue();
    }
    if (node->TypeIs(TYP_FLOAT))
    {
        return BitOperations::SingleToUInt32Bits(forceCastToFloat(node->AsDblCon()->DconValue()));
    }
    return (int64_t)BitOperations::DoubleToUInt64Bits(node->AsDblCon()->DconValue());
}

// Is this an int32 value for a location of eight bytes?
static bool IsWidened(var_types type, GenTree* node)
{
    return (genTypeSize(type) == 8) && (genActualType(node) == TYP_INT);
}

static bool IsTruncatingCast(GenTree* node)
{
    return node->OperIs(GT_CAST) && !node->gtOverflow() && node->TypeIs(TYP_INT) &&
           node->AsCast()->CastOp()->TypeIs(TYP_LONG) &&
           ((node->AsCast()->CastToType() == TYP_INT) || (node->AsCast()->CastToType() == TYP_UINT));
}

//------------------------------------------------------------------------
// UseAs: Like Use, for a value that is copied to a location of the given type.
//
// IL can store an int32 to a location of type native int without a conversion. Native code then stores a whole
// register. Here, the upper half of the slot of an int32 has to be written first.
//
int32_t InterpCodeGen::UseAs(var_types type, GenTree* node)
{
    int32_t src = Use(node);
    if (IsWidened(type, node))
    {
        int32_t temp = AllocTemp(TK_Other);
        m_toRelease.push_back(EncodeRelease(TK_Other, temp));
        Emit(INTOP_CONV_I8_I4, temp, src);
        src = temp;
    }
    return src;
}

//------------------------------------------------------------------------
// Use: Get the frame offset of the value of a node, and release its temp when the current node is done.
//
int32_t InterpCodeGen::Use(GenTree* node)
{
    NodeInfo& info = Info(node);
    if (!info.contained)
    {
        if (info.tempKind >= 0)
        {
            m_toRelease.push_back(EncodeRelease(min((int)info.tempKind, (int)TK_Count),
                                                info.tempKind >= TK_Count ? info.tempKind - TK_Count : info.loc));
            info.tempKind = -1;
        }
        return info.loc;
    }

    switch (node->OperGet())
    {
        case GT_LCL_VAR:
        case GT_LCL_FLD:
            if (m_inFilter)
            {
                break;
            }
            return LocalOffset(node->AsLclVarCommon());

        case GT_CNS_INT:
            return Constant(node->AsIntCon()->IconValue(), genTypeSize(node) == 8);

        case GT_CNS_DBL:
            return Constant(ConstantBits(node), genTypeSize(node) == 8);

        default:
            break;
    }

    if (IsTruncatingCast(node))
    {
        return Use(node->AsCast()->CastOp());
    }

    if (varTypeIsStruct(node))
    {
        ClassLayout* layout = node->GetLayout(m_compiler);
        int32_t      index  = AllocStructTemp(layout);
        int32_t      offset = m_structTemps[index].offset;
        m_toRelease.push_back(EncodeRelease(TK_Count, index));
        EmitStructTo(offset, node, layout);
        return offset;
    }

    TempKind kind = KindOf(node->TypeGet());
    int32_t  temp = AllocTemp(kind);
    m_toRelease.push_back(EncodeRelease(kind, temp));
    EmitValue(node, temp);
    return temp;
}

//------------------------------------------------------------------------
// Exception filters
//
// A filter runs while the frames of the methods that the try region called are still there. They are directly behind
// the frame of the method, so the filter gets a new frame of the same size at the end of the stack. The temps of a
// filter are in this frame. The locals are the ones of the method, so they are accessed through the address of its
// frame.
//
// The address of the frame of the method, for a filter
int32_t InterpCodeGen::ParentFrame()
{
    assert(m_inFilter);
    int32_t temp = AllocTemp(TK_Other);
    m_toRelease.push_back(EncodeRelease(TK_Other, temp));
    Emit(INTOP_LOAD_FRAMEVAR, temp);
    return temp;
}

void InterpCodeGen::EmitParentLoad(var_types type, int32_t dst, GenTreeLclVarCommon* lcl, unsigned size)
{
    int32_t frame  = ParentFrame();
    int32_t offset = LocalOffset(lcl);
    switch (type)
    {
        case TYP_STRUCT:
            Emit(INTOP_LDIND_VT, dst, frame, offset, (int32_t)size);
            break;
        case TYP_BYTE:
            Emit(INTOP_LDIND_I1, dst, frame, offset);
            break;
        case TYP_UBYTE:
            Emit(INTOP_LDIND_U1, dst, frame, offset);
            break;
        case TYP_SHORT:
            Emit(INTOP_LDIND_I2, dst, frame, offset);
            break;
        case TYP_USHORT:
            Emit(INTOP_LDIND_U2, dst, frame, offset);
            break;
        default:
            Emit((size == 8) ? INTOP_LDIND_I8 : INTOP_LDIND_I4, dst, frame, offset);
            break;
    }
}

void InterpCodeGen::EmitParentStore(GenTreeLclVarCommon* store)
{
    int32_t offset = LocalOffset(store);
    if (varTypeIsStruct(store))
    {
        ClassLayout* layout = store->GetLayout(m_compiler);
        int32_t      temp   = AllocStructTemp(layout);
        int32_t      src    = m_structTemps[temp].offset;
        m_toRelease.push_back(EncodeRelease(TK_Count, temp));
        EmitStructTo(src, store->Data(), layout);
        // The frame is not in the GC heap, so references do not need a barrier.
        Emit(INTOP_STIND_VT_NOREF, ParentFrame(), src, offset, (int32_t)layout->GetSize());
        return;
    }
    var_types type = store->TypeGet();
    if (store->OperIs(GT_STORE_LCL_VAR) && !IsSmallInPlace(m_compiler->lvaGetDesc(store)))
    {
        type = genActualType(type);
    }
    EmitParentStore(type, offset, UseAs(type, store->Data()));
}

void InterpCodeGen::EmitParentStore(var_types type, int32_t offset, int32_t src)
{
    static const InterpOpcode ops[] = {INTOP_STIND_I1, INTOP_STIND_I2, INTOP_STIND_I4, INTOP_STIND_I8};
    Emit(ops[genLog2(genTypeSize(type))], ParentFrame(), src, offset);
}

void InterpCodeGen::EmitFilterEntry(BasicBlock* block)
{
    // The runtime can ask for the generic context of the frame of the filter, see BuildGCInfo.
    unsigned ctxtArg = m_compiler->info.compTypeCtxtArg;
    if ((ctxtArg != BAD_VAR_NUM) && (m_compiler->ehGetDsc(block->getHndIndex())->ebdFilter == block))
    {
        size_t mark = m_toRelease.size();
        Emit(INTOP_LDIND_I8, m_lclOffset[ctxtArg], ParentFrame(), m_lclOffset[ctxtArg]);
        ReleaseConsumed(mark);
    }
}

//------------------------------------------------------------------------
// Address modes: base + index * scale + offset
//
bool InterpCodeGen::TryDecomposeScaled(GenTree* node, AddrMode* am)
{
    am->scale = 1;
    if (node->OperIs(GT_LSH, GT_MUL) && !node->gtOverflowEx() && node->TypeIs(TYP_LONG) &&
        node->gtGetOp2()->OperIs(GT_CNS_INT))
    {
        ssize_t c = node->gtGetOp2()->AsIntCon()->IconValue();
        if (node->OperIs(GT_LSH))
        {
            if ((c < 0) || (c > 20))
            {
                return false;
            }
            c = (ssize_t)1 << c;
        }
        if ((c <= 0) || (c > INT32_MAX))
        {
            return false;
        }
        am->scale = c;
        node      = node->gtGetOp1();
    }
    if (node->OperIs(GT_CAST) && !node->gtOverflow() && node->TypeIs(TYP_LONG) && node->IsUnsigned() &&
        (genActualType(node->AsCast()->CastOp()) == TYP_INT))
    {
        am->index   = node->AsCast()->CastOp();
        am->index64 = false;
        return true;
    }
    am->index   = node;
    am->index64 = true;
    return node->TypeIs(TYP_LONG) && !node->OperIs(GT_CNS_INT);
}

//------------------------------------------------------------------------
// MatchAddr: Recognize an address. With mark set, the nodes that become part of the address are
// contained; everything else is left to the operands (base and index).
//
bool InterpCodeGen::MatchAddr(GenTree* addr, AddrMode* am, bool mark, int32_t root)
{
    // base + (scaled index + constant) has up to five nodes: two additions, the shift and the cast of the index, and the
    // addition of a constant to the base. More constants can come first, because they are not always folded.
    const int MaxPatternNodes = 5;
    GenTree*  node            = addr;
    GenTree*  inner[4 + MaxPatternNodes];
    int       innerCount = 0;

    while (true)
    {
        if (node->OperIs(GT_LCL_ADDR) && !m_inFilter)
        {
            am->isLocal         = true;
            am->localOffset     = mark ? 0 : LocalOffset(node->AsLclVarCommon()) + (int32_t)am->offset;
            inner[innerCount++] = node;
            break;
        }
        if (node->OperIs(GT_LCL_VAR) && (node->AsLclVar()->GetLclNum() == m_compiler->info.compRetBuffArg) &&
            !m_inFilter)
        {
            am->isLocal         = true;
            am->localOffset     = m_retHome + (int32_t)am->offset;
            inner[innerCount++] = node;
            break;
        }
        if (node->OperIs(GT_CNS_INT))
        {
            am->isAbs = true;
            am->offset += node->AsIntCon()->IconValue();
            break;
        }
        if (node->OperIs(GT_ADD) && !node->gtOverflow() && (innerCount + MaxPatternNodes <= (int)ArrLen(inner)))
        {
            GenTree* op1 = node->gtGetOp1();
            GenTree* op2 = node->gtGetOp2();
            int32_t  imm;
            if (IsImm(op2, &imm) && !op2->IsIconHandle() && FitsIn<int32_t>(am->offset + imm))
            {
                inner[innerCount++] = node;
                am->offset += imm;
                node = op1;
                continue;
            }
            if (varTypeIsGC(op2) && !varTypeIsGC(op1))
            {
                std::swap(op1, op2);
            }
            // base + (scaled index + constant)
            ssize_t  extra  = 0;
            GenTree* scaled = op2;
            if (op2->OperIs(GT_ADD) && !op2->gtOverflow() && op2->TypeIs(TYP_LONG) && IsImm(op2->gtGetOp2(), &imm) &&
                FitsIn<int32_t>(am->offset + imm))
            {
                extra  = imm;
                scaled = op2->gtGetOp1();
            }
            AddrMode indexed;
            if (op1->OperIs(GT_CNS_INT) || !TryDecomposeScaled(scaled, &indexed))
            {
                break;
            }
            inner[innerCount++] = node;
            if (extra != 0)
            {
                inner[innerCount++] = op2;
                am->offset += extra;
            }
            for (GenTree* n = scaled; n != indexed.index; n = n->gtGetOp1())
            {
                inner[innerCount++] = n;
            }
            am->index   = indexed.index;
            am->index64 = indexed.index64;
            am->scale   = indexed.scale;
            // (base + constant) + index
            node = op1;
            if (node->OperIs(GT_ADD) && !node->gtOverflow() && IsImm(node->gtGetOp2(), &imm) &&
                !node->gtGetOp2()->IsIconHandle() && FitsIn<int32_t>(am->offset + imm))
            {
                inner[innerCount++] = node;
                am->offset += imm;
                node = node->gtGetOp1();
            }
            if (node->OperIs(GT_LCL_ADDR, GT_CNS_INT))
            {
                // Rare: the address of a local as the base. Let it be materialized.
            }
            break;
        }
        break;
    }

    assert(innerCount <= (int)ArrLen(inner));
    am->base = node;
    if (mark)
    {
        for (int i = 0; i < innerCount; i++)
        {
            Contain(Info(inner[i]), root);
        }
    }
    return innerCount > 0;
}

InterpCodeGen::AddrMode InterpCodeGen::GetAddr(GenTree* addr)
{
    AddrMode am;
    if (Info(addr).contained)
    {
        MatchAddr(addr, &am, false, 0);
    }
    else
    {
        am.base = addr;
    }
    return am;
}

//------------------------------------------------------------------------
// Containment
//
void InterpCodeGen::Contain(NodeInfo& info, int32_t root)
{
    info.contained = true;
    info.root      = root;
}

static bool IsIndexCast(GenTree* node)
{
    return node->OperIs(GT_CAST) && !node->gtOverflow() && node->TypeIs(TYP_LONG) &&
           (genActualType(node->AsCast()->CastOp()) == TYP_INT);
}

// Volatile loads and stores have a barrier after or before them. The atomic operations are barriers by themselves.
static bool IsVolatileAccess(GenTree* node)
{
    return node->OperIs(GT_IND, GT_BLK, GT_STOREIND, GT_STORE_BLK) && node->AsIndir()->IsVolatile();
}

static bool HasMemoryEffect(GenTree* node)
{
    if (IsVolatileAccess(node))
    {
        return true;
    }
    switch (node->OperGet())
    {
        case GT_CALL:
        case GT_STOREIND:
        case GT_STORE_BLK:
        case GT_XADD:
        case GT_XCHG:
        case GT_CMPXCHG:
        case GT_LOCKADD:
        case GT_XAND:
        case GT_XORR:
        case GT_MEMORYBARRIER:
        case GT_LCLHEAP:
            return true;
        default:
            return false;
    }
}

// The opcodes for elements of an array check the index and load or store the element.
// INTOP_STELEM_REF also checks the type, which is wrong if the element is a struct that holds a reference.
static InterpOpcode ElementOp(GenTree* access)
{
    static const InterpOpcode ops[2][9] = {{INTOP_LDELEM_I1, INTOP_LDELEM_U1, INTOP_LDELEM_I2, INTOP_LDELEM_U2,
                                            INTOP_LDELEM_I4, INTOP_LDELEM_I8, INTOP_LDELEM_R4, INTOP_LDELEM_R8,
                                            INTOP_LDELEM_REF},
                                           {INTOP_STELEM_I1, INTOP_STELEM_U1, INTOP_STELEM_I2, INTOP_STELEM_U2,
                                            INTOP_STELEM_I4, INTOP_STELEM_I8, INTOP_STELEM_R4, INTOP_STELEM_R8,
                                            INTOP_INVALID}};
    int                       column;
    switch (access->TypeGet())
    {
        case TYP_BYTE:
            column = 0;
            break;
        case TYP_UBYTE:
            column = 1;
            break;
        case TYP_SHORT:
            column = 2;
            break;
        case TYP_USHORT:
            column = 3;
            break;
        case TYP_INT:
            column = 4;
            break;
        case TYP_LONG:
            column = 5;
            break;
        case TYP_FLOAT:
            column = 6;
            break;
        case TYP_DOUBLE:
            column = 7;
            break;
        case TYP_REF:
            column = 8;
            break;
        default:
            return INTOP_INVALID;
    }
    return ops[access->OperIs(GT_IND) ? 0 : 1][column];
}

// Is this an array, an int index that needs a check, and nothing else?
static bool HasElementOp(GenTreeIndexAddr* addr)
{
    return addr->IsBoundsChecked() && (genActualType(addr->Index()) == TYP_INT) &&
           (addr->gtLenOffset == OFFSETOF__CORINFO_Array__length) &&
           (addr->gtElemOffset == OFFSETOF__CORINFO_Array__data);
}

// Does one opcode do this load or store of an array element?
static bool IsElementAccess(GenTree* node)
{
    if (!node->OperIs(GT_IND, GT_STOREIND) || IsVolatileAccess(node) || !node->AsIndir()->Addr()->OperIs(GT_INDEX_ADDR))
    {
        return false;
    }
    GenTreeIndexAddr* addr = node->AsIndir()->Addr()->AsIndexAddr();
    return HasElementOp(addr) && (ElementOp(node) != INTOP_INVALID) && (genTypeSize(node) == addr->GetElemSize());
}

bool InterpCodeGen::NoEffectsBetween(int32_t from, int32_t to)
{
    for (int32_t i = from + 1; i < to; i++)
    {
        GenTree* node = m_nodes[i].node;
        if (HasMemoryEffect(node) || node->OperIs(GT_BOUNDS_CHECK, GT_NULLCHECK, GT_INDEX_ADDR) ||
            node->gtOverflowEx() || (node->OperIs(GT_DIV, GT_MOD, GT_UDIV, GT_UMOD) && varTypeIsIntegral(node)))
        {
            return false;
        }
        if (node->OperIsLocalStore() || node->OperIs(GT_STORE_LCL_VARS))
        {
            return false;
        }
    }
    return true;
}

bool InterpCodeGen::MayThrowBetween(int32_t from, int32_t to)
{
    for (int32_t i = from + 1; i < to; i++)
    {
        if (m_nodes[i].node->OperMayThrow(m_compiler))
        {
            return true;
        }
    }
    return false;
}

// Can the local be changed through its address?
bool InterpCodeGen::IsExposed(LclVarDsc* varDsc)
{
    return varDsc->IsAddressExposed() ||
           (varDsc->lvIsStructField && m_compiler->lvaGetDesc(varDsc->lvParentLcl)->IsAddressExposed());
}

bool InterpCodeGen::CanMoveLocalRead(int32_t from, int32_t to, GenTreeLclVarCommon* lcl)
{
    if (to - from <= 1)
    {
        return true;
    }
    LclVarDsc* varDsc  = m_compiler->lvaGetDesc(lcl);
    int32_t    lo      = LocalOffset(lcl);
    int32_t    hi      = lo + (varTypeIsStruct(lcl) ? (int32_t)lcl->GetLayout(m_compiler)->GetSize()
                                                    : (int32_t)genTypeSize(genActualType(lcl)));
    bool       exposed = IsExposed(varDsc);

    for (int32_t i = from + 1; i < to; i++)
    {
        GenTree* node = m_nodes[i].node;
        if (node->OperIsLocalStore())
        {
            GenTreeLclVarCommon* store = node->AsLclVarCommon();
            int32_t              start = LocalOffset(store);
            int32_t              size  = varTypeIsStruct(store) ? (int32_t)store->GetLayout(m_compiler)->GetSize()
                                                                : max((int32_t)genTypeSize(genActualType(store)), 4);
            if ((start < hi) && (lo < start + size))
            {
                return false;
            }
        }
        else if (node->OperIs(GT_STORE_LCL_VARS))
        {
            GenTreeStoreLclVars* store = node->AsStoreLclVars();
            for (unsigned j = 0; j < store->gtCount; j++)
            {
                unsigned lclNum = store->GetDestination(j).LclNum;
                int32_t  start  = m_lclOffset[lclNum];
                if ((start >= 0) && (start < hi) && (lo < start + 8))
                {
                    return false;
                }
            }
        }
        else if (HasMemoryEffect(node))
        {
            if (exposed)
            {
                return false;
            }
            if (node->IsCall())
            {
                CallArg* retBuf = node->AsCall()->gtArgs.GetRetBufferArg();
                if ((retBuf != nullptr) && retBuf->GetNode()->OperIs(GT_LCL_ADDR))
                {
                    GenTreeLclVarCommon* def   = retBuf->GetNode()->AsLclVarCommon();
                    int32_t              start = LocalOffset(def);
                    int32_t size = (int32_t)m_compiler->typGetObjLayout(node->AsCall()->gtRetClsHnd)->GetSize();
                    if ((start < hi) && (lo < start + size))
                    {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

void InterpCodeGen::AnalyzeBlock(BasicBlock* block)
{
    m_nodes.clear();
    for (GenTree* const node : LIR::AsRange(block))
    {
        NodeInfo info;
        info.node      = node;
        info.user      = -1;
        info.root      = (int32_t)m_nodes.size();
        info.loc       = -1;
        info.tempKind  = -1;
        info.contained = false;
        info.done      = false;
        SetNodeIndex(node, (unsigned)m_nodes.size());
        m_nodes.push_back(info);
        node->VisitOperands([&](GenTree* op) {
            m_nodes[NodeIndex(op)].user = info.root;
            return GenTree::VisitResult::Continue;
        });
    }

    const bool recordAccesses = !m_final && (m_lclRanges != nullptr);
    if (recordAccesses)
    {
        m_blockPos[block->bbNum] = m_position;
        m_position += (int32_t)m_nodes.size() + 2;
    }

    for (int32_t i = (int32_t)m_nodes.size() - 1; i >= 0; i--)
    {
        NodeInfo& info = m_nodes[i];
        GenTree*  node = info.node;
        GenTree*  user = (info.user >= 0) ? m_nodes[info.user].node : nullptr;
        int32_t   root = (user == nullptr) ? i : m_nodes[info.user].contained ? m_nodes[info.user].root : info.user;

        info.treeEnd = (user == nullptr) ? i : m_nodes[info.user].treeEnd;
        if (recordAccesses && (node->OperIsAnyLocal() || node->OperIs(GT_STORE_LCL_VARS)))
        {
            RecordAccess(info, i);
        }

        if (!info.contained && (user != nullptr))
        {
            switch (node->OperGet())
            {
                case GT_CNS_INT:
                case GT_CNS_DBL:
                    Contain(info, root);
                    break;

                case GT_LCL_VAR:
                case GT_LCL_FLD:
                {
                    LclVarDsc* varDsc  = m_compiler->lvaGetDesc(node->AsLclVarCommon());
                    bool       isSmall = varTypeIsSmall(node) &&
                                   (node->OperIs(GT_LCL_FLD) || IsSmallInPlace(varDsc) || varDsc->lvNormalizeOnLoad());
                    if (!isSmall && CanMoveLocalRead(i, root, node->AsLclVarCommon()))
                    {
                        Contain(info, root);
                    }
                    break;
                }

                case GT_FIELD_LIST:
                    Contain(info, root);
                    break;

                case GT_EQ:
                case GT_NE:
                case GT_LT:
                case GT_LE:
                case GT_GT:
                case GT_GE:
                    if (user->OperIs(GT_JTRUE))
                    {
                        Contain(info, root);
                    }
                    break;

                case GT_ARR_LENGTH:
                    if (user->OperIs(GT_BOUNDS_CHECK) && NoEffectsBetween(i, root))
                    {
                        Contain(info, root);
                    }
                    break;

                case GT_MUL:
                    if (user->OperIs(GT_ADD, GT_SUB) && !user->gtOverflowEx() && !node->gtOverflowEx() &&
                        (user->TypeGet() == node->TypeGet()) &&
                        (varTypeIsFloating(node) || (user->OperIs(GT_ADD) && !node->gtGetOp2()->OperIs(GT_CNS_INT) &&
                                                     !user->gtGetOp2()->OperIs(GT_CNS_INT))))
                    {
                        GenTree* other = (user->gtGetOp1() == node) ? user->gtGetOp2() : user->gtGetOp1();
                        if (!(other->OperIs(GT_MUL) && Info(other).contained) && !m_nodes[info.user].contained)
                        {
                            Contain(info, root);
                        }
                    }
                    break;

                case GT_CAST:
                    if (IsTruncatingCast(node))
                    {
                        Contain(info, root);
                    }
                    break;

                case GT_INDEX_ADDR:
                    // The access checks the index. That has to come before any other exception.
                    if (IsElementAccess(user) && NoEffectsBetween(i, info.user) && !MayThrowBetween(i, info.user))
                    {
                        Contain(info, root);
                    }
                    break;

                case GT_BLK:
                case GT_IND:
                    if (varTypeIsStruct(node) && !IsVolatileAccess(node) && !IsVolatileAccess(m_nodes[root].node) &&
                        NoEffectsBetween(i, root))
                    {
                        Contain(info, root);
                    }
                    break;

                default:
                    break;
            }
        }

        // Addresses are contained from the top.
        root = info.contained ? info.root : i;
        if (node->OperIsIndir() && !node->OperIs(GT_XADD, GT_XCHG, GT_CMPXCHG, GT_LOCKADD, GT_XAND, GT_XORR))
        {
            AddrMode am;
            MatchAddr(node->AsIndir()->Addr(), &am, true, root);
        }
        else if (node->OperIs(GT_ADD) && !info.contained && !node->gtOverflow() && (genTypeSize(node) == 8) &&
                 varTypeIsI(node))
        {
            AddrMode am;
            MatchAddr(node, &am, false, root);
            if ((am.index != nullptr) && ((am.scale != 1) || !am.index64 || (am.offset != 0)))
            {
                am = AddrMode();
                MatchAddr(node, &am, true, root);
                info.contained = false;
                info.root      = i;
                info.done      = false;
                info.loc       = -2; // emitted as an address
            }
        }
        else if (node->IsCall())
        {
            CallArg* retBuf = node->AsCall()->gtArgs.GetRetBufferArg();
            if ((retBuf != nullptr) && retBuf->GetNode()->OperIs(GT_LCL_ADDR) && !m_inFilter)
            {
                Contain(Info(retBuf->GetNode()), root);
            }
            if (node->AsCall()->IsHelperCall(CORINFO_HELP_ARRADDR_ST))
            {
                GenTree* index = node->AsCall()->gtArgs.GetArgByIndex(1)->GetNode();
                if (IsIndexCast(index))
                {
                    Contain(Info(index), root);
                }
            }
        }
    }
}

//------------------------------------------------------------------------
// Moves, loads and stores
//
void InterpCodeGen::EmitMove(var_types type, int32_t dst, int32_t src)
{
    if (dst != src)
    {
        Emit((genTypeSize(type) == 8) ? INTOP_MOV_8 : INTOP_MOV_4, dst, src);
    }
}

void InterpCodeGen::EmitStructMove(int32_t dst, int32_t src, unsigned size)
{
    if (dst == src)
    {
        return;
    }
    switch (size)
    {
        case 1:
            Emit(INTOP_J_STLOC_1, dst, src);
            break;
        case 2:
            Emit(INTOP_J_STLOC_2, dst, src);
            break;
        case 4:
            Emit(INTOP_MOV_4, dst, src);
            break;
        case 8:
            Emit(INTOP_MOV_8, dst, src);
            break;
        case 12:
            Emit(INTOP_J_MOV_12, dst, src);
            break;
        case 16:
            Emit(INTOP_J_MOV_16, dst, src);
            break;
        case 24:
            Emit(INTOP_J_MOV_24, dst, src);
            break;
        case 32:
            Emit(INTOP_J_MOV_32, dst, src);
            break;
        default:
            Emit(INTOP_MOV_VT, dst, src, (int32_t)size);
            break;
    }
}

// Load a value of the given type from the frame. Small types are extended.
static InterpOpcode LocalLoadOp(var_types type)
{
    switch (type)
    {
        case TYP_BYTE:
            return INTOP_MOV_I4_I1;
        case TYP_UBYTE:
            return INTOP_MOV_I4_U1;
        case TYP_SHORT:
            return INTOP_MOV_I4_I2;
        case TYP_USHORT:
            return INTOP_MOV_I4_U2;
        default:
            return (genTypeSize(type) == 8) ? INTOP_MOV_8 : INTOP_MOV_4;
    }
}

void InterpCodeGen::EmitLocalStore(var_types type, int32_t dst, int32_t src)
{
    switch (genTypeSize(type))
    {
        case 1:
            Emit(INTOP_J_STLOC_1, dst, src);
            break;
        case 2:
            Emit(INTOP_J_STLOC_2, dst, src);
            break;
        default:
            EmitMove(type, dst, src);
            break;
    }
}

void InterpCodeGen::EmitLea(int32_t dst, const AddrMode& am)
{
    if (am.isLocal)
    {
        Emit(INTOP_LDLOCA, dst, am.localOffset);
    }
    else if (am.isAbs)
    {
        Emit(INTOP_LDC_I8, dst, (int32_t)am.offset, (int32_t)((int64_t)am.offset >> 32));
    }
    else if (am.index != nullptr)
    {
        int32_t base  = Use(am.base);
        int32_t index = Use(am.index);
        Emit(am.index64 ? INTOP_J_LEAX8 : INTOP_J_LEAX, dst, base, index, (int32_t)am.scale, (int32_t)am.offset);
    }
    else
    {
        Emit(INTOP_ADD_I8_IMM, dst, Use(am.base), (int32_t)am.offset);
    }
}

//------------------------------------------------------------------------
// EmitBoundsCheck64: Check an index of 64 bits. The opcodes for the check compare 32 bits, so let them check the result
// of a comparison: 0 < (index < length).
//
void InterpCodeGen::EmitBoundsCheck64(int32_t index, int32_t length, bool isLength64)
{
    int32_t inRange = AllocTemp(TK_Other);
    m_toRelease.push_back(EncodeRelease(TK_Other, inRange));
    if (!isLength64)
    {
        Emit(INTOP_CONV_I8_U4, inRange, length);
        length = inRange;
    }
    Emit(INTOP_CLT_UN_I8, inRange, index, length);
    Emit(INTOP_J_BOUNDS, Constant(0, /* is8 */ false), inRange);
}

//------------------------------------------------------------------------
// EmitIndexAddr: The address of an array element or of a character of a string. The JIT expands this node if it
// optimizes.
//
void InterpCodeGen::EmitIndexAddr(GenTreeIndexAddr* node, int32_t dst)
{
    int32_t array = Use(node->Arr());
    int32_t index = Use(node->Index());
    if (HasElementOp(node))
    {
        Emit(INTOP_LDELEMA, dst, array, index, (int32_t)node->GetElemSize());
        return;
    }

    const bool is64 = genTypeSize(genActualType(node->Index())) == 8;
    if (!node->IsBoundsChecked())
    {
        if (!node->IsNotNull())
        {
            Emit(INTOP_J_NULLCHECK, array);
        }
    }
    else if (is64)
    {
        int32_t length = AllocTemp(TK_Other);
        m_toRelease.push_back(EncodeRelease(TK_Other, length));
        Emit(INTOP_LDIND_I4, length, array, (int32_t)node->gtLenOffset);
        EmitBoundsCheck64(index, length, /* isLength64 */ false);
    }
    else
    {
        // The length of a string is at the same offset as the length of an array.
        assert(node->gtLenOffset == OFFSETOF__CORINFO_Array__length);
        Emit(INTOP_J_BOUNDS_ARR, index, array);
    }
    Emit(is64 ? INTOP_J_LEAX8 : INTOP_J_LEAX, dst, array, index, (int32_t)node->GetElemSize(),
         (int32_t)node->gtElemOffset);
}

// The first 64 KB count as null, see NULL_CHECK_SMALL in the interpreter
static bool IsNullPage(ssize_t address)
{
    return (size_t)address < 0x10000;
}

// EmitLoad: singleUse means that this is the only instruction that uses the address.
void InterpCodeGen::EmitLoad(var_types type, int32_t dst, const AddrMode& am, bool singleUse)
{
    // Rows: based, scaled index, absolute
    static const InterpOpcode ops[3][6] =
        {{INTOP_LDIND_I1, INTOP_LDIND_U1, INTOP_LDIND_I2, INTOP_LDIND_U2, INTOP_LDIND_I4, INTOP_LDIND_I8},
         {INTOP_J_LDX_I1, INTOP_J_LDX_U1, INTOP_J_LDX_I2, INTOP_J_LDX_U2, INTOP_J_LDX_4, INTOP_J_LDX_8},
         {INTOP_J_LDABS_I1, INTOP_J_LDABS_U1, INTOP_J_LDABS_I2, INTOP_J_LDABS_U2, INTOP_J_LDABS_4, INTOP_J_LDABS_8}};
    static const InterpOpcode elementOps[] = {INTOP_INVALID, INTOP_J_LDELEM_U1, INTOP_INVALID,
                                              INTOP_INVALID, INTOP_J_LDELEM_4,  INTOP_J_LDELEM_8};
    int                       column       = (type == TYP_BYTE)     ? 0
                                             : (type == TYP_UBYTE)  ? 1
                                             : (type == TYP_SHORT)  ? 2
                                             : (type == TYP_USHORT) ? 3
                                                                    : ((genTypeSize(type) == 4) ? 4 : 5);

    if (am.isLocal)
    {
        Emit(LocalLoadOp(type), dst, am.localOffset);
    }
    else if (am.isAbs && !IsNullPage(am.offset))
    {
        Emit(ops[2][column], dst, (int32_t)am.offset, (int32_t)((int64_t)am.offset >> 32));
    }
    else if (IsScaledIndex(am, type))
    {
        int32_t base  = Use(am.base);
        int32_t index = Use(am.index);
        if ((elementOps[column] != INTOP_INVALID) && TryFoldBoundsCheck(base, index))
        {
            Emit(elementOps[column], dst, base, index, (int32_t)am.offset);
            return;
        }
        Emit(ops[1][column], dst, base, index, (int32_t)am.offset);
    }
    else
    {
        int32_t offset;
        int32_t base = EmitBase(am, &offset);
        int32_t outerBase;
        int32_t outerOffset;
        if (singleUse && (column >= 4) && TryFoldLoad(INTOP_LDIND_I8, base, &outerBase, &outerOffset))
        {
            Emit((column == 4) ? INTOP_J_LDIND2_4 : INTOP_J_LDIND2_8, dst, outerBase, outerOffset, offset);
            return;
        }
        Emit(ops[0][column], dst, base, offset);
    }
}

void InterpCodeGen::EmitStore(var_types type, const AddrMode& am, int32_t src, bool barrier)
{
    static const InterpOpcode ops[3][5] =
        {{INTOP_STIND_I1, INTOP_STIND_I2, INTOP_STIND_I4, INTOP_STIND_I8, INTOP_STIND_O},
         {INTOP_J_STX_1, INTOP_J_STX_2, INTOP_J_STX_4, INTOP_J_STX_8, INTOP_J_STX_REF},
         {INTOP_J_STABS_1, INTOP_J_STABS_2, INTOP_J_STABS_4, INTOP_J_STABS_8, INTOP_INVALID}};
    int column = barrier ? 4 : genLog2(genTypeSize(type));

    if (am.isLocal)
    {
        EmitLocalStore(type, am.localOffset, src);
    }
    else if (am.isAbs && !IsNullPage(am.offset) && !barrier)
    {
        Emit(ops[2][column], src, (int32_t)am.offset, (int32_t)((int64_t)am.offset >> 32));
    }
    else if (IsScaledIndex(am, type))
    {
        int32_t base  = Use(am.base);
        int32_t index = Use(am.index);
        if (!barrier && (column >= 2) && TryFoldBoundsCheck(base, index))
        {
            Emit((column == 2) ? INTOP_J_STELEM_4 : INTOP_J_STELEM_8, base, index, src, (int32_t)am.offset);
            return;
        }
        Emit(ops[1][column], base, index, src, (int32_t)am.offset);
    }
    else
    {
        int32_t offset;
        int32_t base = EmitBase(am, &offset);
        if ((column == 2) && TryEmitAddToField(base, offset, src))
        {
            return;
        }
        Emit(ops[0][column], base, src, offset);
        KeepStoreApart(am);
    }
}

// TryEmitAddToField: field += value, if the last instructions load the field and compute the sum
bool InterpCodeGen::TryEmitAddToField(int32_t base, int32_t offset, int32_t src)
{
    if (!IsTempSlot(src) || (src == base))
    {
        return false;
    }

    int32_t sum  = m_lastInstr;
    bool    isR4 = IsLastInstr(INTOP_J_ADD_R4_MEM, 5);
    if ((isR4 || IsLastInstr(INTOP_J_ADD_I4_MEM, 5)) && (m_code[sum + 1] == src) && (m_code[sum + 3] == base) &&
        (m_code[sum + 4] == offset))
    {
        int32_t value = m_code[sum + 2];
        RemoveLastInstr();
        Emit(isR4 ? INTOP_J_ADDTO_R4 : INTOP_J_ADDTO_I4, base, offset, value);
        return true;
    }

    int32_t load = m_prevInstr;
    if (IsLastInstr(INTOP_ADD_I4_IMM, 4) && (m_code[sum + 1] == src) && IsInstr(load, sum, INTOP_LDIND_I4, 4))
    {
        int32_t field = m_code[load + 1];
        int32_t value = m_code[sum + 3];
        if ((m_code[sum + 2] == field) && IsTempSlot(field) && (field != base) && (m_code[load + 2] == base) &&
            (m_code[load + 3] == offset))
        {
            RemoveLastInstr();
            RemoveLastInstr();
            Emit(INTOP_J_ADDTO_I4_IMM, base, offset, value);
            return true;
        }
    }
    return false;
}

// EmitBase: Reduce an address mode to a base in the frame and an offset. An absolute address is all in the base, so
// that the null check of the opcode sees a small constant address.
int32_t InterpCodeGen::EmitBase(const AddrMode& am, int32_t* offset)
{
    assert(!am.isLocal);
    *offset = (int32_t)am.offset;
    if (!am.isAbs && (am.index == nullptr))
    {
        return Use(am.base);
    }

    TempKind kind = am.isAbs ? TK_Other : TK_Byref;
    int32_t  base = AllocTemp(kind);
    m_toRelease.push_back(EncodeRelease(kind, base));
    AddrMode lea = am;
    if (am.isAbs)
    {
        *offset = 0;
    }
    else
    {
        lea.offset = 0;
    }
    EmitLea(base, lea);
    return base;
}

bool InterpCodeGen::IsScaledIndex(const AddrMode& am, var_types type)
{
    return (am.index != nullptr) && !am.index64 && (am.scale == (ssize_t)genTypeSize(type));
}

//------------------------------------------------------------------------
// EmitStructTo: Copy a struct value into the frame at offset dst.
//
void InterpCodeGen::EmitStructTo(int32_t dst, GenTree* data, ClassLayout* layout)
{
    unsigned size = layout->GetSize();
    if (data->OperIs(GT_CNS_INT, GT_INIT_VAL))
    {
        if (data->OperIs(GT_INIT_VAL) || (data->AsIntCon()->IconValue() != 0))
        {
            Bailout("struct init with a value");
        }
        if (size == 4)
        {
            Emit(INTOP_LDC_I4_0, dst);
        }
        else if (size == 8)
        {
            Emit(INTOP_LDC_I8_0, dst);
        }
        else
        {
            Emit(INTOP_INITLOCALS, dst, (int32_t)size);
        }
        return;
    }
    if (data->OperIs(GT_FIELD_LIST))
    {
        for (GenTreeFieldList::Use& use : data->AsFieldList()->Uses())
        {
            size_t mark = m_toRelease.size();
            EmitLocalStore(use.GetType(), dst + (int32_t)use.GetOffset(), Use(use.GetNode()));
            ReleaseConsumed(mark);
        }
        return;
    }
    if (m_inFilter && data->OperIs(GT_LCL_VAR, GT_LCL_FLD) && Info(data).contained)
    {
        EmitParentLoad(TYP_STRUCT, dst, data->AsLclVarCommon(), size);
        return;
    }
    if (data->OperIsIndir() && Info(data).contained)
    {
        AddrMode am = GetAddr(data->AsIndir()->Addr());
        if (am.isLocal)
        {
            EmitStructMove(dst, am.localOffset, size);
            return;
        }
        if ((size == 8) && IsScaledIndex(am, TYP_LONG))
        {
            EmitLoad(TYP_LONG, dst, am);
            return;
        }
        int32_t offset;
        int32_t base = EmitBase(am, &offset);
        switch (size)
        {
            case 4:
                Emit(INTOP_LDIND_I4, dst, base, offset);
                break;
            case 8:
                Emit(INTOP_LDIND_I8, dst, base, offset);
                break;
            case 12:
                Emit(INTOP_J_LDIND_12, dst, base, offset);
                break;
            case 16:
                Emit(INTOP_J_LDIND_16, dst, base, offset);
                break;
            default:
                Emit(INTOP_LDIND_VT, dst, base, offset, (int32_t)size);
                break;
        }
        return;
    }
    EmitStructMove(dst, Use(data), size);
}

void InterpCodeGen::EmitBlockStore(GenTreeBlk* store)
{
    ClassLayout* layout = store->GetLayout();
    unsigned     size   = layout->GetSize();
    GenTree*     data   = store->Data();
    AddrMode     am     = GetAddr(store->Addr());

    if (am.isLocal)
    {
        EmitStructTo(am.localOffset, data, layout);
        return;
    }

    int32_t base;
    int32_t offset = (int32_t)am.offset;
    if ((am.index != nullptr) || am.isAbs || data->OperIs(GT_CNS_INT, GT_INIT_VAL))
    {
        TempKind kind = am.isAbs ? TK_Other : TK_Byref;
        base          = AllocTemp(kind);
        m_toRelease.push_back(EncodeRelease(kind, base));
        EmitLea(base, am);
        offset = 0;
    }
    else
    {
        base = Use(am.base);
    }

    if (data->OperIs(GT_CNS_INT, GT_INIT_VAL))
    {
        if (data->OperIs(GT_INIT_VAL) || (data->AsIntCon()->IconValue() != 0))
        {
            Bailout("block init with a value");
        }
        Emit(INTOP_ZEROBLK_IMM, base, (int32_t)size);
        return;
    }

    bool gc = layout->HasGCPtr();
    if (gc && (layout->IsCustomLayout() || (layout->GetClassHandle() == NO_CLASS_HANDLE)))
    {
        Bailout("block copy without a class");
    }

    if (data->OperIsIndir() && Info(data).contained)
    {
        AddrMode src = GetAddr(data->AsIndir()->Addr());
        if (!src.isLocal)
        {
            int32_t srcBase;
            int32_t srcOffset = (int32_t)src.offset;
            if ((src.index != nullptr) || src.isAbs)
            {
                TempKind kind = src.isAbs ? TK_Other : TK_Byref;
                srcBase       = AllocTemp(kind);
                m_toRelease.push_back(EncodeRelease(kind, srcBase));
                EmitLea(srcBase, src);
                srcOffset = 0;
            }
            else
            {
                srcBase = Use(src.base);
            }
            Emit(gc ? INTOP_J_CPOBJ : INTOP_J_CPBLK_IMM, base, srcBase, offset, srcOffset,
                 gc ? DataItem(layout->GetClassHandle()) : (int32_t)size);
            return;
        }
    }

    int32_t src = Use(data);
    if (gc)
    {
        Emit(INTOP_STIND_VT, base, src, offset, DataItem(layout->GetClassHandle()));
        return;
    }
    switch (size)
    {
        case 4:
            Emit(INTOP_STIND_I4, base, src, offset);
            KeepStoreApart(am);
            break;
        case 8:
            Emit(INTOP_STIND_I8, base, src, offset);
            break;
        case 12:
            Emit(INTOP_J_STIND_12, base, src, offset);
            break;
        case 16:
            Emit(INTOP_J_STIND_16, base, src, offset);
            break;
        default:
            Emit(INTOP_STIND_VT_NOREF, base, src, offset, (int32_t)size);
            break;
    }
}

//------------------------------------------------------------------------
// Arithmetic
//
static int TypeIndex(var_types type)
{
    switch (genActualType(type))
    {
        case TYP_INT:
            return 0;
        case TYP_FLOAT:
            return 2;
        case TYP_DOUBLE:
            return 3;
        default:
            return 1;
    }
}

void InterpCodeGen::EmitBinary(GenTree* node, int32_t dst)
{
    static const InterpOpcode addOps[]  = {INTOP_ADD_I4, INTOP_ADD_I8, INTOP_ADD_R4, INTOP_ADD_R8};
    static const InterpOpcode subOps[]  = {INTOP_SUB_I4, INTOP_SUB_I8, INTOP_SUB_R4, INTOP_SUB_R8};
    static const InterpOpcode mulOps[]  = {INTOP_MUL_I4, INTOP_MUL_I8, INTOP_MUL_R4, INTOP_MUL_R8};
    static const InterpOpcode divOps[]  = {INTOP_DIV_I4, INTOP_DIV_I8, INTOP_DIV_R4, INTOP_DIV_R8};
    static const InterpOpcode modOps[]  = {INTOP_REM_I4, INTOP_REM_I8, INTOP_REM_R4, INTOP_REM_R8};
    static const InterpOpcode udivOps[] = {INTOP_DIV_UN_I4, INTOP_DIV_UN_I8};
    static const InterpOpcode umodOps[] = {INTOP_REM_UN_I4, INTOP_REM_UN_I8};
    static const InterpOpcode andOps[]  = {INTOP_AND_I4, INTOP_AND_I8};
    static const InterpOpcode orOps[]   = {INTOP_OR_I4, INTOP_OR_I8};
    static const InterpOpcode xorOps[]  = {INTOP_XOR_I4, INTOP_XOR_I8};
    static const InterpOpcode shlOps[]  = {INTOP_SHL_I4, INTOP_SHL_I8};
    static const InterpOpcode shrOps[]  = {INTOP_SHR_I4, INTOP_SHR_I8};
    static const InterpOpcode shruOps[] = {INTOP_SHR_UN_I4, INTOP_SHR_UN_I8};
    static const InterpOpcode rolOps[]  = {INTOP_J_ROL_I4, INTOP_J_ROL_I8};
    static const InterpOpcode rorOps[]  = {INTOP_J_ROR_I4, INTOP_J_ROR_I8};

    GenTree* op1 = node->gtGetOp1();
    GenTree* op2 = node->gtGetOp2();
    int      t   = TypeIndex(node->TypeGet());
    int32_t  imm;

    if (node->gtOverflowEx())
    {
        bool         un = node->IsUnsigned();
        InterpOpcode op;
        switch (node->OperGet())
        {
            case GT_ADD:
                op = un ? (t ? INTOP_ADD_OVF_UN_I8 : INTOP_ADD_OVF_UN_I4) : (t ? INTOP_ADD_OVF_I8 : INTOP_ADD_OVF_I4);
                break;
            case GT_SUB:
                op = un ? (t ? INTOP_SUB_OVF_UN_I8 : INTOP_SUB_OVF_UN_I4) : (t ? INTOP_SUB_OVF_I8 : INTOP_SUB_OVF_I4);
                break;
            case GT_MUL:
                op = un ? (t ? INTOP_MUL_OVF_UN_I8 : INTOP_MUL_OVF_UN_I4) : (t ? INTOP_MUL_OVF_I8 : INTOP_MUL_OVF_I4);
                break;
            default:
                Bailout("overflow operator");
        }
        int32_t a = Use(op1);
        int32_t b = Use(op2);
        Emit(op, dst, a, b);
        return;
    }

    // a * b + c, a * b - c, c - a * b
    if (node->OperIs(GT_ADD, GT_SUB))
    {
        GenTree* mul = (op1->OperIs(GT_MUL) && Info(op1).contained)   ? op1
                       : (op2->OperIs(GT_MUL) && Info(op2).contained) ? op2
                                                                      : nullptr;
        if (mul != nullptr)
        {
            int32_t                   a         = Use(mul->gtGetOp1());
            int32_t                   b         = Use(mul->gtGetOp2());
            int32_t                   c         = Use((mul == op1) ? op2 : op1);
            static const InterpOpcode maddOps[] = {INTOP_J_MULADD_I4, INTOP_J_MULADD_I8, INTOP_J_MULADD_R4,
                                                   INTOP_J_MULADD_R8};
            int32_t                   bits;
            if (node->OperIs(GT_ADD))
            {
                if ((t == 2) && TryFoldConstant(b, &bits))
                {
                    Emit(INTOP_J_MULADD_R4_IMM, dst, a, bits, c);
                }
                else
                {
                    Emit(maddOps[t], dst, a, b, c);
                }
            }
            else if (mul == op1)
            {
                Emit((t == 2) ? INTOP_J_MULSUB_R4 : INTOP_J_MULSUB_R8, dst, a, b, c);
            }
            else
            {
                Emit((t == 2) ? INTOP_J_MULRSUB_R4 : INTOP_J_MULRSUB_R8, dst, a, b, c);
            }
            return;
        }
    }

    if ((t < 2) && IsImm(op2, &imm))
    {
        InterpOpcode op    = INTOP_INVALID;
        bool         is8   = (t == 1);
        int32_t      value = imm;
        switch (node->OperGet())
        {
            case GT_ADD:
                op = is8 ? INTOP_ADD_I8_IMM : INTOP_ADD_I4_IMM;
                break;
            case GT_SUB:
                if (imm != INT32_MIN)
                {
                    op    = is8 ? INTOP_ADD_I8_IMM : INTOP_ADD_I4_IMM;
                    value = -imm;
                }
                break;
            case GT_MUL:
                op = is8 ? INTOP_J_MUL_I8_IMM : INTOP_J_MUL_I4_IMM;
                break;
            case GT_AND:
                op = is8 ? INTOP_J_AND_I8_IMM : INTOP_J_AND_I4_IMM;
                break;
            case GT_OR:
                op = is8 ? INTOP_J_OR_I8_IMM : INTOP_J_OR_I4_IMM;
                break;
            case GT_XOR:
                op = is8 ? INTOP_J_XOR_I8_IMM : INTOP_J_XOR_I4_IMM;
                break;
            case GT_LSH:
                op = is8 ? INTOP_J_SHL_I8_IMM : INTOP_J_SHL_I4_IMM;
                break;
            case GT_RSH:
                op = is8 ? INTOP_J_SHR_I8_IMM : INTOP_J_SHR_I4_IMM;
                break;
            case GT_RSZ:
                op = is8 ? INTOP_J_SHR_UN_I8_IMM : INTOP_J_SHR_UN_I4_IMM;
                break;
            default:
                break;
        }
        if (op != INTOP_INVALID)
        {
            Emit(op, dst, Use(op1), value);
            return;
        }
    }
    if ((t < 2) && node->OperIs(GT_SUB) && IsImm(op1, &imm))
    {
        Emit((t == 1) ? INTOP_J_RSUB_I8_IMM : INTOP_J_RSUB_I4_IMM, dst, Use(op2), imm);
        return;
    }

    const InterpOpcode* ops;
    switch (node->OperGet())
    {
        case GT_ADD:
            ops = addOps;
            break;
        case GT_SUB:
            ops = subOps;
            break;
        case GT_MUL:
            ops = mulOps;
            break;
        case GT_DIV:
            ops = divOps;
            break;
        case GT_MOD:
            ops = modOps;
            break;
        default:
            if (t >= 2)
            {
                Bailout("floating-point operator");
            }
            switch (node->OperGet())
            {
                case GT_UDIV:
                    ops = udivOps;
                    break;
                case GT_UMOD:
                    ops = umodOps;
                    break;
                case GT_AND:
                    ops = andOps;
                    break;
                case GT_OR:
                    ops = orOps;
                    break;
                case GT_XOR:
                    ops = xorOps;
                    break;
                case GT_LSH:
                    ops = shlOps;
                    break;
                case GT_RSH:
                    ops = shrOps;
                    break;
                case GT_RSZ:
                    ops = shruOps;
                    break;
                case GT_ROL:
                    ops = rolOps;
                    break;
                case GT_ROR:
                    ops = rorOps;
                    break;
                default:
                    Bailout("binary operator");
            }
            break;
    }
    int32_t a = Use(op1);
    int32_t b = Use(op2);
    if (!TryEmitBinaryFolded(node->OperGet(), node->TypeGet(), dst, a, b))
    {
        Emit(ops[t], dst, a, b);
    }
}

// TryEmitBinaryFolded: Emit an operation together with the load of a field or constant that the last instruction does.
bool InterpCodeGen::TryEmitBinaryFolded(genTreeOps oper, var_types type, int32_t dst, int32_t a, int32_t b)
{
    // Rows: int, float; columns: add, subtract, multiply
    static const InterpOpcode memOps[2][3]        = {{INTOP_J_ADD_I4_MEM, INTOP_J_SUB_I4_MEM, INTOP_INVALID},
                                                     {INTOP_J_ADD_R4_MEM, INTOP_J_SUB_R4_MEM, INTOP_J_MUL_R4_MEM}};
    static const InterpOpcode reverseMemOps[2][3] = {{INTOP_J_ADD_I4_MEM, INTOP_J_RSUB_I4_MEM, INTOP_INVALID},
                                                     {INTOP_J_ADD_R4_MEM, INTOP_J_RSUB_R4_MEM, INTOP_J_MUL_R4_MEM}};

    int column = (oper == GT_ADD) ? 0 : (oper == GT_SUB) ? 1 : (oper == GT_MUL) ? 2 : -1;
    if ((column < 0) || !((type == TYP_INT) || (type == TYP_FLOAT)))
    {
        return false;
    }
    int     row = (type == TYP_FLOAT) ? 1 : 0;
    int32_t base;
    int32_t offset;
    if (memOps[row][column] != INTOP_INVALID)
    {
        if (TryFoldLoad(INTOP_LDIND_I4, b, &base, &offset))
        {
            Emit(memOps[row][column], dst, a, base, offset);
            return true;
        }
        if (TryFoldLoad(INTOP_LDIND_I4, a, &base, &offset))
        {
            Emit(reverseMemOps[row][column], dst, b, base, offset);
            return true;
        }
    }
    int32_t bits;
    if (type == TYP_FLOAT)
    {
        if (TryFoldConstant(b, &bits))
        {
            // x - constant is x + -constant
            Emit((oper == GT_MUL) ? INTOP_J_MUL_R4_IMM : INTOP_J_ADD_R4_IMM, dst, a,
                 (oper == GT_SUB) ? (bits ^ INT32_MIN) : bits);
            return true;
        }
        if ((oper != GT_SUB) && TryFoldConstant(a, &bits))
        {
            Emit((oper == GT_MUL) ? INTOP_J_MUL_R4_IMM : INTOP_J_ADD_R4_IMM, dst, b, bits);
            return true;
        }
    }
    return false;
}

static RelopCond CondOf(GenTree* relop, bool floating, bool* ok)
{
    // For floating point, "un" means that the result is true if an operand is NaN.
    bool un = floating ? ((relop->gtFlags & GTF_RELOP_NAN_UN) != 0) : relop->IsUnsigned();
    *ok     = true;
    switch (relop->OperGet())
    {
        case GT_EQ:
            *ok = !floating || !un;
            return RC_EQ;
        case GT_NE:
            *ok = !floating || un;
            return RC_NE;
        case GT_LT:
            return un ? RC_LT_UN : RC_LT;
        case GT_LE:
            return un ? RC_LE_UN : RC_LE;
        case GT_GT:
            return un ? RC_GT_UN : RC_GT;
        default:
            return un ? RC_GE_UN : RC_GE;
    }
}

static RelopCond SwapCond(RelopCond c)
{
    static const RelopCond map[] = {RC_EQ, RC_NE, RC_GT, RC_GE, RC_LT, RC_LE, RC_GT_UN, RC_GE_UN, RC_LT_UN, RC_LE_UN};
    return map[c];
}

static RelopCond ReverseCond(RelopCond c, bool floating)
{
    static const RelopCond map[]   = {RC_NE, RC_EQ, RC_GE, RC_GT, RC_LE, RC_LT, RC_GE_UN, RC_GT_UN, RC_LE_UN, RC_LT_UN};
    static const RelopCond mapFp[] = {RC_NE, RC_EQ, RC_GE_UN, RC_GT_UN, RC_LE_UN, RC_LT_UN, RC_GE, RC_GT, RC_LE, RC_LT};
    return floating ? mapFp[c] : map[c];
}

#define COND_ROW(P, S)                                                                                                 \
    {P##EQ##S, P##NE##S, P##LT##S, P##LE##S, P##GT##S, P##GE##S, P##LT_UN##S, P##LE_UN##S, P##GT_UN##S, P##GE_UN##S}

void InterpCodeGen::EmitCompareValue(GenTree* node, int32_t dst)
{
    static const InterpOpcode ops[4][RC_Count] =
        {{INTOP_CEQ_I4, INTOP_INVALID, INTOP_CLT_I4, INTOP_INVALID, INTOP_CGT_I4, INTOP_INVALID, INTOP_CLT_UN_I4,
          INTOP_INVALID, INTOP_CGT_UN_I4, INTOP_INVALID},
         {INTOP_CEQ_I8, INTOP_INVALID, INTOP_CLT_I8, INTOP_INVALID, INTOP_CGT_I8, INTOP_INVALID, INTOP_CLT_UN_I8,
          INTOP_INVALID, INTOP_CGT_UN_I8, INTOP_INVALID},
         {INTOP_CEQ_R4, INTOP_INVALID, INTOP_CLT_R4, INTOP_INVALID, INTOP_CGT_R4, INTOP_INVALID, INTOP_CLT_UN_R4,
          INTOP_INVALID, INTOP_CGT_UN_R4, INTOP_INVALID},
         {INTOP_CEQ_R8, INTOP_INVALID, INTOP_CLT_R8, INTOP_INVALID, INTOP_CGT_R8, INTOP_INVALID, INTOP_CLT_UN_R8,
          INTOP_INVALID, INTOP_CGT_UN_R8, INTOP_INVALID}};

    GenTree*  op1 = node->gtGetOp1();
    GenTree*  op2 = node->gtGetOp2();
    int       t   = TypeIndex(op1->TypeGet());
    bool      ok;
    RelopCond cond = CondOf(node, t >= 2, &ok);
    if (!ok)
    {
        Bailout("floating-point comparison");
    }
    int32_t a = Use(op1);
    int32_t b = Use(op2);
    if (ops[t][cond] != INTOP_INVALID)
    {
        Emit(ops[t][cond], dst, a, b);
        return;
    }
    Emit(ops[t][ReverseCond(cond, t >= 2)], dst, a, b);
    Emit(INTOP_J_XOR_I4_IMM, dst, dst, 1);
}

void InterpCodeGen::EmitJTrue(GenTree* node)
{
    static const InterpOpcode regOps[4][RC_Count] =
        {{INTOP_BEQ_I4, INTOP_BNE_UN_I4, INTOP_BLT_I4, INTOP_BLE_I4, INTOP_BGT_I4, INTOP_BGE_I4, INTOP_BLT_UN_I4,
          INTOP_BLE_UN_I4, INTOP_BGT_UN_I4, INTOP_BGE_UN_I4},
         {INTOP_BEQ_I8, INTOP_BNE_UN_I8, INTOP_BLT_I8, INTOP_BLE_I8, INTOP_BGT_I8, INTOP_BGE_I8, INTOP_BLT_UN_I8,
          INTOP_BLE_UN_I8, INTOP_BGT_UN_I8, INTOP_BGE_UN_I8},
         {INTOP_BEQ_R4, INTOP_BNE_UN_R4, INTOP_BLT_R4, INTOP_BLE_R4, INTOP_BGT_R4, INTOP_BGE_R4, INTOP_BLT_UN_R4,
          INTOP_BLE_UN_R4, INTOP_BGT_UN_R4, INTOP_BGE_UN_R4},
         {INTOP_BEQ_R8, INTOP_BNE_UN_R8, INTOP_BLT_R8, INTOP_BLE_R8, INTOP_BGT_R8, INTOP_BGE_R8, INTOP_BLT_UN_R8,
          INTOP_BLE_UN_R8, INTOP_BGT_UN_R8, INTOP_BGE_UN_R8}};
    static const InterpOpcode immOps[2][RC_Count]  = {COND_ROW(INTOP_J_B, _I4_IMM),
                                                      {INTOP_J_BEQ_I8_IMM, INTOP_J_BNE_I8_IMM}};
    static const InterpOpcode loopOps[RC_Count]    = COND_ROW(INTOP_J_BL, _I4);
    static const InterpOpcode loopImmOps[RC_Count] = COND_ROW(INTOP_J_BL, _I4_IMM);
    static const InterpOpcode addOps[RC_Count]     = {INTOP_INVALID,      INTOP_J_ADDBLNE_I4, INTOP_J_ADDBLLT_I4,
                                                      INTOP_J_ADDBLLE_I4, INTOP_J_ADDBLGT_I4, INTOP_J_ADDBLGE_I4,
                                                      INTOP_INVALID,      INTOP_INVALID,      INTOP_INVALID,
                                                      INTOP_INVALID};
    static const InterpOpcode addImmOps[RC_Count]  = {INTOP_INVALID,          INTOP_J_ADDBLNE_I4_IMM,
                                                      INTOP_J_ADDBLLT_I4_IMM, INTOP_J_ADDBLLE_I4_IMM,
                                                      INTOP_J_ADDBLGT_I4_IMM, INTOP_J_ADDBLGE_I4_IMM,
                                                      INTOP_INVALID,          INTOP_INVALID,
                                                      INTOP_INVALID,          INTOP_INVALID};

    BasicBlock* target  = m_block->GetTrueTarget();
    BasicBlock* other   = m_block->GetFalseTarget();
    GenTree*    relop   = node->gtGetOp1();
    bool        reverse = m_block->NextIs(target);
    if (reverse)
    {
        std::swap(target, other);
    }
    bool loop = IsBackEdge(target);

    if (!relop->OperIs(GT_EQ, GT_NE, GT_LT, GT_LE, GT_GT, GT_GE) || !Info(relop).contained)
    {
        int32_t src = Use(relop);
        if (loop)
        {
            Op(INTOP_SAFEPOINT);
        }
        Emit(reverse ? INTOP_BRFALSE_I4 : INTOP_BRTRUE_I4, src);
        EmitTarget(m_lastInstr, target);
        EmitJump(other);
        return;
    }

    GenTree*  op1 = relop->gtGetOp1();
    GenTree*  op2 = relop->gtGetOp2();
    int       t   = TypeIndex(op1->TypeGet());
    bool      ok;
    RelopCond cond = CondOf(relop, t >= 2, &ok);
    if (!ok)
    {
        Bailout("floating-point comparison");
    }
    if (reverse)
    {
        cond = ReverseCond(cond, t >= 2);
    }
    int32_t imm = 0;
    if ((t < 2) && IsImm(op1, &imm) && !IsImm(op2, &imm))
    {
        std::swap(op1, op2);
        cond = SwapCond(cond);
    }
    bool    hasImm = ((t == 0) || ((t == 1) && (cond <= RC_NE))) && IsImm(op2, &imm);
    int32_t last   = m_lastInstr;
    int32_t a      = Use(op1);
    int32_t b      = hasImm ? imm : Use(op2);

    // i += step; if (i < limit) goto loop
    if (loop && (t == 0) && (last >= 0) && (last == m_lastInstr) && (m_code[last] == INTOP_ADD_I4_IMM) &&
        (addOps[cond] != INTOP_INVALID) && (m_code[last + 1] == m_code[last + 2]) &&
        ((m_code[last + 1] == a) || (!hasImm && (m_code[last + 1] == b))) && !(!hasImm && (a == b)))
    {
        if (!hasImm && (m_code[last + 1] == b))
        {
            std::swap(a, b);
            cond = SwapCond(cond);
        }
        int32_t step = m_code[last + 3];
        RemoveLastInstr();
        Emit(hasImm ? addImmOps[cond] : addOps[cond], a, step, b);
        EmitTarget(m_lastInstr, target);
        EmitJump(other);
        return;
    }

    if (loop && (t == 0))
    {
        Emit(hasImm ? loopImmOps[cond] : loopOps[cond], a, b);
    }
    else
    {
        if (loop)
        {
            Op(INTOP_SAFEPOINT);
        }
        Emit(hasImm ? immOps[t][cond] : regOps[t][cond], a, b);
    }
    EmitTarget(m_lastInstr, target);
    EmitJump(other);
}

void InterpCodeGen::EmitSwitch(GenTree* node)
{
    BBswtDesc* desc = m_block->GetSwitchTargets();
    if (!desc->HasDefaultCase())
    {
        Bailout("switch without default");
    }
    unsigned count = desc->GetCaseCount() - 1;
    int32_t  src   = Use(node->gtGetOp1());
    bool     loop  = false;
    for (unsigned i = 0; i <= count; i++)
    {
        loop |= IsBackEdge(desc->GetCases()[i]->getDestinationBlock());
    }
    if (loop)
    {
        Op(INTOP_SAFEPOINT);
    }
    if (genTypeSize(genActualType(node->gtGetOp1())) == 8)
    {
        // The opcode reads 32 bits. The JIT makes such a switch out of comparisons of a long with constants.
        Emit(INTOP_BGE_UN_I8, src, Constant(count, /* is8 */ true));
        EmitTarget(m_lastInstr, desc->GetCases()[count]->getDestinationBlock());
    }
    Emit(INTOP_SWITCH, src, (int32_t)count);
    for (unsigned i = 0; i < count; i++)
    {
        EmitTarget((int32_t)m_code.size(), desc->GetCases()[i]->getDestinationBlock());
    }
    EmitJump(desc->GetCases()[count]->getDestinationBlock());
}

void InterpCodeGen::EmitCast(GenTreeCast* cast, int32_t dst)
{
    GenTree*  op   = cast->CastOp();
    var_types to   = cast->CastToType();
    var_types from = genActualType(op);
    bool      un   = cast->IsUnsigned();
    int32_t   src  = Use(op);

    if (varTypeIsGC(from))
    {
        from = TYP_LONG;
    }

#define CONV_ROW(P)                                                                                                    \
    {                                                                                                                  \
        P##I4, P##I8, P##R4, P##R8                                                                                     \
    }
    int f = TypeIndex(from);
    if (cast->gtOverflow())
    {
        static const InterpOpcode ovf[8][4]   = {CONV_ROW(INTOP_CONV_OVF_I1_),
                                                 CONV_ROW(INTOP_CONV_OVF_U1_),
                                                 CONV_ROW(INTOP_CONV_OVF_I2_),
                                                 CONV_ROW(INTOP_CONV_OVF_U2_),
                                                 {INTOP_MOV_4, INTOP_CONV_OVF_I4_I8, INTOP_CONV_OVF_I4_R4,
                                                  INTOP_CONV_OVF_I4_R8},
                                                 CONV_ROW(INTOP_CONV_OVF_U4_),
                                                 {INTOP_CONV_I8_I4, INTOP_MOV_8, INTOP_CONV_OVF_I8_R4,
                                                  INTOP_CONV_OVF_I8_R8},
                                                 CONV_ROW(INTOP_CONV_OVF_U8_)};
        static const InterpOpcode ovfUn[8][2] = {{INTOP_CONV_OVF_I1_U4, INTOP_CONV_OVF_I1_U8},
                                                 {INTOP_CONV_OVF_U1_U4, INTOP_CONV_OVF_U1_U8},
                                                 {INTOP_CONV_OVF_I2_U4, INTOP_CONV_OVF_I2_U8},
                                                 {INTOP_CONV_OVF_U2_U4, INTOP_CONV_OVF_U2_U8},
                                                 {INTOP_CONV_OVF_I4_U4, INTOP_CONV_OVF_I4_U8},
                                                 {INTOP_MOV_4, INTOP_CONV_OVF_U4_U8},
                                                 {INTOP_CONV_I8_U4, INTOP_CONV_OVF_I8_U8},
                                                 {INTOP_CONV_I8_U4, INTOP_MOV_8}};
        int                       row;
        switch (to)
        {
            case TYP_BYTE:
                row = 0;
                break;
            case TYP_UBYTE:
                row = 1;
                break;
            case TYP_SHORT:
                row = 2;
                break;
            case TYP_USHORT:
                row = 3;
                break;
            case TYP_INT:
                row = 4;
                break;
            case TYP_UINT:
                row = 5;
                break;
            case TYP_LONG:
                row = 6;
                break;
            case TYP_ULONG:
                row = 7;
                break;
            default:
                Bailout("checked cast");
        }
        Emit((un && (f < 2)) ? ovfUn[row][f] : ovf[row][f], dst, src);
        return;
    }

    InterpOpcode opcode;
    switch (to)
    {
        case TYP_BYTE:
        {
            static const InterpOpcode ops[] = CONV_ROW(INTOP_CONV_I1_);
            opcode                          = ops[f];
            break;
        }
        case TYP_UBYTE:
        {
            static const InterpOpcode ops[] = CONV_ROW(INTOP_CONV_U1_);
            opcode                          = ops[f];
            break;
        }
        case TYP_SHORT:
        {
            static const InterpOpcode ops[] = CONV_ROW(INTOP_CONV_I2_);
            opcode                          = ops[f];
            break;
        }
        case TYP_USHORT:
        {
            static const InterpOpcode ops[] = CONV_ROW(INTOP_CONV_U2_);
            opcode                          = ops[f];
            break;
        }
        case TYP_INT:
        {
            static const InterpOpcode ops[] = {INTOP_MOV_4, INTOP_MOV_4, INTOP_CONV_I4_R4, INTOP_CONV_I4_R8};
            opcode                          = ops[f];
            break;
        }
        case TYP_UINT:
        {
            static const InterpOpcode ops[] = {INTOP_MOV_4, INTOP_MOV_4, INTOP_CONV_U4_R4, INTOP_CONV_U4_R8};
            opcode                          = ops[f];
            break;
        }
        case TYP_LONG:
        case TYP_ULONG:
        {
            static const InterpOpcode ops[]  = {INTOP_CONV_I8_I4, INTOP_MOV_8, INTOP_CONV_I8_R4, INTOP_CONV_I8_R8};
            static const InterpOpcode opsU[] = {INTOP_CONV_I8_U4, INTOP_MOV_8, INTOP_CONV_U8_R4, INTOP_CONV_U8_R8};
            opcode                           = ((f < 2) ? un : (to == TYP_ULONG)) ? opsU[f] : ops[f];
            break;
        }
        case TYP_FLOAT:
        {
            static const InterpOpcode ops[]  = {INTOP_CONV_R4_I4, INTOP_CONV_R4_I8, INTOP_MOV_4, INTOP_CONV_R4_R8};
            static const InterpOpcode opsU[] = {INTOP_CONV_R4_UN_I4, INTOP_CONV_R4_UN_I8, INTOP_MOV_4,
                                                INTOP_CONV_R4_R8};
            opcode                           = un ? opsU[f] : ops[f];
            break;
        }
        case TYP_DOUBLE:
        {
            static const InterpOpcode ops[]  = {INTOP_CONV_R8_I4, INTOP_CONV_R8_I8, INTOP_CONV_R8_R4, INTOP_MOV_8};
            static const InterpOpcode opsU[] = {INTOP_CONV_R8_UN_I4, INTOP_CONV_R8_UN_I8, INTOP_CONV_R8_R4,
                                                INTOP_MOV_8};
            opcode                           = un ? opsU[f] : ops[f];
            break;
        }
        default:
            Bailout("cast");
    }
    Emit(opcode, dst, src);
}

void InterpCodeGen::EmitIntrinsic(GenTreeIntrinsic* node, int32_t dst)
{
    bool         r4 = node->TypeIs(TYP_FLOAT);
    InterpOpcode op;
    switch (node->gtIntrinsicName)
    {
        case NI_System_Math_Sqrt:
            op = r4 ? INTOP_SQRT_R4 : INTOP_SQRT_R8;
            break;
        case NI_System_Math_Abs:
            op = r4 ? INTOP_J_ABS_R4 : INTOP_J_ABS_R8;
            break;
        case NI_System_Math_Ceiling:
            op = r4 ? INTOP_J_CEIL_R4 : INTOP_J_CEIL_R8;
            break;
        case NI_System_Math_Floor:
            op = r4 ? INTOP_J_FLOOR_R4 : INTOP_J_FLOOR_R8;
            break;
        case NI_System_Math_Truncate:
            op = r4 ? INTOP_J_TRUNC_R4 : INTOP_J_TRUNC_R8;
            break;
        case NI_System_Math_Round:
            op = r4 ? INTOP_J_ROUND_R4 : INTOP_J_ROUND_R8;
            break;
        case NI_System_Math_MaxNative:
            op = r4 ? INTOP_J_MAX_R4 : INTOP_J_MAX_R8;
            break;
        case NI_System_Math_MinNative:
            op = r4 ? INTOP_J_MIN_R4 : INTOP_J_MIN_R8;
            break;
        default:
            Bailout("intrinsic");
    }
    if (node->gtGetOp2IfPresent() != nullptr)
    {
        int32_t op1 = Use(node->gtGetOp1());
        Emit(op, dst, op1, Use(node->gtGetOp2()));
        return;
    }
    Emit(op, dst, Use(node->gtGetOp1()));
}

//------------------------------------------------------------------------
// Calls
//
void InterpCodeGen::EmitArg(int32_t dst, CallArg& arg)
{
    GenTree*  node = arg.GetNode();
    var_types type = arg.GetSignatureType();
    size_t    mark = m_toRelease.size();
    if (varTypeIsStruct(type))
    {
        if (varTypeIsStruct(node) || node->OperIs(GT_FIELD_LIST))
        {
            EmitStructTo(dst, node, arg.GetSignatureLayout());
        }
        else if (node->IsIntegralConst(0))
        {
            // A zeroed struct is an int constant here, whatever the size of the struct
            for (unsigned offset = 0; offset < arg.GetSignatureLayout()->GetSize(); offset += 8)
            {
                Emit(INTOP_LDC_I8_0, dst + (int32_t)offset);
            }
        }
        else
        {
            EmitMove(TYP_LONG, dst, Use(node));
        }
    }
    else if (varTypeIsSmall(type))
    {
        // The callee expects small integers to be extended.
        Emit(LocalLoadOp(type), dst, Use(node));
    }
    else if (node->OperIs(GT_CNS_INT, GT_CNS_DBL) && !m_inLoop && !IsWidened(type, node))
    {
        EmitConstant(dst, ConstantBits(node), genTypeSize(node) == 8);
    }
    else
    {
        int32_t src = UseAs(type, node);
        if (src == dst)
        {
            // See ArgumentSlot
        }
        else
        {
            Emit((genTypeSize(type) == 8) ? INTOP_MOV_8 : INTOP_MOV_4, dst, src);
        }
    }
    ReleaseConsumed(mark);
}

//------------------------------------------------------------------------
// CheckFrameSize: Give up on a method that needs too large a frame. The limit is far below the size of the interpreter
// stack, and keeps all offsets in the range that EncodeRelease can store.
//
void InterpCodeGen::CheckFrameSize(int32_t size)
{
    const int32_t MaxFrameSize = 1024 * 1024;
    if (size > MaxFrameSize)
    {
        Bailout("frame size");
    }
}

//------------------------------------------------------------------------
// CheckFrameGrowth: Give up on a method if inlining has made its frame much larger, because a recursion could overflow
// the stack then. The frame contains the locals of all inlined methods, also of the ones that are never called.
// The stack is eight times as large as an interpreter without inlining needs (INTERP_STACK_SIZE), so the frame may be
// eight times as large as what the method itself needs for its locals and its evaluation stack.
//
void InterpCodeGen::CheckFrameGrowth()
{
    const size_t MaxGrowth = 8;
    const size_t AnySize   = 2048; // Small frames don't matter

    size_t size = m_compiler->info.compMaxStack * (size_t)8;
    for (unsigned lclNum = 0; lclNum < m_compiler->info.compLocalsCount; lclNum++)
    {
        LclVarDsc* varDsc = m_compiler->lvaGetDesc(lclNum);
        size += varTypeIsStruct(varDsc) ? roundUp(varDsc->GetLayout()->GetSize(), 8u) : 8;
    }
    if ((size_t)(m_callArgs + m_maxCallArgs) > max(size * MaxGrowth, AnySize))
    {
        Bailout("frame growth");
    }
}

// PlaceArg: Get the frame offset of the next argument or parameter, see InterpClassifier::PlaceArg.
int32_t InterpCodeGen::PlaceArg(int32_t* next, ClassLayout* structLayout)
{
    unsigned nextOffset = (unsigned)*next;
    int32_t  offset     = (int32_t)InterpClassifier::PlaceArg(m_compiler, &nextOffset, structLayout);
    *next               = (int32_t)nextOffset;
    CheckFrameSize(*next);
    return offset;
}

// ArgumentSlot: If a value is an argument of a call and there is no other call before that one, it can be computed
// right into the slot of the argument. Returns -1 if not. Nothing but calls writes to the outgoing arguments.
int32_t InterpCodeGen::ArgumentSlot(int32_t index)
{
    NodeInfo& info = m_nodes[index];
    GenTree*  user = m_nodes[info.user].node;
    if (!user->IsCall() || user->IsHelperCall() || varTypeIsStruct(info.node))
    {
        return -1;
    }
    for (int32_t i = index + 1; i < info.user; i++)
    {
        if (m_nodes[i].node->IsCall())
        {
            return -1;
        }
    }
    int32_t next = m_callArgs;
    for (CallArg& arg : user->AsCall()->gtArgs.Args())
    {
        if (arg.GetWellKnownArg() == WellKnownArg::RetBuffer)
        {
            continue;
        }
        bool    isStruct = varTypeIsStruct(arg.GetSignatureType());
        int32_t slot     = PlaceArg(&next, isStruct ? arg.GetSignatureLayout() : nullptr);
        if (arg.GetNode() == info.node)
        {
            bool direct =
                !isStruct && !varTypeIsSmall(arg.GetSignatureType()) && !IsWidened(arg.GetSignatureType(), info.node);
            return direct ? slot : -1;
        }
    }
    return -1;
}

bool InterpCodeGen::TryEmitHelper(GenTreeCall* call, int32_t dst)
{
    CorInfoHelpFunc helper = Compiler::eeGetHelperNum(call->gtCallMethHnd);
    if (helper == CORINFO_HELP_THROW)
    {
        Emit(INTOP_THROW, Use(call->gtArgs.GetArgByIndex(0)->GetNode()));
        Emit(0);
        Emit(0);
        return true;
    }
    if (helper == CORINFO_HELP_RETHROW)
    {
        Op(INTOP_RETHROW);
        return true;
    }

    if (helper == CORINFO_HELP_ARRADDR_ST)
    {
        GenTree* index = call->gtArgs.GetArgByIndex(1)->GetNode();
        int32_t  imm;
        if (IsIndexCast(index) || IsImm(index, &imm))
        {
            int32_t arr = Use(call->gtArgs.GetArgByIndex(0)->GetNode());
            int32_t idx = Use(index->OperIs(GT_CAST) ? index->AsCast()->CastOp() : index);
            int32_t val = Use(call->gtArgs.GetArgByIndex(2)->GetNode());
            Emit(INTOP_STELEM_REF, arr, idx, val);
            return true;
        }
    }

    int32_t args[5];
    int     count = 0;
    for (CallArg& arg : call->gtArgs.Args())
    {
        GenTree* node = arg.GetNode();
        if ((count == 5) || varTypeIsStruct(node) || varTypeIsFloating(node))
        {
            Bailout("helper signature");
        }
        int32_t src = Use(node);
        if ((genTypeSize(genActualType(node)) == 4) && !node->OperIs(GT_CNS_INT))
        {
            // The handler passes whole 64-bit slots. Extend the value, native helpers may rely on it.
            int32_t temp = AllocTemp(TK_Other);
            m_toRelease.push_back(EncodeRelease(TK_Other, temp));
            Emit(varTypeIsUnsigned(arg.GetSignatureType()) ? INTOP_CONV_I8_U4 : INTOP_CONV_I8_I4, temp, src);
            src = temp;
        }
        args[count++] = src;
    }
    // Some helpers return a struct that holds just a reference, for example a RuntimeFieldHandle.
    if (varTypeIsFloating(call) ||
        (varTypeIsStruct(call) && (m_compiler->typGetObjLayout(call->gtRetClsHnd)->GetSize() != 8)))
    {
        Bailout("helper return type");
    }
    static const InterpOpcode ops[] = {INTOP_J_HELPER_0, INTOP_J_HELPER_1, INTOP_J_HELPER_2,
                                       INTOP_J_HELPER_3, INTOP_J_HELPER_4, INTOP_J_HELPER_5};
    Emit(ops[count], dst, HelperData(helper));
    for (int i = 0; i < count; i++)
    {
        Emit(args[i]);
    }
    return true;
}

//------------------------------------------------------------------------
// IsMarshaledPInvoke: Whether a P/Invoke method is called through its IL stub. Otherwise, INTOP_CALL_PINVOKE calls
// the native function directly.
//
bool InterpCodeGen::IsMarshaledPInvoke(CORINFO_METHOD_HANDLE method)
{
    Compiler* comp = m_compiler;
    if (comp->opts.compNoPInvokeInlineCB && ((comp->info.compFlags & CORINFO_FLG_PINVOKE) == 0))
    {
        return true; // a profiler wants to see the transitions
    }
    CORINFO_SIG_INFO sig;
    comp->info.compCompHnd->getMethodSig(method, &sig);
    return comp->info.compCompHnd->pInvokeMarshalingRequired(method, &sig);
}

//------------------------------------------------------------------------
// IsNativeStructCall: Whether this calls a native function that returns a struct. The native ABIs can pass a buffer for
// the result, which must not overlap anything that the function can access, such as `x` in `x = Native(&x)`.
//
bool InterpCodeGen::IsNativeStructCall(GenTreeCall* call)
{
    if (call->IsHelperCall() || (call->gtRetClsHnd == NO_CLASS_HANDLE))
    {
        return false;
    }
    return call->IsUnmanaged() || (call->IsPInvoke() && !IsMarshaledPInvoke(call->gtCallMethHnd));
}

void InterpCodeGen::EmitCall(GenTreeCall* call, int32_t dst)
{
    if (call->IsTailCall())
    {
        Bailout("tail call");
    }
    if (call->IsAsync())
    {
        Bailout("async call");
    }
    if (call->IsVarargs() || (call->IsUnmanaged() && (call->gtCallType != CT_INDIRECT)))
    {
        Bailout("call kind");
    }

    m_hasCall = true;

    // A struct returned through a hidden buffer is written straight into the frame.
    CallArg*     retBuf       = call->gtArgs.GetRetBufferArg();
    int32_t      retTemp      = -1;
    ClassLayout* retBufLayout = nullptr;
    AddrMode     retAddr;
    if (retBuf != nullptr)
    {
        retBufLayout = m_compiler->typGetObjLayout(call->gtRetClsHnd);
        retAddr      = GetAddr(retBuf->GetNode());
        if (retAddr.isLocal && FillsSlots(retBuf->GetNode(), retBufLayout->GetSize()) && !IsNativeStructCall(call))
        {
            dst = retAddr.localOffset;
        }
        else if (retBuf->GetNode()->OperIs(GT_LCL_VAR) &&
                 (retBuf->GetNode()->AsLclVar()->GetLclNum() == m_compiler->info.compRetBuffArg) && !m_inFilter)
        {
            dst = m_retHome;
        }
        else
        {
            int32_t index = AllocStructTemp(retBufLayout);
            m_toRelease.push_back(EncodeRelease(TK_Count, index));
            retTemp = dst = m_structTemps[index].offset;
        }
    }

    if (call->IsHelperCall())
    {
        if (retBuf != nullptr)
        {
            Bailout("helper with return buffer");
        }
        TryEmitHelper(call, dst);
        return;
    }

    // The target of an indirect call must be computed before the arguments are moved.
    int32_t target = -1;
    if (call->gtControlExpr != nullptr)
    {
        target = Use(call->gtControlExpr);
    }
    else if (call->gtCallType == CT_INDIRECT)
    {
        Bailout("indirect call without target");
    }

    int32_t next = m_callArgs;
    // For delegates: the size of the arguments after the first one, up to the first argument that is aligned to
    // INTERP_STACK_ALIGNMENT
    int32_t sizeBeforeAlignment = 0;
    bool    foundAligned        = false;
    for (CallArg& arg : call->gtArgs.Args())
    {
        switch (arg.GetWellKnownArg())
        {
            case WellKnownArg::RetBuffer:
                continue;
            case WellKnownArg::None:
            case WellKnownArg::ThisPointer:
            case WellKnownArg::InstParam:
                break;
            default:
                Bailout("special argument");
        }
        ClassLayout* layout = varTypeIsStruct(arg.GetSignatureType()) ? arg.GetSignatureLayout() : nullptr;
        bool         first  = (next == m_callArgs);
        EmitArg(PlaceArg(&next, layout), arg);
        if (!first && !foundAligned)
        {
            foundAligned = (InterpClassifier::ArgAlignment(m_compiler, layout) == INTERP_STACK_ALIGNMENT);
            if (!foundAligned)
            {
                PlaceArg(&sizeBeforeAlignment, layout);
            }
        }
    }
    m_maxCallArgs = max(m_maxCallArgs, next - m_callArgs);

    JoinLastInstrs();
    int32_t callStart = (int32_t)m_code.size();
    if (target >= 0)
    {
        if (call->callSig == nullptr)
        {
            Bailout("indirect call without signature");
        }
        if (call->NeedsNullCheck())
        {
            Emit(INTOP_J_NULLCHECK, m_callArgs);
        }
        void*   cookie = m_compiler->info.compCompHnd->GetCookieForInterpreterCalliSig(call->callSig);
        int32_t flags  = 0;
        if (call->IsUnmanaged())
        {
            // CalliFlags in interpretershared.h: PInvoke, SuppressGCTransition
            flags = (1 << 2) | (call->IsSuppressGCTransition() ? (1 << 1) : 0);
        }
        Emit(INTOP_CALLI, dst, m_callArgs, target, DataItem(cookie), flags);
    }
    else if (call->IsDelegateInvoke())
    {
        Emit(INTOP_CALLDELEGATE, dst, m_callArgs, DataItem(call->gtCallMethHnd), sizeBeforeAlignment);
    }
    else if (call->IsVirtualVtable())
    {
        int32_t method = DataItem(call->gtCallMethHnd);
        int32_t cache  = NewDataItem(nullptr);
        NewDataItem(nullptr);
        Emit(INTOP_CALLVIRT, dst, m_callArgs, method, cache);
    }
    else if (call->IsVirtual())
    {
        Bailout("stub call");
    }
    else if (call->IsPInvoke() && !IsMarshaledPInvoke(call->gtCallMethHnd))
    {
        // As in the interpreter's compiler, because the call stub of the method remembers the native target
        CORINFO_CONST_LOOKUP lookup;
        m_compiler->info.compCompHnd->getAddressOfPInvokeTarget(call->gtCallMethHnd, &lookup);
        if (lookup.accessType == IAT_PPVALUE)
        {
            Bailout("indirect pinvoke target");
        }
        // PInvokeCallFlags in interpretershared.h: Indirect, SuppressGCTransition
        int32_t flags =
            ((lookup.accessType == IAT_PVALUE) ? (1 << 0) : 0) | (call->IsSuppressGCTransition() ? (1 << 1) : 0);
        Emit(INTOP_CALL_PINVOKE, dst, m_callArgs, DataItem(call->gtCallMethHnd), DataItem(lookup.addr), flags);
    }
    else
    {
        Emit(call->NeedsNullCheck() ? INTOP_CALL_NULLCHECK : INTOP_CALL, dst, m_callArgs,
             DataItem(call->gtCallMethHnd));
    }

    // The callee may have to be compiled first, so the arguments are live during the call.
    if (m_final)
    {
        int32_t next = m_callArgs;
        for (CallArg& arg : call->gtArgs.Args())
        {
            if (arg.GetWellKnownArg() == WellKnownArg::RetBuffer)
            {
                continue;
            }
            ArgRange range;
            // The IP of the frame is still callStart while the runtime looks up the target of a virtual call. It can
            // also be the return address of the previous call. The slots then have other values, which conservative
            // reporting allows.
            range.start = callStart;
            range.end   = (int32_t)m_code.size();
            if (varTypeIsStruct(arg.GetSignatureType()))
            {
                ClassLayout* layout = arg.GetSignatureLayout();
                int32_t      offset = PlaceArg(&next, layout);
                for (unsigned i = 0; layout->HasGCPtr() && (i < layout->GetSlotCount()); i++)
                {
                    if (layout->IsGCPtr(i))
                    {
                        range.offset = offset + (int32_t)i * 8;
                        m_argRanges.push_back(range);
                    }
                }
            }
            else
            {
                int32_t offset = PlaceArg(&next, nullptr);
                if (varTypeIsGC(arg.GetSignatureType()) || varTypeIsGC(arg.GetNode()))
                {
                    range.offset = offset;
                    m_argRanges.push_back(range);
                }
            }
        }
    }

    if (retTemp >= 0)
    {
        // The buffer is somewhere else, copy the result there.
        unsigned size = retBufLayout->GetSize();
        if (retAddr.isLocal)
        {
            EmitStructMove(retAddr.localOffset, retTemp, size);
            return;
        }
        int32_t addr = Use(retBuf->GetNode());
        if (retBufLayout->HasGCPtr())
        {
            Emit(INTOP_STIND_VT, addr, retTemp, 0, DataItem(retBufLayout->GetClassHandle()));
        }
        else
        {
            Emit(INTOP_STIND_VT_NOREF, addr, retTemp, 0, (int32_t)size);
        }
    }
}

void InterpCodeGen::EmitReturnStruct(int32_t src, unsigned size)
{
    Emit(m_compiler->compLocallocUsed ? INTOP_RET_VT_LOCALLOC : INTOP_RET_VT, src, (int32_t)size);
}

void InterpCodeGen::EmitReturn(GenTree* node)
{
    Compiler* comp = m_compiler;
    if (m_retLayout != nullptr)
    {
        EmitReturnStruct(m_retHome, m_retLayout->GetSize());
        return;
    }
    GenTree* value = node->AsOp()->GetReturnValue();
    if (node->TypeIs(TYP_VOID) || (value == nullptr))
    {
        Op(comp->compLocallocUsed ? INTOP_RET_VOID_LOCALLOC : INTOP_RET_VOID);
        return;
    }
    if (varTypeIsStruct(value) || value->OperIs(GT_FIELD_LIST))
    {
        ClassLayout* layout = comp->typGetObjLayout(comp->info.compMethodInfo->args.retTypeClass);
        int32_t      src;
        if (value->OperIs(GT_FIELD_LIST))
        {
            // A field list has no layout of its own
            int32_t temp = AllocStructTemp(layout);
            src          = m_structTemps[temp].offset;
            m_toRelease.push_back(EncodeRelease(TK_Count, temp));
            EmitStructTo(src, value, layout);
        }
        else
        {
            src = Use(value);
        }
        EmitReturnStruct(src, layout->GetSize());
        return;
    }
    if (value->IsIntegralConst(0) && (comp->info.compMethodInfo->args.retTypeClass != NO_CLASS_HANDLE) &&
        (comp->info.compMethodInfo->args.retType == CORINFO_TYPE_VALUECLASS))
    {
        // A zeroed struct is an int constant here, whatever the size of the struct
        ClassLayout* layout = comp->typGetObjLayout(comp->info.compMethodInfo->args.retTypeClass);
        int32_t      temp   = AllocStructTemp(layout);
        int32_t      src    = m_structTemps[temp].offset;
        m_toRelease.push_back(EncodeRelease(TK_Count, temp));
        for (unsigned offset = 0; offset < layout->GetSize(); offset += 8)
        {
            Emit(INTOP_LDC_I8_0, src + (int32_t)offset);
        }
        EmitReturnStruct(src, layout->GetSize());
        return;
    }
    int32_t src = Use(value);
    switch (comp->info.compRetType)
    {
        case TYP_BYTE:
            Emit(INTOP_RET_I1, src);
            break;
        case TYP_UBYTE:
            Emit(INTOP_RET_U1, src);
            break;
        case TYP_SHORT:
            Emit(INTOP_RET_I2, src);
            break;
        case TYP_USHORT:
            Emit(INTOP_RET_U2, src);
            break;
        case TYP_STRUCT:
            EmitReturnStruct(src, comp->info.compCompHnd->getClassSize(comp->info.compMethodInfo->args.retTypeClass));
            break;
        default:
            if (comp->compLocallocUsed)
            {
                Emit(INTOP_RET_LOCALLOC, src);
            }
            else
            {
                Emit((genTypeSize(comp->info.compRetType) == 4) ? INTOP_J_RET_4 : INTOP_RET, src);
            }
            break;
    }
}

//------------------------------------------------------------------------
// EmitValue: Emit a node that produces a scalar value into the frame offset dst.
//
void InterpCodeGen::EmitValue(GenTree* node, int32_t dst)
{
    switch (node->OperGet())
    {
        case GT_LCL_VAR:
        {
            LclVarDsc* varDsc = m_compiler->lvaGetDesc(node->AsLclVar());
            var_types  type   = node->TypeGet();
            if (varTypeIsSmall(type) && !IsSmallInPlace(varDsc) && !varDsc->lvNormalizeOnLoad())
            {
                type = TYP_INT;
            }
            if (m_inFilter)
            {
                EmitParentLoad(type, dst, node->AsLclVar(), genTypeSize(type));
                break;
            }
            Emit(LocalLoadOp(type), dst, LocalOffset(node->AsLclVar()));
            break;
        }

        case GT_LCL_FLD:
            if (m_inFilter)
            {
                EmitParentLoad(node->TypeGet(), dst, node->AsLclFld(), genTypeSize(node));
                break;
            }
            Emit(LocalLoadOp(node->TypeGet()), dst, LocalOffset(node->AsLclFld()));
            break;

        case GT_CATCH_ARG:
            Emit(INTOP_LOAD_EXCEPTION, dst);
            break;

        case GT_LCLHEAP:
        {
            GenTree* size = node->gtGetOp1();
            int32_t  src  = Use(size);
#ifdef TARGET_64BIT
            if (genActualTypeIsInt(size))
            {
                Emit(INTOP_CONV_U8_U4, dst, src);
                src = dst;
            }
#endif
            Emit(INTOP_LOCALLOC, dst, src);
            break;
        }

        case GT_LCL_ADDR:
            if (m_inFilter)
            {
                Emit(INTOP_ADD_I8_IMM, dst, ParentFrame(), LocalOffset(node->AsLclFld()));
                break;
            }
            Emit(INTOP_LDLOCA, dst, LocalOffset(node->AsLclFld()));
            break;

        case GT_CNS_INT:
        case GT_CNS_DBL:
            EmitConstant(dst, ConstantBits(node), genTypeSize(node) == 8);
            break;

        case GT_FTN_ADDR:
        {
            CORINFO_CONST_LOOKUP lookup;
            m_compiler->info.compCompHnd->getFunctionFixedEntryPoint(node->AsFptrVal()->gtFptrMethod, false, &lookup);
            if (lookup.accessType != IAT_VALUE)
            {
                Bailout("function address");
            }
            int64_t v = (int64_t)lookup.addr;
            Emit(INTOP_LDC_I8, dst, (int32_t)v, (int32_t)(v >> 32));
            break;
        }

        case GT_ADD:
            if (Info(node).loc == -2)
            {
                AddrMode am;
                MatchAddr(node, &am, false, 0);
                EmitLea(dst, am);
                break;
            }
            FALLTHROUGH;
        case GT_SUB:
        case GT_MUL:
        case GT_DIV:
        case GT_MOD:
        case GT_UDIV:
        case GT_UMOD:
        case GT_AND:
        case GT_OR:
        case GT_XOR:
        case GT_LSH:
        case GT_RSH:
        case GT_RSZ:
        case GT_ROL:
        case GT_ROR:
            EmitBinary(node, dst);
            break;

        case GT_NEG:
        {
            static const InterpOpcode ops[] = {INTOP_NEG_I4, INTOP_NEG_I8, INTOP_NEG_R4, INTOP_NEG_R8};
            Emit(ops[TypeIndex(node->TypeGet())], dst, Use(node->gtGetOp1()));
            break;
        }

        case GT_NOT:
            Emit((genTypeSize(node) == 8) ? INTOP_NOT_I8 : INTOP_NOT_I4, dst, Use(node->gtGetOp1()));
            break;

        case GT_EQ:
        case GT_NE:
        case GT_LT:
        case GT_LE:
        case GT_GT:
        case GT_GE:
            EmitCompareValue(node, dst);
            break;

        case GT_CAST:
            EmitCast(node->AsCast(), dst);
            break;

        case GT_BITCAST:
            EmitMove(node->TypeGet(), dst, Use(node->gtGetOp1()));
            break;

        case GT_INTRINSIC:
            EmitIntrinsic(node->AsIntrinsic(), dst);
            break;

        case GT_CKFINITE:
            Emit(node->TypeIs(TYP_FLOAT) ? INTOP_CKFINITE_R4 : INTOP_CKFINITE_R8, dst, Use(node->gtGetOp1()));
            break;

        case GT_INDEX_ADDR:
            EmitIndexAddr(node->AsIndexAddr(), dst);
            break;

        case GT_IND:
            if (node->AsIndir()->Addr()->OperIs(GT_INDEX_ADDR) && Info(node->AsIndir()->Addr()).contained)
            {
                GenTreeIndexAddr* addr  = node->AsIndir()->Addr()->AsIndexAddr();
                int32_t           array = Use(addr->Arr());
                int32_t           index = Use(addr->Index());
                Emit(ElementOp(node), dst, array, index);
                break;
            }
            EmitLoad(node->TypeGet(), dst, GetAddr(node->AsIndir()->Addr()), /* singleUse */ true);
            break;

        case GT_ARR_LENGTH:
        {
            AddrMode am;
            am.base   = node->AsArrLen()->ArrRef();
            am.offset = node->AsArrLen()->ArrLenOffset();
            EmitLoad(TYP_INT, dst, am, /* singleUse */ true);
            break;
        }

        case GT_MDARR_LENGTH:
        case GT_MDARR_LOWER_BOUND:
        {
            GenTreeMDArr* arr    = node->AsMDArr();
            int32_t       offset = node->OperIs(GT_MDARR_LENGTH)
                                       ? (int32_t)Compiler::eeGetMDArrayLengthOffset(arr->Rank(), arr->Dim())
                                       : (int32_t)Compiler::eeGetMDArrayLowerBoundOffset(arr->Rank(), arr->Dim());
            Emit(INTOP_LDIND_I4, dst, Use(arr->ArrRef()), offset);
            break;
        }

        case GT_XADD:
        case GT_XCHG:
        case GT_LOCKADD:
        {
            int32_t   addr = Use(node->AsIndir()->Addr());
            var_types type = node->OperIs(GT_LOCKADD) ? node->AsIndir()->Data()->TypeGet() : node->TypeGet();
            int32_t   data = UseAs(type, node->AsIndir()->Data());
            bool      is8  = genTypeSize(type) == 8;
            if (varTypeIsSmall(type))
            {
                if (!node->OperIs(GT_XCHG))
                {
                    Bailout("small atomic add");
                }
                Emit((genTypeSize(type) == 1) ? INTOP_EXCHANGE_U1 : INTOP_EXCHANGE_U2, dst, addr, data);
                Emit(LocalLoadOp(type), dst, dst);
                break;
            }
            Emit(node->OperIs(GT_XCHG) ? (is8 ? INTOP_EXCHANGE_I8 : INTOP_EXCHANGE_I4)
                                       : (is8 ? INTOP_EXCHANGEADD_I8 : INTOP_EXCHANGEADD_I4),
                 dst, addr, data);
            break;
        }

        case GT_CMPXCHG:
        {
            GenTreeCmpXchg* cmpXchg   = node->AsCmpXchg();
            int32_t         addr      = Use(cmpXchg->Addr());
            int32_t         data      = UseAs(node->TypeGet(), cmpXchg->Data());
            int32_t         comparand = UseAs(node->TypeGet(), cmpXchg->Comparand());
            unsigned        size      = genTypeSize(node);
            Emit((size == 8)   ? INTOP_COMPARE_EXCHANGE_I8
                 : (size == 4) ? INTOP_COMPARE_EXCHANGE_I4
                 : (size == 2) ? INTOP_COMPARE_EXCHANGE_U2
                               : INTOP_COMPARE_EXCHANGE_U1,
                 dst, addr, data, comparand);
            if (size < 4)
            {
                Emit(LocalLoadOp(node->TypeGet()), dst, dst);
            }
            break;
        }

        default:
            Bailout(InterpOperName(node->OperGet()));
    }
}

//------------------------------------------------------------------------
// DestFor: Pick the place for the result of a node: the local that it is stored to, or a temp.
//
int32_t InterpCodeGen::DestFor(int32_t index)
{
    NodeInfo& info = m_nodes[index];
    GenTree*  node = info.node;

    bool needsTemp = node->IsCall() && IsNativeStructCall(node->AsCall());
    if ((info.user == index + 1) && !m_nodes[info.user].contained && !needsTemp && !m_inFilter)
    {
        GenTree* user = m_nodes[info.user].node;
        // Calls always write a full slot for a primitive result, which must not reach the neighbor of a small field.
        bool writesSlot = node->IsCall() && !varTypeIsStruct(node) && (genTypeSize(genActualType(node)) < 8);
        if (user->OperIs(GT_STORE_LCL_VAR))
        {
            LclVarDsc* varDsc = m_compiler->lvaGetDesc(user->AsLclVar());
            bool       same   = varTypeIsStruct(varDsc)
                                    ? varTypeIsStruct(node)
                                    : (!varTypeIsStruct(node) && !IsSmallInPlace(varDsc) &&
                               (genTypeSize(genActualType(varDsc)) == genTypeSize(genActualType(node))) &&
                               !(writesSlot && IsInParent(varDsc)));
            if (same)
            {
                m_nodes[info.user].done = true;
                return LocalOffset(user->AsLclVar());
            }
        }
        else if (user->OperIs(GT_STORE_LCL_FLD) && !writesSlot && !varTypeIsStruct(user) && !varTypeIsStruct(node) &&
                 !varTypeIsSmall(user) && (genTypeSize(user) == genTypeSize(genActualType(node))))
        {
            m_nodes[info.user].done = true;
            return LocalOffset(user->AsLclFld());
        }
    }

    if ((info.user >= 0) && !needsTemp)
    {
        int32_t slot = ArgumentSlot(index);
        if (slot >= 0)
        {
            info.loc = slot;
            return slot;
        }
    }

    if (varTypeIsStruct(node))
    {
        int32_t temp  = AllocStructTemp(node->GetLayout(m_compiler));
        info.tempKind = (int8_t)(TK_Count + temp);
        if (temp > 100)
        {
            Bailout("too many struct temps");
        }
        info.loc = m_structTemps[temp].offset;
        return info.loc;
    }

    TempKind kind = KindOf(node->TypeGet());
    info.loc      = AllocTemp(kind);
    info.tempKind = (int8_t)kind;
    if (info.user < 0)
    {
        // Unused value
        m_toRelease.push_back(EncodeRelease(kind, info.loc));
        info.tempKind = -1;
    }
    return info.loc;
}

void InterpCodeGen::EmitNode(int32_t index)
{
    NodeInfo& info = m_nodes[index];
    GenTree*  node = info.node;

    if (IsVolatileAccess(node) && node->OperIsStore())
    {
        Op(INTOP_MEMBAR);
    }
    if (m_inFilter && node->OperIsLocalStore())
    {
        EmitParentStore(node->AsLclVarCommon());
        ReleaseConsumed();
        return;
    }
    switch (node->OperGet())
    {
        case GT_IL_OFFSET:
            AddILMapping(IPmappingDscKind::Normal, node->AsILOffset()->gtStmtDI.GetRoot());
            break;

        case GT_NO_OP:
            // Keeps the target of a catch in its own EH region
            Op(INTOP_NOP);
            break;
        case GT_NOP:
        case GT_START_NONGC:
            break;

        case GT_RETFILT:
            if (!node->TypeIs(TYP_VOID))
            {
                Emit(INTOP_LEAVE_FILTER, Use(node->gtGetOp1()));
            }
            break; // for the end of a finally, see EmitBlock

        case GT_KEEPALIVE:
            Use(node->gtGetOp1());
            break;

        case GT_MEMORYBARRIER:
            Op(INTOP_MEMBAR);
            break;

        case GT_STORE_LCL_VAR:
        {
            GenTreeLclVar* store  = node->AsLclVar();
            LclVarDsc*     varDsc = m_compiler->lvaGetDesc(store);
            int32_t        dst    = LocalOffset(store);
            if (varTypeIsStruct(store))
            {
                EmitStructTo(dst, store->Data(), store->GetLayout(m_compiler));
            }
            else if (store->Data()->OperIs(GT_CNS_INT, GT_CNS_DBL) && !IsSmallInPlace(varDsc) &&
                     !IsWidened(genActualType(store), store->Data()))
            {
                EmitValue(store->Data(), dst);
            }
            else
            {
                EmitLocalStore(IsSmallInPlace(varDsc) ? varDsc->TypeGet() : genActualType(store), dst,
                               UseAs(genActualType(store), store->Data()));
            }
            break;
        }

        case GT_STORE_LCL_FLD:
        {
            GenTreeLclFld* store = node->AsLclFld();
            int32_t        dst   = LocalOffset(store);
            if (varTypeIsStruct(store))
            {
                EmitStructTo(dst, store->Data(), store->GetLayout());
            }
            else if (store->Data()->OperIs(GT_CNS_INT, GT_CNS_DBL) &&
                     (genTypeSize(store) == genTypeSize(genActualType(store->Data()))))
            {
                EmitValue(store->Data(), dst);
            }
            else
            {
                EmitLocalStore(store->TypeGet(), dst, UseAs(store->TypeGet(), store->Data()));
            }
            break;
        }

        case GT_STORE_LCL_VARS:
        {
            // Stores the fields of a struct to separate locals
            GenTreeStoreLclVars* store = node->AsStoreLclVars();
            if (!store->Data()->IsCall())
            {
                Bailout("store of several fields"); // the locals could overlap the source
            }
            int32_t src = Use(store->Data());
            for (unsigned i = 0; i < store->gtCount; i++)
            {
                GenTreeStoreLclVars::Destination& dest   = store->GetDestination(i);
                LclVarDsc*                        varDsc = m_compiler->lvaGetDesc(dest.LclNum);
                int32_t                           dst    = m_lclOffset[dest.LclNum];
                if (dst < 0)
                {
                    continue; // not used
                }
                if (IsSmallInPlace(varDsc))
                {
                    if (m_inFilter)
                    {
                        EmitParentStore(varDsc->TypeGet(), dst, src + (int32_t)dest.Offset);
                    }
                    else
                    {
                        EmitLocalStore(varDsc->TypeGet(), dst, src + (int32_t)dest.Offset);
                    }
                }
                else if (m_inFilter)
                {
                    int32_t temp = AllocTemp(TK_Other);
                    m_toRelease.push_back(EncodeRelease(TK_Other, temp));
                    Emit(LocalLoadOp(varDsc->TypeGet()), temp, src + (int32_t)dest.Offset);
                    EmitParentStore(genActualType(varDsc), dst, temp);
                }
                else
                {
                    Emit(LocalLoadOp(varDsc->TypeGet()), dst, src + (int32_t)dest.Offset);
                }
            }
            break;
        }

        case GT_STOREIND:
        {
            GenTreeStoreInd* store = node->AsStoreInd();
            int32_t          src   = UseAs(store->TypeGet(), store->Data());
            if (store->Addr()->OperIs(GT_INDEX_ADDR) && Info(store->Addr()).contained)
            {
                GenTreeIndexAddr* addr  = store->Addr()->AsIndexAddr();
                int32_t           array = Use(addr->Arr());
                int32_t           index = Use(addr->Index());
                Emit(ElementOp(store), array, index, src);
                break;
            }
            bool barrier = store->TypeIs(TYP_REF) &&
                           (m_compiler->codeGen->gcInfo.gcIsWriteBarrierCandidate(store) != GCInfo::WBF_NoBarrier);
            EmitStore(store->TypeGet(), GetAddr(store->Addr()), src, barrier);
            break;
        }

        case GT_STORE_BLK:
            EmitBlockStore(node->AsBlk());
            break;

        case GT_NULLCHECK:
        {
            AddrMode am = GetAddr(node->AsIndir()->Addr());
            if (!am.isLocal)
            {
                if (am.isAbs || (am.index != nullptr))
                {
                    Bailout("null check");
                }
                Emit(INTOP_J_NULLCHECK, Use(am.base));
            }
            break;
        }

        case GT_BOUNDS_CHECK:
        {
            GenTreeBoundsChk* check = node->AsBoundsChk();
            if (check->gtThrowKind != SCK_RNGCHK_FAIL)
            {
                Bailout("range check kind");
            }
            GenTree* length = check->GetArrayLength();
            int32_t  idx    = Use(check->GetIndex());
            if (genTypeSize(genActualType(check->GetIndex())) == 8)
            {
                EmitBoundsCheck64(idx, Use(length), genTypeSize(genActualType(length)) == 8);
            }
            else if (length->OperIs(GT_ARR_LENGTH) && Info(length).contained)
            {
                Emit(INTOP_J_BOUNDS_ARR, idx, Use(length->AsArrLen()->ArrRef()));
            }
            else
            {
                Emit(INTOP_J_BOUNDS, idx, Use(length));
            }
            break;
        }

        case GT_JTRUE:
            EmitJTrue(node);
            break;

        case GT_SWITCH:
            EmitSwitch(node);
            break;

        case GT_RETURN:
            EmitReturn(node);
            break;

        case GT_CALL:
            EmitCall(node->AsCall(), DestFor(index));
            break;

        case GT_LCL_VAR:
        case GT_LCL_FLD:
        case GT_LCL_ADDR:
        case GT_CNS_INT:
        case GT_CNS_DBL:
            if (info.user < 0)
            {
                break;
            }
            FALLTHROUGH;

        default:
            if (varTypeIsStruct(node))
            {
                ClassLayout* layout = node->GetLayout(m_compiler);
                int32_t      dst    = DestFor(index);
                if (node->OperIsIndir())
                {
                    info.contained = true;
                    EmitStructTo(dst, node, layout);
                    info.contained = false;
                }
                else if (node->OperIs(GT_LCL_VAR, GT_LCL_FLD))
                {
                    if (m_inFilter)
                    {
                        EmitParentLoad(TYP_STRUCT, dst, node->AsLclVarCommon(), layout->GetSize());
                        break;
                    }
                    EmitStructMove(dst, LocalOffset(node->AsLclVarCommon()), layout->GetSize());
                }
                else
                {
                    Bailout("struct value");
                }
            }
            else
            {
                EmitValue(node, DestFor(index));
            }
            break;
    }
    if (IsVolatileAccess(node) && !node->OperIsStore())
    {
        Op(INTOP_MEMBAR);
    }
    ReleaseConsumed();
}

void InterpCodeGen::EmitBlock(BasicBlock* block)
{
    JoinLastInstrs();
    m_block                     = block;
    m_lastInstr                 = -1;
    m_prevInstr                 = -1;
    m_blockOffset[block->bbNum] = (int32_t)m_code.size();
    m_inFilter                  = m_compiler->bbInFilterBBRange(block);
    m_inLoop = !m_inFilter && (block->getBBWeight(m_compiler) >= 2 * m_compiler->fgFirstBB->getBBWeight(m_compiler));

    m_blockHasLabelMapping = false;
    if (block->HasFlag(BBF_INTERNAL) && !block->IsFirst())
    {
        AddILMapping(IPmappingDscKind::NoMapping, DebugInfo());
    }

    AnalyzeBlock(block);
    if (m_inFilter)
    {
        EmitFilterEntry(block);
    }
    for (int32_t i = 0; i < (int32_t)m_nodes.size(); i++)
    {
        if (!m_nodes[i].contained && !m_nodes[i].done)
        {
            EmitNode(i);
        }
    }

    switch (block->GetKind())
    {
        case BBJ_ALWAYS:
            EmitJump(block->GetTarget());
            break;
        case BBJ_COND:
        case BBJ_RETURN:
        case BBJ_SWITCH:
        case BBJ_EHFILTERRET:
            break;
        case BBJ_THROW:
            if (block->IsLast() || !BasicBlock::sameEHRegion(block, block->Next()) ||
                (m_inFilter && !m_compiler->bbInFilterBBRange(block->Next())))
            {
                // Not reached. If the block ends with a call that does not return, the return address of the call has
                // to be in the same EH region. It tells the runtime which handler the frame is running.
                Op(INTOP_THROW_PNSE);
            }
            break;
        case BBJ_CALLFINALLY:
            Op(INTOP_CALL_FINALLY);
            EmitTarget(m_lastInstr, block->GetTarget());
            if (!block->isBBCallFinallyPair())
            {
                Op(INTOP_THROW_PNSE); // not reached, the finally does not return
            }
            break;
        case BBJ_CALLFINALLYRET:
            EmitJump(block->GetFinallyContinuation());
            break;
        case BBJ_EHFINALLYRET:
        case BBJ_EHFAULTRET:
            Op(INTOP_RET_VOID);
            break;
        case BBJ_EHCATCHRET:
            Op(INTOP_LEAVE_CATCH);
            EmitTarget(m_lastInstr, block->GetTarget());
            break;
        default:
            Bailout("block kind");
    }

    if ((int32_t)m_code.size() == m_blockOffset[block->bbNum])
    {
        // A block that a catch returns to needs an instruction, see CodeGen::genIsCatchRetTargetWithoutCode. If an
        // abort of the thread is pending, it is raised again at that address, which has to be in the EH regions of the
        // block.
        for (BasicBlock* const predBlock : block->PredBlocks())
        {
            if (predBlock->KindIs(BBJ_EHCATCHRET))
            {
                Op(INTOP_NOP);
                break;
            }
        }
    }
}

//------------------------------------------------------------------------
// FindUsedLocals: Find the locals that are accessed anywhere. The others do not need a home.
//
void InterpCodeGen::FindUsedLocals()
{
    Compiler* comp = m_compiler;
    m_lclUsed      = new (comp, CMK_Codegen) bool[comp->lvaCount + 1];
    memset(m_lclUsed, 0, comp->lvaCount * sizeof(bool));
    for (BasicBlock* const block : comp->Blocks())
    {
        for (GenTree* const node : LIR::AsRange(block))
        {
            if (node->OperIsAnyLocal())
            {
                unsigned   lclNum = node->AsLclVarCommon()->GetLclNum();
                LclVarDsc* varDsc = comp->lvaGetDesc(lclNum);
                m_lclUsed[lclNum] = true;
                if (varDsc->lvIsStructField)
                {
                    m_lclUsed[varDsc->lvParentLcl] = true;
                }
            }
        }
    }
}

//------------------------------------------------------------------------
// LocalCoalescer: Makes one local out of the source and the target of a copy, so that the copy disappears.
//
// Two locals can be one if neither is written while the other one holds a value that is still needed. An exception is
// a copy from one to the other, because they hold the same value then. This runs on the LIR, right after the liveness
// has been computed, so for the rest of the code generation the method was written with fewer locals.
//
// In a second round, a local can also move into the field of a struct that it is copied from or to. The liveness of the
// JIT has no information about single fields, so this round computes its own for the fields that take part in a copy.
//
// A register allocator does all this with preferences for registers. There, a copy that stays costs next to nothing.
// Here it costs as much as any other instruction.
//
class LocalCoalescer
{
    // A copy between two locals, or between a local and a field (then src is the index of the field)
    struct Copy
    {
        unsigned dst;
        unsigned src;
        weight_t weight;
        unsigned order;
    };

    struct Field
    {
        unsigned  lclNum;
        unsigned  offset;
        unsigned  size;
        int       next;      // next field of the same local, or -1
        unsigned  owner;     // the local (tracked index) that lives in the field, or BAD_VAR_NUM
        VARSET_TP conflicts; // locals that can't live in the field
    };

    typedef uint64_t      FieldSet;
    static const unsigned MaxFields = 64;

    struct BlockFields
    {
        FieldSet use;
        FieldSet def;
        FieldSet in;
        FieldSet out;
    };

    // The nodes of a block that access locals, in m_nodes
    struct BlockNodes
    {
        BasicBlock* block;
        size_t      begin;
        size_t      end;
    };

    Compiler*             m_compiler;
    bool                  m_withFields   = false;
    bool                  m_hasFieldCopy = false;
    jitstd::vector<Copy>  m_copies;
    jitstd::vector<Field> m_fields;

    jitstd::vector<GenTree*>   m_nodes; // null if the node was removed
    jitstd::vector<BlockNodes> m_blocks;

    int*         m_firstField  = nullptr; // for each local, the first of its fields, or -1
    BlockFields* m_blockFields = nullptr;
    bool*        m_excluded; // for each local
    VARSET_TP    m_candidates;
    VARSET_TP    m_live;
    FieldSet     m_liveFields = 0;
    VARSET_TP*   m_conflicts; // locals that are live with another value where this one is written
    VARSET_TP*   m_members;   // locals that became one with this one
    unsigned*    m_merged;    // the local that this one becomes
    int*         m_home;      // the field that the local lives in, or -1

public:
    LocalCoalescer(Compiler* compiler)
        : m_compiler(compiler)
        , m_copies(compiler->getAllocator(CMK_Codegen))
        , m_fields(compiler->getAllocator(CMK_Codegen))
        , m_nodes(compiler->getAllocator(CMK_Codegen))
        , m_blocks(compiler->getAllocator(CMK_Codegen))
        , m_candidates(VarSetOps::MakeEmpty(compiler))
        , m_live(VarSetOps::MakeEmpty(compiler))
    {
    }

    void Run()
    {
        if (m_compiler->lvaTrackedCount == 0)
        {
            return;
        }
        CollectNodes();
        RunRound();
        if (m_hasFieldCopy)
        {
            m_withFields = true;
            m_copies.clear();
            VarSetOps::ClearD(m_compiler, m_candidates);
            RunRound();
        }
    }

private:
    void RunRound()
    {
        if (FindCopies())
        {
            if (m_withFields)
            {
                ComputeFieldLiveness();
            }
            FindConflicts();
            if (Merge())
            {
                Rewrite();
            }
        }
    }

    // The operand comes right before the store, so the local or field that it reads still has the same value.
    static bool IsCopy(GenTreeLclVarCommon* store)
    {
        return store->Data()->OperIs(GT_LCL_VAR, GT_LCL_FLD) && (store->Data() == store->gtPrev);
    }

    void     CollectNodes();
    bool     FindCopies();
    void     AddFieldCopy(unsigned lclNum, GenTreeLclFld* fieldNode, weight_t weight);
    bool     CanCoalesce(unsigned lclNum);
    bool     CanHaveFields(unsigned lclNum);
    void     ComputeFieldLiveness();
    FieldSet HandlerFields(BasicBlock* block);
    void     FindConflicts();
    void     VisitNode(BasicBlock* block, GenTree* node, FieldSet handlerFields);
    void     WriteLocal(unsigned varIndex, unsigned sameLocal, int sameField);
    void     EndLife(BasicBlock* block, unsigned varIndex);
    unsigned Candidate(unsigned lclNum);
    bool     Merge();
    bool     Conflict(unsigned a, unsigned b);
    void     Rewrite();

    unsigned Find(unsigned varIndex)
    {
        while (m_merged[varIndex] != varIndex)
        {
            varIndex = m_merged[varIndex];
        }
        return varIndex;
    }

    // Calls func(field index, does the access cover the whole field) for the fields that an access touches.
    template <typename TFunc>
    void ForEachField(unsigned lclNum, unsigned offset, unsigned size, TFunc func)
    {
        if (!m_withFields)
        {
            return;
        }
        for (int i = m_firstField[lclNum]; i >= 0; i = m_fields[i].next)
        {
            const Field& field = m_fields[i];
            if ((offset < field.offset + field.size) && (field.offset < offset + size))
            {
                func(i, (offset <= field.offset) && (field.offset + field.size <= offset + size));
            }
        }
    }

    // The part of a struct local that a node reads or writes. Returns false if the node isn't an access to one.
    // The result of a call that is written through a hidden buffer counts as a write by the call.
    bool StructAccess(GenTree* node, unsigned* lclNum, unsigned* offset, unsigned* size, bool* isWrite);
};

//------------------------------------------------------------------------
// CanCoalesce: Can the local become one with another local, or live in a field?
//
bool LocalCoalescer::CanCoalesce(unsigned lclNum)
{
    LclVarDsc* varDsc = m_compiler->lvaGetDesc(lclNum);
    if (!varDsc->lvTracked || varDsc->IsAddressExposed() || varDsc->lvPinned || varDsc->lvPromoted ||
        m_excluded[lclNum])
    {
        return false;
    }
    // The runtime reads "this" and the generic context from the frame.
    if ((lclNum == m_compiler->info.compRetBuffArg) || (lclNum == m_compiler->info.compThisArg) ||
        (lclNum == m_compiler->info.compTypeCtxtArg))
    {
        return false;
    }
    // Some small locals are extended when they are written, others when they are read.
    if (varDsc->lvNormalizeOnLoad())
    {
        return false;
    }
    // The fields of some promoted structs have a fixed place.
    return !varDsc->lvIsStructField ||
           (!m_compiler->lvaGetDesc(varDsc->lvParentLcl)->lvIsParam &&
            (m_compiler->lvaGetPromotionType(varDsc->lvParentLcl) == Compiler::PROMOTION_TYPE_INDEPENDENT));
}

bool LocalCoalescer::CanHaveFields(unsigned lclNum)
{
    LclVarDsc* varDsc = m_compiler->lvaGetDesc(lclNum);
    return varDsc->TypeIs(TYP_STRUCT) && !varDsc->IsAddressExposed() && !varDsc->lvPinned && !varDsc->lvPromoted &&
           !m_excluded[lclNum];
}

bool LocalCoalescer::StructAccess(GenTree* node, unsigned* lclNum, unsigned* offset, unsigned* size, bool* isWrite)
{
    if (node->IsCall())
    {
        CallArg* retBuf = node->AsCall()->gtArgs.GetRetBufferArg();
        if ((retBuf == nullptr) || !retBuf->GetNode()->OperIs(GT_LCL_ADDR))
        {
            return false;
        }
        GenTreeLclFld* addr = retBuf->GetNode()->AsLclFld();
        *lclNum             = addr->GetLclNum();
        *offset             = addr->GetLclOffs();
        *size               = m_compiler->typGetObjLayout(node->AsCall()->gtRetClsHnd)->GetSize();
        *isWrite            = true;
        return true;
    }
    if (!node->OperIs(GT_LCL_VAR, GT_LCL_FLD, GT_STORE_LCL_VAR, GT_STORE_LCL_FLD))
    {
        return false;
    }
    GenTreeLclVarCommon* local  = node->AsLclVarCommon();
    LclVarDsc*           varDsc = m_compiler->lvaGetDesc(local);
    if (!varDsc->TypeIs(TYP_STRUCT))
    {
        return false;
    }
    *lclNum = local->GetLclNum();
    *offset = local->GetLclOffs();
    *size = local->OperIs(GT_LCL_VAR, GT_STORE_LCL_VAR) ? varDsc->GetLayout()->GetSize() : local->AsLclFld()->GetSize();
    *isWrite = local->OperIsLocalStore();
    return true;
}

//------------------------------------------------------------------------
// CollectNodes: Find the nodes that access locals. That is a fraction of all nodes, and they are visited several times.
//
void LocalCoalescer::CollectNodes()
{
    for (BasicBlock* const block : m_compiler->Blocks())
    {
        BlockNodes nodes = {block, m_nodes.size(), 0};
        for (GenTree* const node : LIR::AsRange(block))
        {
            if (node->OperIsAnyLocal() || node->OperIs(GT_STORE_LCL_VARS) ||
                (node->IsCall() && node->AsCall()->gtArgs.HasRetBuffer()))
            {
                m_nodes.push_back(node);
            }
        }
        nodes.end = m_nodes.size();
        m_blocks.push_back(nodes);
    }
}

//------------------------------------------------------------------------
// FindCopies: Collect the copies and the locals that they are between.
//
// Return Value:
//    False if there is nothing to do.
//
bool LocalCoalescer::FindCopies()
{
    Compiler* comp = m_compiler;
    m_excluded     = new (comp, CMK_Codegen) bool[comp->lvaCount];
    memset(m_excluded, 0, comp->lvaCount * sizeof(bool));
    int* addressCount = new (comp, CMK_Codegen) int[comp->lvaCount];
    memset(addressCount, 0, comp->lvaCount * sizeof(int));

    struct Pair
    {
        GenTree*    store;
        BasicBlock* block;
    };
    jitstd::vector<Pair> pairs(comp->getAllocator(CMK_Codegen));

    for (const BlockNodes& nodes : m_blocks)
    {
        BasicBlock* const block    = nodes.block;
        const bool        inFilter = comp->bbInFilterBBRange(block);
        if (inFilter)
        {
            // A filter accesses the locals of the method in another way.
            VarSetOps::Assign(comp, m_live, block->bbLiveIn);
            VarSetOps::UnionD(comp, m_live, block->bbLiveOut);
            VarSetOps::Iter iter(comp, m_live);
            unsigned        varIndex = 0;
            while (iter.NextElem(&varIndex))
            {
                m_excluded[comp->lvaTrackedIndexToLclNum(varIndex)] = true;
            }
        }
        for (size_t i = nodes.begin; i < nodes.end; i++)
        {
            GenTree* const node = m_nodes[i];
            if (node == nullptr)
            {
                continue;
            }
            if (node->IsCall())
            {
                // The result goes straight to the local, see StructAccess.
                CallArg* retBuf = node->AsCall()->gtArgs.GetRetBufferArg();
                if ((retBuf != nullptr) && retBuf->GetNode()->OperIs(GT_LCL_ADDR))
                {
                    addressCount[retBuf->GetNode()->AsLclVarCommon()->GetLclNum()]--;
                }
                continue;
            }
            if (node->OperIs(GT_STORE_LCL_VARS))
            {
                GenTreeStoreLclVars* store = node->AsStoreLclVars();
                for (unsigned j = 0; j < store->gtCount; j++)
                {
                    // The store can't write to fields.
                    m_excluded[store->GetDestination(j).LclNum] |= m_withFields || inFilter;
                }
                continue;
            }
            unsigned lclNum = node->AsLclVarCommon()->GetLclNum();
            if (inFilter)
            {
                m_excluded[lclNum] = true;
                continue;
            }
            if (node->OperIs(GT_LCL_ADDR))
            {
                addressCount[lclNum]++;
                m_excluded[lclNum] |= m_withFields && !varTypeIsStruct(comp->lvaGetDesc(lclNum));
                continue;
            }
            if (!node->OperIsLocalStore())
            {
                continue;
            }
            GenTree*   data   = node->AsLclVarCommon()->Data();
            const bool isCopy = IsCopy(node->AsLclVarCommon());
            if (m_withFields)
            {
                // Calls write a full slot.
                m_excluded[lclNum] |=
                    data->IsCall() && !varTypeIsStruct(data) && (genTypeSize(genActualType(data)) < 8);
                if (isCopy && (node->OperIs(GT_STORE_LCL_VAR) ? data->OperIs(GT_LCL_FLD) : data->OperIs(GT_LCL_VAR)))
                {
                    pairs.push_back({node, block});
                }
            }
            else if (isCopy && node->OperIs(GT_STORE_LCL_VAR) && data->OperIs(GT_LCL_VAR))
            {
                pairs.push_back({node, block});
            }
            else if (isCopy)
            {
                m_hasFieldCopy = true;
            }
        }
    }

    if (pairs.empty())
    {
        return false;
    }
    for (unsigned i = 0; i < comp->lvaCount; i++)
    {
        m_excluded[i] |= (addressCount[i] != 0);
    }
    if (m_withFields)
    {
        m_firstField = new (comp, CMK_Codegen) int[comp->lvaCount];
        for (unsigned i = 0; i < comp->lvaCount; i++)
        {
            m_firstField[i] = -1;
        }
    }
    for (const Pair& pair : pairs)
    {
        GenTreeLclVarCommon* store  = pair.store->AsLclVarCommon();
        GenTreeLclVarCommon* data   = store->Data()->AsLclVarCommon();
        const weight_t       weight = pair.block->getBBWeight(comp);
        if (m_withFields)
        {
            const bool toField = store->OperIs(GT_STORE_LCL_FLD);
            AddFieldCopy((toField ? data : store)->GetLclNum(), (toField ? store : data)->AsLclFld(), weight);
            continue;
        }

        unsigned   dst     = store->GetLclNum();
        unsigned   src     = data->GetLclNum();
        LclVarDsc* dstDesc = comp->lvaGetDesc(dst);
        LclVarDsc* srcDesc = comp->lvaGetDesc(src);
        if ((dst == src) || (dstDesc->TypeGet() != srcDesc->TypeGet()) || !CanCoalesce(dst) || !CanCoalesce(src))
        {
            continue;
        }
        if (varTypeIsStruct(dstDesc) ? !ClassLayout::AreCompatible(dstDesc->GetLayout(), srcDesc->GetLayout())
                                     : (genActualType(data) != genActualType(srcDesc)))
        {
            continue;
        }
        m_copies.push_back({dst, src, weight, (unsigned)m_copies.size()});
        VarSetOps::AddElemD(comp, m_candidates, dstDesc->lvVarIndex);
        VarSetOps::AddElemD(comp, m_candidates, srcDesc->lvVarIndex);
    }
    return !m_copies.empty();
}

void LocalCoalescer::AddFieldCopy(unsigned lclNum, GenTreeLclFld* fieldNode, weight_t weight)
{
    Compiler*  comp      = m_compiler;
    LclVarDsc* varDsc    = comp->lvaGetDesc(lclNum);
    unsigned   structNum = fieldNode->GetLclNum();
    var_types  type      = varDsc->TypeGet();
    if (varTypeIsStruct(type) || varTypeIsSmall(type) || varDsc->lvIsParam || (fieldNode->TypeGet() != type) ||
        !CanCoalesce(lclNum) || !CanHaveFields(structNum) ||
        VarSetOps::IsMember(comp, comp->fgFirstBB->bbLiveIn, varDsc->lvVarIndex))
    {
        return;
    }

    // The GC must see the same kind of value in the slot.
    ClassLayout* layout = comp->lvaGetDesc(structNum)->GetLayout();
    unsigned     size   = genTypeSize(type);
    unsigned     offset = fieldNode->GetLclOffs();
    unsigned     slot   = offset / TARGET_POINTER_SIZE;
    if ((offset % size != 0) || (offset + size > layout->GetSize()) || (layout->IsGCRef(slot) != (type == TYP_REF)) ||
        (layout->IsGCByRef(slot) != (type == TYP_BYREF)))
    {
        return;
    }

    // The fields must not overlap.
    int index = m_firstField[structNum];
    while ((index >= 0) &&
           ((m_fields[index].offset + m_fields[index].size <= offset) || (offset + size <= m_fields[index].offset)))
    {
        index = m_fields[index].next;
    }
    if (index < 0)
    {
        if (m_fields.size() == MaxFields)
        {
            return;
        }
        index = (int)m_fields.size();
        m_fields.push_back({structNum, offset, size, m_firstField[structNum], BAD_VAR_NUM, VarSetOps::MakeEmpty(comp)});
        m_firstField[structNum] = index;
    }
    else if ((m_fields[index].offset != offset) || (m_fields[index].size != size))
    {
        return;
    }
    m_copies.push_back({lclNum, (unsigned)index, weight, (unsigned)m_copies.size()});
    VarSetOps::AddElemD(comp, m_candidates, varDsc->lvVarIndex);
}

//------------------------------------------------------------------------
// ComputeFieldLiveness: Find out which fields are live at the start and at the end of each block.
//
void LocalCoalescer::ComputeFieldLiveness()
{
    Compiler* comp = m_compiler;
    m_blockFields  = new (comp, CMK_Codegen) BlockFields[comp->fgBBNumMax + 1];
    for (const BlockNodes& nodes : m_blocks)
    {
        BlockFields& info = m_blockFields[nodes.block->bbNum];
        info              = {0, 0, 0, 0};
        for (size_t i = nodes.begin; i < nodes.end; i++)
        {
            unsigned lclNum;
            unsigned offset;
            unsigned size;
            bool     isWrite;
            if ((m_nodes[i] != nullptr) && StructAccess(m_nodes[i], &lclNum, &offset, &size, &isWrite))
            {
                ForEachField(lclNum, offset, size, [&](int index, bool isFull) {
                    FieldSet bit = (FieldSet)1 << index;
                    if (!isWrite)
                    {
                        info.use |= bit & ~info.def;
                    }
                    else if (isFull)
                    {
                        info.def |= bit;
                    }
                });
            }
        }
    }

    bool changed;
    do
    {
        changed = false;
        for (BasicBlock* block = comp->fgLastBB; block != nullptr; block = block->Prev())
        {
            BlockFields& info = m_blockFields[block->bbNum];
            FieldSet     out  = 0;
            block->VisitRegularSuccs(comp, [&](BasicBlock* succ) {
                out |= m_blockFields[succ->bbNum].in;
                return BasicBlockVisit::Continue;
            });
            // What a handler needs is live in the whole block.
            FieldSet handler = HandlerFields(block);
            FieldSet in      = info.use | (out & ~info.def) | handler;
            out |= handler;
            changed |= (in != info.in) || (out != info.out);
            info.in  = in;
            info.out = out;
        }
    } while (changed);
}

LocalCoalescer::FieldSet LocalCoalescer::HandlerFields(BasicBlock* block)
{
    FieldSet fields = 0;
    block->VisitEHSuccs(m_compiler, [&](BasicBlock* succ) {
        fields |= m_blockFields[succ->bbNum].in;
        return BasicBlockVisit::Continue;
    });
    return fields;
}

//------------------------------------------------------------------------
// FindConflicts: For each candidate, find the locals that hold another value that is still needed where it is written.
//
void LocalCoalescer::FindConflicts()
{
    Compiler* comp = m_compiler;
    m_conflicts    = new (comp, CMK_Codegen) VARSET_TP[comp->lvaTrackedCount];
    m_members      = new (comp, CMK_Codegen) VARSET_TP[comp->lvaTrackedCount];
    m_merged       = new (comp, CMK_Codegen) unsigned[comp->lvaTrackedCount];
    m_home         = new (comp, CMK_Codegen) int[comp->lvaTrackedCount];
    for (unsigned i = 0; i < comp->lvaTrackedCount; i++)
    {
        m_merged[i] = i;
        m_home[i]   = -1;
        if (VarSetOps::IsMember(comp, m_candidates, i))
        {
            VarSetOps::AssignNoCopy(comp, m_conflicts[i], VarSetOps::MakeEmpty(comp));
            VarSetOps::AssignNoCopy(comp, m_members[i], VarSetOps::MakeSingleton(comp, i));
        }
    }

    // All parameters, and all locals that need a zero, are written at the start of the method.
    VarSetOps::Assign(comp, m_live, comp->fgFirstBB->bbLiveIn);
    for (unsigned lclNum = 0; lclNum < comp->info.compArgsCount; lclNum++)
    {
        if (comp->lvaGetDesc(lclNum)->lvTracked)
        {
            VarSetOps::AddElemD(comp, m_live, comp->lvaGetDesc(lclNum)->lvVarIndex);
        }
    }
    VarSetOps::IntersectionD(comp, m_live, m_candidates);
    {
        VarSetOps::Iter iter(comp, m_live);
        unsigned        varIndex = 0;
        while (iter.NextElem(&varIndex))
        {
            VarSetOps::Assign(comp, m_conflicts[varIndex], m_live);
            VarSetOps::RemoveElemD(comp, m_conflicts[varIndex], varIndex);
        }
    }

    for (const BlockNodes& nodes : m_blocks)
    {
        BasicBlock* const block = nodes.block;
        VarSetOps::Assign(comp, m_live, block->bbLiveOut);
        VarSetOps::IntersectionD(comp, m_live, m_candidates);
        FieldSet handlerFields = 0;
        if (m_withFields)
        {
            m_liveFields  = m_blockFields[block->bbNum].out;
            handlerFields = HandlerFields(block);
        }
        for (size_t i = nodes.end; i > nodes.begin; i--)
        {
            if (m_nodes[i - 1] != nullptr)
            {
                VisitNode(block, m_nodes[i - 1], handlerFields);
            }
        }
    }
}

// Returns the tracked index of the local, or BAD_VAR_NUM if it takes no part in a copy.
unsigned LocalCoalescer::Candidate(unsigned lclNum)
{
    LclVarDsc* varDsc = m_compiler->lvaGetDesc(lclNum);
    return (varDsc->lvTracked && VarSetOps::IsMember(m_compiler, m_candidates, varDsc->lvVarIndex)) ? varDsc->lvVarIndex
                                                                                                    : BAD_VAR_NUM;
}

void LocalCoalescer::WriteLocal(unsigned varIndex, unsigned sameLocal, int sameField)
{
    // The local that has the same value after the write is no conflict.
    const bool isSameLive = (sameLocal != BAD_VAR_NUM) && VarSetOps::IsMember(m_compiler, m_live, sameLocal);
    if (isSameLive)
    {
        VarSetOps::RemoveElemD(m_compiler, m_live, sameLocal);
    }
    VarSetOps::UnionD(m_compiler, m_conflicts[varIndex], m_live);
    VarSetOps::RemoveElemD(m_compiler, m_conflicts[varIndex], varIndex);
    if (isSameLive)
    {
        VarSetOps::AddElemD(m_compiler, m_live, sameLocal);
    }

    FieldSet fields = m_liveFields;
    for (int i = 0; fields != 0; i++, fields >>= 1)
    {
        if (((fields & 1) != 0) && (i != sameField))
        {
            VarSetOps::AddElemD(m_compiler, m_fields[i].conflicts, varIndex);
        }
    }
}

void LocalCoalescer::EndLife(BasicBlock* block, unsigned varIndex)
{
    // A handler can need the value before a write as well as the value after it.
    if (!block->HasPotentialEHSuccs(m_compiler) || !VarSetOps::IsMember(m_compiler, block->bbLiveIn, varIndex))
    {
        VarSetOps::RemoveElemD(m_compiler, m_live, varIndex);
    }
}

//------------------------------------------------------------------------
// VisitNode: Update the sets of live locals and fields from the state after a node to the state before it.
//
void LocalCoalescer::VisitNode(BasicBlock* block, GenTree* node, FieldSet handlerFields)
{
    Compiler* comp = m_compiler;
    if (node->OperIs(GT_STORE_LCL_VARS))
    {
        // The locals are written one after the other, so they conflict with each other too.
        GenTreeStoreLclVars* store = node->AsStoreLclVars();
        for (unsigned i = 0; i < store->gtCount; i++)
        {
            unsigned varIndex = Candidate(store->GetDestination(i).LclNum);
            if (varIndex != BAD_VAR_NUM)
            {
                VarSetOps::AddElemD(comp, m_live, varIndex);
            }
        }
        for (unsigned i = 0; i < store->gtCount; i++)
        {
            unsigned varIndex = Candidate(store->GetDestination(i).LclNum);
            if (varIndex != BAD_VAR_NUM)
            {
                WriteLocal(varIndex, BAD_VAR_NUM, -1);
            }
        }
        for (unsigned i = 0; i < store->gtCount; i++)
        {
            unsigned varIndex = Candidate(store->GetDestination(i).LclNum);
            if (varIndex != BAD_VAR_NUM)
            {
                EndLife(block, varIndex);
            }
        }
        return;
    }

    // Find out whether the node is a copy.
    unsigned sameLocal = BAD_VAR_NUM;
    int      sameField = -1;
    if (node->OperIsLocalStore() && IsCopy(node->AsLclVarCommon()))
    {
        GenTree* data = node->AsLclVarCommon()->Data();
        if (data->OperIs(GT_LCL_VAR) && (genActualType(data) == genActualType(comp->lvaGetDesc(data->AsLclVar()))))
        {
            sameLocal = Candidate(data->AsLclVar()->GetLclNum());
        }
        else if (data->OperIs(GT_LCL_FLD) && node->OperIs(GT_STORE_LCL_VAR))
        {
            GenTreeLclFld* field = data->AsLclFld();
            ForEachField(field->GetLclNum(), field->GetLclOffs(), field->GetSize(), [&](int index, bool isFull) {
                sameField = (isFull && (m_fields[index].size == field->GetSize())) ? index : -1;
            });
        }
    }

    unsigned lclNum;
    unsigned offset;
    unsigned size;
    bool     isWrite;
    if (m_withFields && StructAccess(node, &lclNum, &offset, &size, &isWrite))
    {
        ForEachField(lclNum, offset, size, [&](int index, bool isFull) {
            FieldSet bit = (FieldSet)1 << index;
            if (!isWrite)
            {
                m_liveFields |= bit;
                return;
            }
            Field&     field      = m_fields[index];
            const bool isSame     = (sameLocal != BAD_VAR_NUM) && (field.offset == offset) && (field.size == size);
            const bool isConflict = isSame && VarSetOps::IsMember(comp, field.conflicts, sameLocal);
            VarSetOps::UnionD(comp, field.conflicts, m_live);
            if (isSame && !isConflict)
            {
                VarSetOps::RemoveElemD(comp, field.conflicts, sameLocal);
            }
            if (isFull && ((handlerFields & bit) == 0))
            {
                m_liveFields &= ~bit;
            }
        });
    }

    if (node->IsCall())
    {
        if (StructAccess(node, &lclNum, &offset, &size, &isWrite) && (Candidate(lclNum) != BAD_VAR_NUM))
        {
            WriteLocal(Candidate(lclNum), BAD_VAR_NUM, -1);
            if ((offset == 0) && (size >= comp->lvaLclValueSize(lclNum).GetExact()))
            {
                EndLife(block, Candidate(lclNum));
            }
        }
        return;
    }
    if (node->OperIs(GT_LCL_ADDR))
    {
        return;
    }
    unsigned varIndex = Candidate(node->AsLclVarCommon()->GetLclNum());
    if (varIndex == BAD_VAR_NUM)
    {
        return;
    }
    if (!node->OperIsLocalStore())
    {
        VarSetOps::AddElemD(comp, m_live, varIndex);
        return;
    }
    WriteLocal(varIndex, node->OperIs(GT_STORE_LCL_VAR) ? sameLocal : BAD_VAR_NUM, sameField);
    if (node->OperIs(GT_STORE_LCL_VAR) || ((node->gtFlags & GTF_VAR_USEASG) == 0))
    {
        EndLife(block, varIndex);
    }
}

bool LocalCoalescer::Conflict(unsigned a, unsigned b)
{
    return !VarSetOps::IsEmptyIntersection(m_compiler, m_conflicts[a], m_members[b]) ||
           !VarSetOps::IsEmptyIntersection(m_compiler, m_conflicts[b], m_members[a]);
}

//------------------------------------------------------------------------
// Merge: Decide which locals become one.
//
bool LocalCoalescer::Merge()
{
    Compiler* comp = m_compiler;
    // The copies that run most often come first.
    jitstd::sort(m_copies.begin(), m_copies.end(), [](const Copy& a, const Copy& b) {
        return (a.weight != b.weight) ? (a.weight > b.weight) : (a.order < b.order);
    });

    bool any = false;
    for (const Copy& copy : m_copies)
    {
        unsigned a = Find(comp->lvaGetDesc(copy.dst)->lvVarIndex);
        unsigned b;
        if (m_withFields)
        {
            Field& field = m_fields[copy.src];
            if ((m_home[a] >= 0) || !VarSetOps::IsEmptyIntersection(comp, field.conflicts, m_members[a]))
            {
                continue;
            }
            if (field.owner == BAD_VAR_NUM)
            {
                JITDUMP("V%02u moves to V%02u+%u\n", comp->lvaTrackedIndexToLclNum(a), field.lclNum, field.offset);
                field.owner = a;
                m_home[a]   = (int)copy.src;
                any         = true;
                continue;
            }
            b = field.owner;
        }
        else
        {
            b = Find(comp->lvaGetDesc(copy.src)->lvVarIndex);
        }
        if ((a == b) || Conflict(a, b))
        {
            continue;
        }
        if (comp->lvaGetDesc(comp->lvaTrackedIndexToLclNum(a))->lvIsParam)
        {
            // A parameter has to stay in its place.
            std::swap(a, b);
        }
        JITDUMP("V%02u becomes V%02u\n", comp->lvaTrackedIndexToLclNum(a), comp->lvaTrackedIndexToLclNum(b));
        m_merged[a] = b;
        VarSetOps::UnionD(comp, m_conflicts[b], m_conflicts[a]);
        VarSetOps::UnionD(comp, m_members[b], m_members[a]);
        any = true;
    }
    return any;
}

//------------------------------------------------------------------------
// Rewrite: Use the new locals everywhere, and remove the copies that have nothing to do.
//
void LocalCoalescer::Rewrite()
{
    Compiler* comp = m_compiler;
    for (unsigned i = 0; i < comp->lvaTrackedCount; i++)
    {
        if ((m_merged[i] == i) && (m_home[i] < 0))
        {
            VarSetOps::RemoveElemD(comp, m_candidates, i);
        }
    }

    for (const BlockNodes& nodes : m_blocks)
    {
        BasicBlock* const block = nodes.block;
        for (size_t i = nodes.begin; i < nodes.end; i++)
        {
            GenTree* const node = m_nodes[i];
            if ((node == nullptr) || node->IsCall())
            {
                continue;
            }
            if (node->OperIs(GT_STORE_LCL_VARS))
            {
                GenTreeStoreLclVars* store = node->AsStoreLclVars();
                for (unsigned j = 0; j < store->gtCount; j++)
                {
                    unsigned varIndex = Candidate(store->GetDestination(j).LclNum);
                    if (varIndex != BAD_VAR_NUM)
                    {
                        store->GetDestination(j).LclNum = comp->lvaTrackedIndexToLclNum(Find(varIndex));
                    }
                }
                continue;
            }
            GenTreeLclVarCommon* local    = node->AsLclVarCommon();
            unsigned             varIndex = Candidate(local->GetLclNum());
            if (varIndex != BAD_VAR_NUM)
            {
                varIndex = Find(varIndex);
                local->gtFlags &= ~GTF_VAR_DEATH;
                if (m_home[varIndex] >= 0)
                {
                    const Field&   field  = m_fields[m_home[varIndex]];
                    const unsigned offset = field.offset + local->GetLclOffs();
                    assert(!local->OperIs(GT_LCL_ADDR));
                    if (local->OperIs(GT_LCL_VAR, GT_STORE_LCL_VAR))
                    {
                        local->SetOper(local->OperIs(GT_LCL_VAR) ? GT_LCL_FLD : GT_STORE_LCL_FLD);
                        local->AsLclFld()->SetLayout(nullptr);
                    }
                    local->AsLclFld()->SetLclOffs(offset);
                    local->SetLclNum(field.lclNum);
                    if (local->OperIsLocalStore() &&
                        (field.size < comp->lvaGetDesc(field.lclNum)->GetLayout()->GetSize()))
                    {
                        local->gtFlags |= GTF_VAR_USEASG;
                    }
                }
                else
                {
                    local->SetLclNum(comp->lvaTrackedIndexToLclNum(varIndex));
                }
            }

            if (local->OperIsLocalStore() && IsCopy(local))
            {
                GenTreeLclVarCommon* data = local->Data()->AsLclVarCommon();
                if ((data->GetLclNum() == local->GetLclNum()) && (data->GetLclOffs() == local->GetLclOffs()) &&
                    (data->TypeGet() == local->TypeGet()) &&
                    (data->OperIs(GT_LCL_VAR) == local->OperIs(GT_STORE_LCL_VAR)))
                {
                    LIR::AsRange(block).Remove(data);
                    LIR::AsRange(block).Remove(node);
                    m_nodes[i - 1] = nullptr;
                    m_nodes[i]     = nullptr;
                }
            }
        }

        for (VARSET_TP* set : {&block->bbLiveIn, &block->bbLiveOut})
        {
            VarSetOps::Assign(comp, m_live, *set);
            VarSetOps::IntersectionD(comp, m_live, m_candidates);
            VarSetOps::DiffD(comp, *set, m_live);
            VarSetOps::Iter iter(comp, m_live);
            unsigned        varIndex = 0;
            while (iter.NextElem(&varIndex))
            {
                unsigned newIndex = Find(varIndex);
                if (m_home[newIndex] < 0)
                {
                    VarSetOps::AddElemD(comp, *set, newIndex);
                    continue;
                }
                LclVarDsc* parentDesc = comp->lvaGetDesc(m_fields[m_home[newIndex]].lclNum);
                if (parentDesc->lvTracked)
                {
                    VarSetOps::AddElemD(comp, *set, parentDesc->lvVarIndex);
                }
            }
        }
    }
}

//------------------------------------------------------------------------
// RecordAccess: Extend the live ranges of the locals that a node accesses.
//
// Arguments:
//    info  - the node
//    index - its index in the block
//
// Notes:
//    An access counts up to the end of its tree. An operand can be read later than its node, because the instruction
//    that reads it was combined with the one of the user, and the code of a node can consist of several instructions.
//    So a local that is stored to never shares slots with the operands of the store.
//
void InterpCodeGen::RecordAccess(const NodeInfo& info, int32_t index)
{
    // The position of the block itself comes before the ones of its nodes. A store can start one node earlier, because
    // its operand is written straight to the local.
    const int32_t base = m_blockPos[m_block->bbNum] + 2;

    auto access = [=, &info](unsigned lclNum, int32_t first) {
        LiveRange& range = m_lclRanges[lclNum];
        range.Extend(base + first, base + info.treeEnd);
        // The filter runs in the middle of other code of the method.
        range.exclusive |= m_inFilter;
    };
    if (info.node->OperIs(GT_STORE_LCL_VARS))
    {
        GenTreeStoreLclVars* store = info.node->AsStoreLclVars();
        for (unsigned i = 0; i < store->gtCount; i++)
        {
            access(store->GetDestination(i).LclNum, index - 1);
        }
    }
    else
    {
        access(info.node->AsLclVarCommon()->GetLclNum(), info.node->OperIsLocalStore() ? index - 1 : index);
    }
}

//------------------------------------------------------------------------
// ComputeLiveRanges: Extend the live ranges of the locals by the blocks where they are live on entry or on exit.
//
// Notes:
//    A local is not live outside of its range, whatever the order of the blocks is, because the range covers all blocks
//    that the local is live in. So two locals with ranges that do not overlap never hold a value at the same time. That
//    includes exceptions: what is live into a handler is live in all blocks of the try region.
//
void InterpCodeGen::ComputeLiveRanges()
{
    Compiler* comp = m_compiler;

    // Only the first and the last block of each local matter.
    VARSET_TP seen(VarSetOps::MakeEmpty(comp));
    VARSET_TP live(VarSetOps::MakeEmpty(comp));
    for (BasicBlock* const block : comp->Blocks())
    {
        VarSetOps::Assign(comp, live, block->bbLiveIn);
        VarSetOps::UnionD(comp, live, block->bbLiveOut);
        if (comp->bbInFilterBBRange(block))
        {
            VarSetOps::Iter iter(comp, live);
            unsigned        varIndex = 0;
            while (iter.NextElem(&varIndex))
            {
                m_lclRanges[comp->lvaTrackedIndexToLclNum(varIndex)].exclusive = true;
            }
        }
        VarSetOps::DiffD(comp, live, seen);
        VarSetOps::Iter iter(comp, live);
        unsigned        varIndex = 0;
        while (iter.NextElem(&varIndex))
        {
            LiveRange& range = m_lclRanges[comp->lvaTrackedIndexToLclNum(varIndex)];
            if (VarSetOps::IsMember(comp, block->bbLiveIn, varIndex) || (range.last < 0))
            {
                range.Extend(m_blockPos[block->bbNum], m_blockPos[block->bbNum]);
            }
        }
        VarSetOps::UnionD(comp, seen, live);
    }

    VarSetOps::ClearD(comp, seen);
    int32_t end = m_position;
    for (BasicBlock* block = comp->fgLastBB; block != nullptr; block = block->Prev())
    {
        VarSetOps::Assign(comp, live, block->bbLiveIn);
        VarSetOps::UnionD(comp, live, block->bbLiveOut);
        VarSetOps::DiffD(comp, live, seen);
        VarSetOps::Iter iter(comp, live);
        unsigned        varIndex = 0;
        while (iter.NextElem(&varIndex))
        {
            LiveRange& range = m_lclRanges[comp->lvaTrackedIndexToLclNum(varIndex)];
            int32_t    pos   = VarSetOps::IsMember(comp, block->bbLiveOut, varIndex) ? end : m_blockPos[block->bbNum];
            range.Extend(pos, pos);
        }
        VarSetOps::UnionD(comp, seen, live);
        end = m_blockPos[block->bbNum];
    }

    // The liveness sets contain the tracked locals only. A struct that contains the homes of its fields is in use while
    // one of them is.
    for (unsigned lclNum = 0; lclNum < comp->lvaCount; lclNum++)
    {
        LclVarDsc* varDsc = comp->lvaGetDesc(lclNum);
        LiveRange& range  = m_lclRanges[lclNum];
        if (!varDsc->lvPromoted)
        {
            range.exclusive |= !varDsc->lvTracked;
            continue;
        }
        range.exclusive |= varDsc->IsAddressExposed() || varDsc->lvPinned;
        for (unsigned i = 0; i < varDsc->lvFieldCnt; i++)
        {
            unsigned   fieldNum = varDsc->lvFieldLclStart + i;
            LiveRange& field    = m_lclRanges[fieldNum];
            range.exclusive |= field.exclusive || !comp->lvaGetDesc(fieldNum)->lvTracked;
            if (field.last >= 0)
            {
                range.Extend(field.first, field.last);
            }
        }
        range.exclusive |= (range.last < 0);
    }
}

InterpCodeGen::SlotKind InterpCodeGen::SlotKindOf(LclVarDsc* varDsc, unsigned slot)
{
    if (varTypeIsStruct(varDsc))
    {
        ClassLayout* layout = varDsc->GetLayout();
        return !layout->HasGCPtr() || !layout->IsGCPtr(slot) ? SK_Other : layout->IsGCByRef(slot) ? SK_Byref : SK_Ref;
    }
    if (!varTypeIsGC(varDsc))
    {
        return SK_Other;
    }
    return varDsc->TypeIs(TYP_BYREF) ? (varDsc->lvPinned ? SK_PinnedByref : SK_Byref)
                                     : (varDsc->lvPinned ? SK_PinnedRef : SK_Ref);
}

//------------------------------------------------------------------------
// PlaceLocal: Find slots for a local.
//
// Arguments:
//    local   - the local
//    slots   - the slots of a part of the frame. So far, they hold locals that start before this one.
//    canGrow - add slots if there is no room
//
// Return Value:
//    The index of the first slot, or BAD_VAR_NUM if there is no room.
//
unsigned InterpCodeGen::PlaceLocal(const PlacedLocal& local, jitstd::vector<FrameSlot>& slots, bool canGrow)
{
    LclVarDsc* varDsc = m_compiler->lvaGetDesc(local.lclNum);
    // No slot is free for a local that is in use from the start
    size_t start = (local.first == 0) ? slots.size() : 0;
    for (; start < slots.size(); start++)
    {
        unsigned count = 0;
        while ((count < local.slotCount) && (start + count < slots.size()) &&
               (slots[start + count].last < local.first) && (slots[start + count].kind == SlotKindOf(varDsc, count)))
        {
            count++;
        }
        if ((count == local.slotCount) || (canGrow && (start + count == slots.size())))
        {
            break;
        }
    }
    if ((start + local.slotCount > slots.size()) && !canGrow)
    {
        return BAD_VAR_NUM;
    }
    for (unsigned i = 0; i < local.slotCount; i++)
    {
        if (start + i == slots.size())
        {
            slots.push_back({SlotKindOf(varDsc, i), local.last});
        }
        slots[start + i].last = local.last;
    }
    return (unsigned)start;
}

//------------------------------------------------------------------------
// Layout: Assign frame offsets to locals. In the second pass, locals with separate live ranges can share slots.
//
void InterpCodeGen::Layout()
{
    Compiler* comp = m_compiler;
    int32_t   next = 0;

    if (m_lclOffset == nullptr)
    {
        m_lclOffset = new (comp, CMK_Codegen) int32_t[comp->lvaCount + 1];
    }
    for (unsigned i = 0; i < comp->lvaCount; i++)
    {
        m_lclOffset[i] = -1;
    }

    for (unsigned lclNum = 0; lclNum < comp->info.compArgsCount; lclNum++)
    {
        LclVarDsc* varDsc = comp->lvaGetDesc(lclNum);
        if (lclNum == comp->info.compRetBuffArg)
        {
            continue;
        }
        m_lclOffset[lclNum] = PlaceArg(&next, varTypeIsStruct(varDsc) ? varDsc->GetLayout() : nullptr);
    }
    m_argsSize = next;

    if (comp->info.compRetBuffArg != BAD_VAR_NUM)
    {
        m_retLayout = comp->typGetObjLayout(comp->info.compMethodInfo->args.retTypeClass);
    }

    // Constants that are used in loops
    m_constBase = next;
    next += (int32_t)m_consts.size() * 8;

    jitstd::vector<PlacedLocal> locals(comp->getAllocator(CMK_Codegen));
    for (unsigned lclNum = 0; lclNum < comp->lvaCount; lclNum++)
    {
        LclVarDsc* varDsc   = comp->lvaGetDesc(lclNum);
        bool       isRetBuf = (lclNum == comp->info.compRetBuffArg);
        if (!m_lclUsed[lclNum] || (varDsc->lvIsParam && !isRetBuf))
        {
            continue;
        }
        if (varDsc->lvIsStructField)
        {
            if (IsInParent(varDsc))
            {
                continue;
            }
        }
        else if (varDsc->lvPromoted && (comp->lvaGetPromotionType(lclNum) == Compiler::PROMOTION_TYPE_INDEPENDENT))
        {
            continue;
        }

        PlacedLocal local;
        local.lclNum    = lclNum;
        local.slotCount = varTypeIsStruct(varDsc) ? roundUp(varDsc->GetLayout()->GetSize(), 8u) / 8 : 1;
        CheckFrameSize((int32_t)local.slotCount * 8);
        local.first     = 0;
        local.last      = INT32_MAX;
        local.zeroed    = !isRetBuf && varDsc->HasGCPtr();
        if (!local.zeroed && !isRetBuf)
        {
            local.zeroed = varDsc->lvTracked ? VarSetOps::IsMember(comp, comp->fgFirstBB->bbLiveIn, varDsc->lvVarIndex)
                                             : !varDsc->lvIsTemp && comp->info.compInitMem;
        }
        if (m_final && (m_lclRanges != nullptr) && !isRetBuf && !m_lclRanges[lclNum].exclusive)
        {
            local.first = m_lclRanges[lclNum].first;
            local.last  = m_lclRanges[lclNum].last;
        }
        locals.push_back(local);
    }
    if (m_final)
    {
        jitstd::sort(locals.begin(), locals.end(), [](const PlacedLocal& a, const PlacedLocal& b) {
            return (a.first != b.first) ? (a.first < b.first) : (a.lclNum < b.lclNum);
        });
    }

    // Slots that are zeroed can be used again for values that need no zero, but not the other way around.
    jitstd::vector<FrameSlot> plainSlots(comp->getAllocator(CMK_Codegen));
    m_zeroedSlots.clear();
    for (PlacedLocal& local : locals)
    {
        LclVarDsc* varDsc = comp->lvaGetDesc(local.lclNum);
        unsigned   slot   = BAD_VAR_NUM;
        if (!local.zeroed)
        {
            slot = PlaceLocal(local, m_zeroedSlots, /* canGrow */ false);
            if (slot == BAD_VAR_NUM)
            {
                m_lclOffset[local.lclNum] = (int32_t)PlaceLocal(local, plainSlots, /* canGrow */ true) * 8;
                CheckFrameSize((int32_t)plainSlots.size() * 8);
                continue;
            }
            local.zeroed = true;
        }
        else
        {
            slot = PlaceLocal(local, m_zeroedSlots, /* canGrow */ true);
            CheckFrameSize((int32_t)m_zeroedSlots.size() * 8);
        }
        m_lclOffset[local.lclNum] = (int32_t)slot * 8;
    }

    // The structs that are not locals have slots of their own.
    auto placeOthers = [&](bool gc) {
        if ((m_retLayout != nullptr) && (m_retLayout->HasGCPtr() == gc))
        {
            m_retHome = next;
            next += (int32_t)roundUp(m_retLayout->GetSize(), 8u);
            CheckFrameSize(next);
        }
        for (size_t i = 0; i < m_structTemps.size(); i++)
        {
            if (m_structTemps[i].layout->HasGCPtr() == gc)
            {
                m_structTemps[i].offset = next;
                next += (int32_t)roundUp(m_structTemps[i].layout->GetSize(), 8u);
                CheckFrameSize(next);
            }
        }
    };
    const int32_t plainStart = next;
    next += (int32_t)plainSlots.size() * 8;
    placeOthers(/* gc */ false);
    m_zeroStart = next;
    next += (int32_t)m_zeroedSlots.size() * 8;
    placeOthers(/* gc */ true);

    for (PlacedLocal& local : locals)
    {
        m_lclOffset[local.lclNum] += local.zeroed ? m_zeroStart : plainStart;
    }

    for (unsigned lclNum = 0; lclNum < comp->lvaCount; lclNum++)
    {
        LclVarDsc* varDsc = comp->lvaGetDesc(lclNum);
        if (varDsc->lvIsStructField && (m_lclOffset[lclNum] < 0) && (m_lclOffset[varDsc->lvParentLcl] >= 0))
        {
            m_lclOffset[lclNum] = m_lclOffset[varDsc->lvParentLcl] + (int32_t)varDsc->lvFldOffset;
        }
    }

#ifdef DEBUG
    if (comp->verbose && m_final)
    {
        printf("\nFrame offsets of the locals (position of the first and last use):\n");
        for (const PlacedLocal& local : locals)
        {
            printf("  V%02u [%05d..%05d) %-7s", local.lclNum, m_lclOffset[local.lclNum],
                   m_lclOffset[local.lclNum] + (int)local.slotCount * 8,
                   varTypeName(comp->lvaGetDesc(local.lclNum)->TypeGet()));
            if (local.last == INT32_MAX)
            {
                printf(" slots of its own\n");
            }
            else
            {
                printf(" %d..%d\n", local.first, local.last);
            }
        }
    }
#endif

    for (int kind = 0; kind < TK_Count; kind++)
    {
        if (kind == TK_Other)
        {
            m_zeroEnd = next;
        }
        m_tempBase[kind] = next;
        next += m_tempMax[kind] * 8;
    }
    m_localsEnd = next;
    m_callArgs  = (int32_t)roundUp((unsigned)next, INTERP_STACK_ALIGNMENT);
}

void InterpCodeGen::EmitAll()
{
    Compiler* comp = m_compiler;

    m_code.clear();
    m_lastInstr = -1;
    m_prevInstr = -1;
    m_dataItems.clear();
    m_relocs.clear();
    m_argRanges.clear();
    m_ilMappings.clear();
    for (int kind = 0; kind < TK_Count; kind++)
    {
        m_freeTemps[kind].clear();
        m_tempCur[kind] = 0;
    }
    for (size_t i = 0; i < m_structTemps.size(); i++)
    {
        m_structTemps[i].inUse = false;
    }
    m_blockOffset = new (comp, CMK_Codegen) int32_t[comp->fgBBNumMax + 1];
    for (unsigned i = 0; i <= comp->fgBBNumMax; i++)
    {
        m_blockOffset[i] = -1;
    }

    // A method without calls cannot be part of a recursion that never reaches a GC poll
    if (m_hasCall || (m_zeroStart != m_zeroEnd))
    {
        Emit(INTOP_J_ENTRY, m_zeroStart, (m_zeroEnd - m_zeroStart) / 8);
    }
    for (size_t i = 0; i < m_consts.size(); i++)
    {
        int32_t offset = m_constBase + (int32_t)i * 8;
        if (m_consts[i].is8)
        {
            Emit(INTOP_LDC_I8, offset, (int32_t)m_consts[i].value, (int32_t)(m_consts[i].value >> 32));
        }
        else
        {
            Emit(INTOP_LDC_I4, offset, (int32_t)m_consts[i].value);
        }
    }
    if ((comp->info.compRetBuffArg != BAD_VAR_NUM) && (m_lclOffset[comp->info.compRetBuffArg] >= 0))
    {
        Emit(INTOP_LDLOCA, m_lclOffset[comp->info.compRetBuffArg], m_retHome);
    }

    for (BasicBlock* const block : comp->Blocks())
    {
        EmitBlock(block);
    }
    PatchBranches();
}

void InterpCodeGen::PatchBranches()
{
    for (size_t i = 0; i < m_relocs.size(); i++)
    {
        int32_t target = m_blockOffset[m_relocs[i].target->bbNum];
        assert(target >= 0);
        m_code[m_relocs[i].patchIndex] = target - m_relocs[i].instrIndex;
    }
}

#if INTERP_USE_HANDLER_FUNCTIONS
static constexpr struct
{
    uint8_t length;
    bool    hasResult;
} s_instrInfo[] = {
#define OPDEF(name, str, len, dvars, svars, argType) {(len), (dvars) == 1},
#include "intops.def"
#undef OPDEF
};

// An opcode that does the work of two instructions
struct InterpCombination
{
    uint16_t opcode;
    uint16_t first;
    uint16_t second;
    uint8_t  link;
};

static constexpr InterpCombination s_combinations[] = {
#define INTERP_COMBINATION(length, first, link, second)                                                                \
    {INTOP_C_##first##_##link##_##second, INTOP_##first, INTOP_##second, INTERP_LINK_##link},
#include "interpcombinations.def"
#undef INTERP_COMBINATION
};
static_assert(s_combinations[0].opcode + ArrLen(s_combinations) == INTOP_LAST,
              "The combinations have to be the last opcodes");

// For each opcode, the position of the first combination in s_combinations that starts with it or with a later opcode
struct InterpCombinationIndex
{
    uint16_t first[INTOP_LAST + 1];

    constexpr InterpCombinationIndex()
        : first()
    {
        size_t combination = 0;
        for (int op = 0; op <= INTOP_LAST; op++)
        {
            while ((combination < ArrLen(s_combinations)) && (s_combinations[combination].first < op))
            {
                combination++;
            }
            first[op] = (uint16_t)combination;
        }
    }
};
static constexpr InterpCombinationIndex s_combinationIndex;

//------------------------------------------------------------------------
// CombineInstructions: Replace opcodes with ones that also do the work of the next instruction.
//
// Notes:
//    Only the first opcode of a pair changes, see interpexecinstructions.h. The second instruction stays valid, so it
//    can be in the next block: a jump to that block runs it alone.
//
//    A combination that does not store the result of an instruction needs a temp that only the next instruction reads.
//    Temps are not used across blocks.
//
void InterpCodeGen::CombineInstructions()
{
    assert(m_final);

    struct Instr
    {
        int32_t      start;
        InterpOpcode opcode; // the new one
        int32_t      gain;   // of the best pairs from here on
        bool         startsBlock;
        bool         onlyNextUsesResult;
    };
    CompAllocator         alloc = m_compiler->getAllocator(CMK_Codegen);
    jitstd::vector<Instr> instrs(alloc);
    const int32_t* const  code     = m_code.data();
    const int32_t         codeSize = (int32_t)m_code.size();
    const BasicBlock*     block    = m_compiler->fgFirstBB;
    for (int32_t start = 0; start < codeSize;)
    {
        while ((block != nullptr) && (m_blockOffset[block->bbNum] < start))
        {
            block = block->Next();
        }
        Instr instr;
        instr.start              = start;
        instr.opcode             = (InterpOpcode)code[start];
        instr.gain               = 0;
        instr.startsBlock        = (block != nullptr) && (m_blockOffset[block->bbNum] == start);
        instr.onlyNextUsesResult = false;
        instrs.push_back(instr);
        start += (instr.opcode == INTOP_SWITCH) ? 3 + code[start + 2] : s_instrInfo[instr.opcode].length;
    }

    const int32_t tempCount = (m_localsEnd - m_tempBase[0]) / 8;
    bool* const   isLive    = new (alloc) bool[tempCount + 1];
    memset(isLive, 0, tempCount * sizeof(bool));
    auto tempIndex = [=](int32_t operand) {
        return ((operand >= m_tempBase[0]) && (operand < m_localsEnd)) ? (operand - m_tempBase[0]) / 8 : -1;
    };
    auto resultTemp = [=](const Instr& instr) {
        return s_instrInfo[code[instr.start]].hasResult ? tempIndex(code[instr.start + 1]) : -1;
    };

    // The number of slots that an operand can have
    auto readSlotCount = [=](int32_t opcode) {
        switch (opcode)
        {
            case INTOP_J_STIND_I4_X2:
            case INTOP_J_STIND_12:
            case INTOP_J_STIND_16:
            case INTOP_J_MOV_12:
            case INTOP_J_MOV_16:
                return 2;
            case INTOP_J_STIND_I4_X3:
            case INTOP_J_MOV_24:
                return 3;
            case INTOP_J_STIND_I4_X4:
            case INTOP_J_MOV_32:
                return 4;
            case INTOP_MOV_VT:
            case INTOP_STIND_VT:
            case INTOP_STIND_VT_NOREF:
            case INTOP_STELEM_VT:
            case INTOP_STELEM_VT_NOREF:
            case INTOP_RET_VT:
            case INTOP_RET_VT_LOCALLOC:
                return tempCount;
            default:
                return 1;
        }
    };

    // The gain is the estimated number of machine instructions
    constexpr int32_t DispatchGain = 3;
    constexpr int32_t AccessGain   = 2;

    for (int32_t i = (int32_t)instrs.size() - 1; i >= 0; i--)
    {
        Instr&        instr  = instrs[i];
        const int32_t opcode = code[instr.start];
        const int32_t end    = (i + 1 < (int32_t)instrs.size()) ? instrs[i + 1].start : codeSize;
        const int32_t result = resultTemp(instr);

        // An immediate operand can look like the offset of a temp. That only prevents a combination.
        const int32_t firstOperand = instr.start + (s_instrInfo[opcode].hasResult ? 2 : 1);
        if ((i > 0) && !instr.startsBlock)
        {
            const int32_t previousResult = resultTemp(instrs[i - 1]);
            if ((previousResult >= 0) && (!isLive[previousResult] || (previousResult == result)))
            {
                int uses = 0;
                for (int32_t operand = firstOperand; operand < end; operand++)
                {
                    uses += (tempIndex(code[operand]) == previousResult) ? 1 : 0;
                }
                instrs[i - 1].onlyNextUsesResult = (uses == 1);
            }
        }
        if (result >= 0)
        {
            isLive[result] = false;
        }
        for (int32_t operand = firstOperand; operand < end; operand++)
        {
            const int32_t temp = tempIndex(code[operand]);
            if (temp >= 0)
            {
                const int32_t liveEnd = min(temp + readSlotCount(opcode), tempCount);
                for (int32_t live = temp; live < liveEnd; live++)
                {
                    isLive[live] = true;
                }
            }
        }

        auto gainFrom = [&](int32_t index) {
            return (index < (int32_t)instrs.size()) ? instrs[index].gain : 0;
        };
        instr.gain = gainFrom(i + 1);
        if (i + 1 == (int32_t)instrs.size())
        {
            continue;
        }

        const int32_t next = instrs[i + 1].start;
        for (unsigned n = s_combinationIndex.first[opcode]; n < s_combinationIndex.first[opcode + 1]; n++)
        {
            const InterpCombination& combination = s_combinations[n];
            if (code[next] != combination.second)
            {
                continue;
            }

            int32_t gain = DispatchGain + gainFrom(i + 2);
            if (combination.link != INTERP_LINK_N)
            {
                assert(s_instrInfo[opcode].hasResult);
                const bool keep = (combination.link & INTERP_LINK_KEEP) != 0;
                if ((code[instr.start + 1] != code[next + (combination.link & INTERP_LINK_OPERAND_MASK)]) ||
                    (!keep && !instr.onlyNextUsesResult))
                {
                    continue;
                }
                gain += keep ? AccessGain : 2 * AccessGain;
            }
            if (gain > instr.gain)
            {
                instr.gain   = gain;
                instr.opcode = (InterpOpcode)combination.opcode;
            }
        }
    }

    for (size_t i = 0; i < instrs.size(); i++)
    {
        m_hasCombinedInstructions |= (m_code[instrs[i].start] != (int32_t)instrs[i].opcode);
        m_code[instrs[i].start] = (int32_t)instrs[i].opcode;
    }
}
#endif // INTERP_USE_HANDLER_FUNCTIONS

//------------------------------------------------------------------------
// BuildOutput: Package the bytecode into the interpreter method-data format:
// header, bytecode, InterpMethod, data items.
//
void InterpCodeGen::BuildOutput(void** methodCodePtr, uint32_t* methodCodeSize)
{
    Compiler* comp = m_compiler;

    uint32_t codeSizeBytes      = (uint32_t)m_code.size() * sizeof(int32_t);
    uint32_t bytecodeOffset     = (uint32_t)sizeof(InterpMethod*);
    uint32_t interpMethodOffset = roundUp(bytecodeOffset + codeSizeBytes, (uint32_t)sizeof(void*));
    uint32_t dataItemsOffset    = interpMethodOffset + roundUp((uint32_t)sizeof(InterpMethod), (uint32_t)sizeof(void*));
    uint32_t totalSize          = dataItemsOffset + (uint32_t)(m_dataItems.size() * sizeof(void*));
    int32_t  allocaSize         = (int32_t)roundUp((unsigned)(m_callArgs + m_maxCallArgs), INTERP_STACK_ALIGNMENT);

    AllocMemChunk codeChunk = {};
    codeChunk.alignment     = sizeof(void*);
    codeChunk.size          = totalSize;
    codeChunk.flags         = CORJIT_ALLOCMEM_HOT_CODE;

    AllocMemArgs args = {};
    args.chunks       = &codeChunk;
    args.chunksCount  = 1;
    args.xcptnsCount  = comp->compHndBBtabCount;
    comp->info.compCompHnd->allocMem(&args);

    uint8_t* base = (uint8_t*)codeChunk.blockRW;
    uint8_t* exec = (uint8_t*)codeChunk.block;
    memset(base, 0, totalSize);
    memcpy(base + bytecodeOffset, m_code.data(), codeSizeBytes);
    if (!m_dataItems.empty())
    {
        memcpy(base + dataItemsOffset, m_dataItems.data(), m_dataItems.size() * sizeof(void*));
    }

    InterpMethod* const method = new (base + interpMethodOffset)
        InterpMethod(comp->info.compMethodHnd, m_argsSize, allocaSize, (void**)(exec + dataItemsOffset),
                     /* initLocals */ comp->info.compInitMem, /* unmanagedCallersOnly */ false,
                     /* publishSecretStubParam */ false, /* isOptimized */ true, (int32_t)m_code.size(),
                     /* tierCounter */ 0);
    method->hasCombinedInstructions = m_hasCombinedInstructions;
    *(InterpMethod**)base           = (InterpMethod*)(exec + interpMethodOffset);

    *methodCodePtr  = codeChunk.block;
    *methodCodeSize = totalSize;

    BuildEHInfo();
    BuildILMappings();
    BuildGCInfo(codeSizeBytes);

    JITDUMP("Generated %u bytecode slots, allocaSize=%d, argsSize=%d, totalSize=%u\n", (unsigned)m_code.size(),
            allocaSize, m_argsSize, totalSize);
}

//------------------------------------------------------------------------
// BuildEHInfo: Report the exception clauses. Lengths hold end offsets, as in the native JIT.
//
void InterpCodeGen::BuildEHInfo()
{
    Compiler* comp = m_compiler;
    if (comp->compHndBBtabCount == 0)
    {
        return;
    }
    auto offsetOf = [this](BasicBlock* block) -> uint32_t {
        int32_t slot = (block == nullptr) ? (int32_t)m_code.size() : m_blockOffset[block->bbNum];
        return (uint32_t)slot * (uint32_t)sizeof(int32_t) + (uint32_t)sizeof(void*);
    };
    comp->eeSetEHcount(comp->compHndBBtabCount);
    EHblkDsc* previous = nullptr;
    for (unsigned i = 0; i < comp->compHndBBtabCount; i++)
    {
        EHblkDsc* const   dsc = comp->ehGetDsc(comp->compVMClauseOrderToEHTabOrder[i]);
        CORINFO_EH_CLAUSE clause;
        clause.ClassToken    = dsc->ebdTyp;
        clause.TryOffset     = offsetOf(dsc->ebdTryBeg);
        clause.TryLength     = offsetOf(dsc->ebdTryLast->Next());
        clause.HandlerOffset = offsetOf(dsc->ebdHndBeg);
        clause.HandlerLength = offsetOf(dsc->ebdHndLast->Next());
        clause.Flags         = ToCORINFO_EH_CLAUSE_FLAGS(dsc->ebdHandlerType);
        if (dsc->HasFilter())
        {
            clause.FilterOffset = offsetOf(dsc->ebdFilter);
        }
        if ((previous != nullptr) && EHblkDsc::ebdIsSameTry(dsc, previous))
        {
            clause.Flags = (CORINFO_EH_CLAUSE_FLAGS)(clause.Flags | CORINFO_EH_CLAUSE_SAMETRY);
        }
        previous = dsc;
        comp->eeSetEHinfo(i, &clause);
    }
}

//------------------------------------------------------------------------
// AddILMapping: Record that the code emitted from here on belongs to an IL offset. Follows
// the rules of CodeGen::genIPmappingAdd and genIPmappingGen.
//
// Arguments:
//    kind - Normal, or NoMapping for code that does not correspond to any IL
//    di   - the location in the root method, invalid for NoMapping
//
void InterpCodeGen::AddILMapping(IPmappingDscKind kind, const DebugInfo& di)
{
    if (!m_compiler->opts.compDbgInfo || ((kind == IPmappingDscKind::Normal) && !di.IsValid()))
    {
        return;
    }

    JoinLastInstrs();
    const int32_t slot    = (int32_t)m_code.size();
    const bool    isLabel = (kind == IPmappingDscKind::NoMapping) || !m_blockHasLabelMapping;
    m_blockHasLabelMapping |= (kind == IPmappingDscKind::Normal);

    if (!m_ilMappings.empty())
    {
        ILMapping& last = m_ilMappings.back();
        if ((last.kind == kind) && (last.location == di.GetLocation()))
        {
            return;
        }
        if (last.slot == slot)
        {
            // Only one mapping per code offset. Prefer real ones, then the first of a block, then the latest.
            if ((last.kind == IPmappingDscKind::NoMapping) || ((kind == IPmappingDscKind::Normal) && !last.isLabel))
            {
                last = {slot, kind, di.GetLocation(), isLabel};
            }
            return;
        }
    }
    m_ilMappings.push_back({slot, kind, di.GetLocation(), isLabel});
}

//------------------------------------------------------------------------
// BuildILMappings: Report the IL offsets, for stack traces and profilers. Code offsets include
// the header that precedes the bytecode.
//
void InterpCodeGen::BuildILMappings()
{
    Compiler* comp = m_compiler;
    if (!comp->opts.compDbgInfo)
    {
        return;
    }

    // The optimizer can remove the IL offsets of all statements, but the debugger requires at least one mapping
    bool hasStatement = false;
    for (const ILMapping& mapping : m_ilMappings)
    {
        hasStatement |= (mapping.kind == IPmappingDscKind::Normal);
    }
    if (!hasStatement)
    {
        m_ilMappings.clear();
        m_ilMappings.push_back({m_blockOffset[comp->fgFirstBB->bbNum], IPmappingDscKind::Normal,
                                ILLocation(0, ICorDebugInfo::STACK_EMPTY), true});
    }

    comp->eeSetLIcount((unsigned)m_ilMappings.size());
    for (unsigned i = 0; i < (unsigned)m_ilMappings.size(); i++)
    {
        const ILMapping& mapping = m_ilMappings[i];
        const uint32_t   offset  = (uint32_t)mapping.slot * (uint32_t)sizeof(int32_t) + (uint32_t)sizeof(void*);
        comp->eeSetLIinfo(i, offset, mapping.kind, mapping.location);
    }
    comp->eeSetLIdone();
}

//------------------------------------------------------------------------
// BuildGCInfo: Report the GC slots. Code offsets include the header that precedes the bytecode.
//
void InterpCodeGen::BuildGCInfo(uint32_t codeSizeBytes)
{
    Compiler* comp       = m_compiler;
    uint32_t  codeLength = codeSizeBytes + (uint32_t)sizeof(void*);

    IAllocator*    allocator = new (comp, CMK_GC) CompIAllocator(comp->getAllocatorGC());
    GcInfoEncoder* encoder =
        new (comp, CMK_GC) GcInfoEncoder(comp->info.compCompHnd, comp->info.compMethodInfo, allocator, NOMEM);

    encoder->SetCodeLength(codeLength);
    encoder->SetStackBaseRegister(0);
    encoder->DefineInterruptibleRange(0, codeLength);
    encoder->SetSizeOfStackOutgoingAndScratchArea(0);

    if (comp->info.compTypeCtxtArg != BAD_VAR_NUM)
    {
        unsigned ctxt = comp->info.compMethodInfo->options & CORINFO_GENERICS_CTXT_MASK;
        if ((ctxt == CORINFO_GENERICS_CTXT_FROM_METHODDESC) || (ctxt == CORINFO_GENERICS_CTXT_FROM_METHODTABLE))
        {
            encoder->SetPrologSize(4);
            encoder->SetGenericsInstContextStackSlot(m_lclOffset[comp->info.compTypeCtxtArg],
                                                     (ctxt == CORINFO_GENERICS_CTXT_FROM_METHODDESC)
                                                         ? GENERIC_CONTEXTPARAM_MD
                                                         : GENERIC_CONTEXTPARAM_MT);
        }
    }

    auto untracked = [encoder](int32_t offset, bool byref, bool pinned) {
        int flags = GC_SLOT_UNTRACKED | (byref ? GC_SLOT_INTERIOR : 0) | (pinned ? GC_SLOT_PINNED : 0);
        encoder->GetStackSlotId(offset, (GcSlotFlags)flags, GC_FRAMEREG_REL);
    };
    auto untrackedStruct = [&](int32_t offset, ClassLayout* layout) {
        for (unsigned i = 0; layout->HasGCPtr() && (i < layout->GetSlotCount()); i++)
        {
            if (layout->IsGCPtr(i))
            {
                untracked(offset + (int32_t)i * 8, layout->IsGCByRef(i), false);
            }
        }
    };

    for (unsigned lclNum = 0; lclNum < comp->info.compArgsCount; lclNum++)
    {
        LclVarDsc* varDsc = comp->lvaGetDesc(lclNum);
        if (lclNum == comp->info.compRetBuffArg)
        {
            continue;
        }
        if (varTypeIsStruct(varDsc))
        {
            untrackedStruct(m_lclOffset[lclNum], varDsc->GetLayout());
        }
        else if (varTypeIsGC(varDsc))
        {
            untracked(m_lclOffset[lclNum], varDsc->TypeIs(TYP_BYREF), varDsc->lvPinned);
        }
    }
    for (size_t i = 0; i < m_zeroedSlots.size(); i++)
    {
        SlotKind kind = m_zeroedSlots[i].kind;
        if (kind != SK_Other)
        {
            untracked(m_zeroStart + (int32_t)i * 8, (kind == SK_Byref) || (kind == SK_PinnedByref),
                      (kind == SK_PinnedRef) || (kind == SK_PinnedByref));
        }
    }
    if (m_retLayout != nullptr)
    {
        untrackedStruct(m_retHome, m_retLayout);
    }
    for (size_t i = 0; i < m_structTemps.size(); i++)
    {
        untrackedStruct(m_structTemps[i].offset, m_structTemps[i].layout);
    }
    for (int32_t i = 0; i < m_tempMax[TK_Ref]; i++)
    {
        untracked(m_tempBase[TK_Ref] + i * 8, false, false);
    }
    for (int32_t i = 0; i < m_tempMax[TK_Byref]; i++)
    {
        untracked(m_tempBase[TK_Byref] + i * 8, true, false);
    }

    // Outgoing arguments are reported conservatively, because the callee may report them as well.
    unsigned  slotCount = (unsigned)m_maxCallArgs / 8;
    GcSlotId* slotIds   = new (comp, CMK_GC) GcSlotId[slotCount + 1];
    uint32_t* liveEnd   = new (comp, CMK_GC) uint32_t[slotCount + 1]; // zero if the slot is not live
    memset(slotIds, 0xFF, sizeof(GcSlotId) * (slotCount + 1));
    memset(liveEnd, 0, sizeof(uint32_t) * (slotCount + 1));
    for (size_t i = 0; i < m_argRanges.size(); i++)
    {
        unsigned slot = (unsigned)(m_argRanges[i].offset - m_callArgs) / 8;
        if (slotIds[slot] == (GcSlotId)-1)
        {
            slotIds[slot] = encoder->GetStackSlotId(m_argRanges[i].offset,
                                                    (GcSlotFlags)(GC_SLOT_INTERIOR | GC_SLOT_PINNED), GC_FRAMEREG_REL);
        }
    }
    encoder->FinalizeSlotIds();
    for (size_t i = 0; i < m_argRanges.size(); i++)
    {
        unsigned slot  = (unsigned)(m_argRanges[i].offset - m_callArgs) / 8;
        uint32_t start = (uint32_t)m_argRanges[i].start * 4 + (uint32_t)sizeof(void*);
        uint32_t end   = min((uint32_t)m_argRanges[i].end * 4 + (uint32_t)sizeof(void*) + 1, codeLength);
        // The ranges of one slot are in order. They meet if the result of a call is an argument of the next one.
        if (start > liveEnd[slot])
        {
            if (liveEnd[slot] != 0)
            {
                encoder->SetSlotState(liveEnd[slot], slotIds[slot], GC_SLOT_DEAD);
            }
            encoder->SetSlotState(start, slotIds[slot], GC_SLOT_LIVE);
        }
        liveEnd[slot] = end;
    }
    for (unsigned slot = 0; slot < slotCount; slot++)
    {
        if (liveEnd[slot] != 0)
        {
            encoder->SetSlotState(liveEnd[slot], slotIds[slot], GC_SLOT_DEAD);
        }
    }
    encoder->Build();

    comp->compInfoBlkAddr = encoder->Emit();
}

//------------------------------------------------------------------------
// CompileMethod: Translate the method's LIR into interpreter bytecode and publish it.
//
void InterpCodeGen::CompileMethod(void** methodCodePtr, uint32_t* methodCodeSize)
{
    Compiler* comp = m_compiler;
    JITDUMP("*************** In InterpCodeGen::CompileMethod()\n");

    // Everything that can bail out must run before BuildOutput allocates the method's memory.
    if (comp->opts.IsReversePInvoke() || comp->opts.compDbgCode || comp->compIsAsync() || comp->info.compIsVarArgs ||
        comp->compJmpOpUsed)
    {
        Bailout("method kind");
    }

    if (comp->opts.OptimizationEnabled())
    {
        comp->fgLateLiveness();
        LocalCoalescer(comp).Run();
        m_lclRanges = new (comp, CMK_Codegen) LiveRange[comp->lvaCount + 1];
        m_blockPos  = new (comp, CMK_Codegen) int32_t[comp->fgBBNumMax + 1];
    }

    FindUsedLocals();
    Layout();
    EmitAll();

    m_final = true;
    if (m_lclRanges != nullptr)
    {
        ComputeLiveRanges();
    }
    Layout();
    EmitAll();
    CheckFrameSize(m_callArgs + m_maxCallArgs);
    CheckFrameGrowth();
#if INTERP_USE_HANDLER_FUNCTIONS
    if (comp->opts.OptimizationEnabled() INDEBUG(&&(JitConfig.JitInterpCombine() != 0)))
    {
        CombineInstructions();
    }
#endif // INTERP_USE_HANDLER_FUNCTIONS

#ifdef DEBUG
    if (comp->verbose || comp->opts.disAsm)
    {
        printf("\nGenerated interpreter bytecode for %s [%u slots]:\n", comp->info.compFullName,
               (unsigned)m_code.size());
        dumpInterpCode(m_code.data(), (int32_t)m_code.size());
    }
#endif

    BuildOutput(methodCodePtr, methodCodeSize);
}

//------------------------------------------------------------------------
// The native code generator does not run for the interpreter target (see
// Compiler::compCompile). The definitions below satisfy the target hooks that
// the shared codegen code references.
//

void CodeGen::genMarkLabelsForCodegen()
{
    unreached();
}

void CodeGen::genBeginFnProlog()
{
    unreached();
}

void CodeGen::genHomeRegisterParams(regNumber initReg, bool* initRegStillZeroed)
{
    unreached();
}

void CodeGen::genEnregisterOSRArgsAndLocals(regNumber initReg, bool* pInitRegZeroed)
{
    unreached();
}

void CodeGen::genPushCalleeSavedRegisters(regNumber initReg, bool* pInitRegZeroed)
{
    unreached();
}

void CodeGen::genOSRHandleTier0CalleeSavedRegistersAndFrame()
{
    unreached();
}

void CodeGen::genAllocLclFrame(unsigned frameSize, regNumber initReg, bool* pInitRegZeroed, regMaskTP maskArgRegsLiveIn)
{
    unreached();
}

void CodeGen::genZeroInitFrame(int untrLclHi, int untrLclLo, regNumber initReg, bool* pInitRegZeroed)
{
    unreached();
}

void CodeGen::genReportGenericContextArg(regNumber initReg, bool* pInitRegZeroed)
{
    unreached();
}

void CodeGen::genCaptureFuncletPrologEpilogInfo()
{
    unreached();
}

void CodeGen::genFnEpilog(BasicBlock* block)
{
    unreached();
}

void CodeGen::genFuncletProlog(BasicBlock* block)
{
    unreached();
}

void CodeGen::genFuncletEpilog(BasicBlock* block)
{
    unreached();
}

void CodeGen::genEmitStartBlock(BasicBlock* block)
{
    unreached();
}

void CodeGen::genCodeForTreeNode(GenTree* treeNode)
{
    unreached();
}

void CodeGen::genCallFinally(BasicBlock* block)
{
    unreached();
}

void CodeGen::genEHCatchRet(BasicBlock* block)
{
    unreached();
}

void CodeGen::genIntToIntCast(GenTreeCast* cast)
{
    unreached();
}

void CodeGen::genFloatToFloatCast(GenTree* treeNode)
{
    unreached();
}

void CodeGen::genFloatToIntCast(GenTree* treeNode)
{
    unreached();
}

void CodeGen::genIntToFloatCast(GenTree* treeNode)
{
    unreached();
}

void CodeGen::genLoadLocalIntoReg(regNumber targetReg, unsigned lclNum)
{
    unreached();
}

void CodeGen::genStructReturn(GenTree* treeNode)
{
    unreached();
}

void CodeGen::genEmitGSCookieCheck(bool tailCall)
{
    unreached();
}

void CodeGen::genEmitHelperCall(unsigned helper, int argSize, emitAttr retSize, regNumber callTarget)
{
    unreached();
}

void CodeGen::genProfilingLeaveCallback(unsigned helper)
{
    unreached();
}

void CodeGen::inst_JMP(emitJumpKind jmp, BasicBlock* tgtBlock)
{
    unreached();
}

void CodeGen::instGen_Set_Reg_To_Zero(emitAttr size, regNumber reg, insFlags flags)
{
    unreached();
}

void CodeGen::genReportEH()
{
    unreached();
}

void CodeGen::genCreateAndStoreGCInfo(unsigned            codeSize,
                                      unsigned            prologSize,
                                      unsigned epilogSize DEBUGARG(void* codePtr))
{
    unreached();
}

void RegSet::verifyRegUsed(regNumber reg)
{
}

// Interpreter frames are laid out by the interpreter, so there is no native frame to measure.

int CodeGenInterface::genTotalFrameSize() const
{
    return 0;
}

int CodeGenInterface::genSPtoFPdelta() const
{
    return 0;
}

int CodeGenInterface::genCallerSPtoFPdelta() const
{
    return 0;
}

int CodeGenInterface::genCallerSPtoInitialSPdelta() const
{
    return 0;
}
