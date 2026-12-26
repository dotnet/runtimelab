// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _CODEGENINTERP_H_
#define _CODEGENINTERP_H_

#include "intopsshared.h"

// The conditions of comparisons, in the order of the opcode tables. _UN: unsigned, or for floating point, true if an
// operand is NaN.
enum RelopCond
{
    RC_EQ,
    RC_NE,
    RC_LT,
    RC_LE,
    RC_GT,
    RC_GE,
    RC_LT_UN,
    RC_LE_UN,
    RC_GT_UN,
    RC_GE_UN,
    RC_Count
};

//------------------------------------------------------------------------
// InterpCodeGen: Translates a method's rationalized LIR into interpreter bytecode.
//
// Every value lives in a slot of the interpreter frame. The frame is
//
//   parameters | constants | locals | locals to zero and GC locals | GC temps | other temps | outgoing arguments
//
// GC slots are zeroed on entry and reported as untracked for the whole method. The bytecode is
// generated twice: the first pass finds out how many temporaries are needed and where the locals
// are accessed, the second one uses the final frame layout. There, locals share slots if they are
// not in use at the same time and hold the same kind of GC reference.
//
// Methods that use something unsupported make the JIT return CORJIT_SKIPPED, and the caller
// falls back to the regular interpreter compiler.
//
class InterpCodeGen
{
    enum TempKind
    {
        TK_Ref,
        TK_Byref,
        TK_Other,
        TK_Count
    };

    struct NodeInfo
    {
        GenTree* node;
        int32_t  user;      // index of the user in the block, -1 if there is none
        int32_t  root;      // index of the node that this one is emitted with
        int32_t  treeEnd;   // index of the last node of the tree
        int32_t  loc;       // frame offset of the value
        int8_t   tempKind;  // temp to release once the value is consumed, -1 if there is none
        bool     contained; // emitted as part of its user
        bool     done;      // already emitted together with an operand
    };

    struct BranchReloc
    {
        int32_t     patchIndex; // slot that receives the relative offset
        int32_t     instrIndex; // slot that the offset is relative to
        BasicBlock* target;
    };

    struct AddrMode
    {
        GenTree* base        = nullptr;
        GenTree* index       = nullptr;
        ssize_t  scale       = 0;
        ssize_t  offset      = 0;
        bool     index64     = false;
        bool     isLocal     = false; // the address is the frame offset localOffset
        int32_t  localOffset = 0;
        bool     isAbs       = false; // the address is the constant in offset
    };

    struct ILMapping
    {
        int32_t          slot; // index in m_code
        IPmappingDscKind kind;
        ILLocation       location;
        bool             isLabel; // first mapping of a block
    };

    struct ArgRange
    {
        int32_t start;
        int32_t end;
        int32_t offset;
    };

    struct StructTemp
    {
        ClassLayout* layout;
        int32_t      offset;
        bool         inUse;
    };

    struct ConstSlot
    {
        int64_t value;
        bool    is8;
    };

    // What the GC has to know about a slot
    enum SlotKind : uint8_t
    {
        SK_Other,
        SK_Ref,
        SK_Byref,
        SK_PinnedRef,
        SK_PinnedByref
    };

    // The part of the method in which a local is in use. Positions number the nodes in the order of the blocks.
    struct LiveRange
    {
        int32_t first     = INT32_MAX;
        int32_t last      = -1;
        bool    exclusive = false; // needs slots of its own

        void Extend(int32_t from, int32_t to)
        {
            first = min(first, from);
            last  = max(last, to);
        }
    };

    struct FrameSlot
    {
        SlotKind kind;
        int32_t  last; // the slot is free behind this position
    };

    struct PlacedLocal
    {
        unsigned lclNum;
        unsigned slotCount;
        int32_t  first;
        int32_t  last;
        bool     zeroed; // has to be in the part of the frame that is zeroed on entry
    };

    Compiler* m_compiler;
    bool      m_final                   = false; // second pass
    bool      m_hasCombinedInstructions = false;

    // Frame layout
    int32_t*     m_lclOffset = nullptr;
    bool*        m_lclUsed   = nullptr;
    LiveRange*   m_lclRanges = nullptr; // null if locals do not share slots
    int32_t*     m_blockPos  = nullptr; // position of the start of each block
    int32_t      m_position  = 0;       // position of the end of the last block
    int32_t      m_argsSize  = 0;
    int32_t      m_zeroStart = 0;
    int32_t      m_zeroEnd   = 0;
    int32_t      m_localsEnd = 0;
    int32_t      m_tempBase[TK_Count];
    int32_t      m_tempMax[TK_Count];
    int32_t      m_tempCur[TK_Count];
    int32_t      m_constBase   = 0;
    int32_t      m_callArgs    = 0; // offset of the outgoing arguments
    int32_t      m_maxCallArgs = 0;
    int32_t      m_retHome     = -1; // struct that is returned
    ClassLayout* m_retLayout   = nullptr;

    jitstd::vector<int32_t>     m_freeTemps[TK_Count];
    jitstd::vector<StructTemp>  m_structTemps;
    jitstd::vector<ConstSlot>   m_consts;
    jitstd::vector<FrameSlot>   m_zeroedSlots; // of the locals, from m_zeroStart on
    jitstd::vector<int32_t>     m_code;
    jitstd::vector<void*>       m_dataItems;
    jitstd::vector<NodeInfo>    m_nodes;
    jitstd::vector<BranchReloc> m_relocs;
    jitstd::vector<ArgRange>    m_argRanges;
    jitstd::vector<ILMapping>   m_ilMappings;
    jitstd::vector<int32_t>     m_toRelease; // temps consumed by the node that is being emitted

    int32_t*    m_blockOffset          = nullptr;
    BasicBlock* m_block                = nullptr;
    int32_t     m_lastInstr            = -1; // start of the last instruction in the same block
    int32_t     m_prevInstr            = -1; // start of the one before it
    bool        m_hasCall              = false;
    bool        m_inLoop               = false;
    bool        m_inFilter             = false; // the current block is part of an exception filter
    bool        m_blockHasLabelMapping = false;

    [[noreturn]] void Bailout(const char* reason);

    // Bytecode
    void    Op(InterpOpcode op);
    void    Emit(int32_t value);
    void    Emit(InterpOpcode op, int32_t a);
    void    Emit(InterpOpcode op, int32_t a, int32_t b);
    void    Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c);
    void    Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c, int32_t d);
    void    Emit(InterpOpcode op, int32_t a, int32_t b, int32_t c, int32_t d, int32_t e);
    void    EmitTarget(int32_t instrIndex, BasicBlock* target);
    void    EmitJump(BasicBlock* target);
    bool    IsBackEdge(BasicBlock* target);
    int32_t DataItem(void* value);
    int32_t NewDataItem(void* value);
    int32_t HelperData(CorInfoHelpFunc helper);

    // Combined instructions
    bool IsInstr(int32_t instr, int32_t end, InterpOpcode op, int32_t length);
    bool IsLastInstr(InterpOpcode op, int32_t length);
    void RemoveLastInstr();
    void JoinLastInstrs();
    void KeepStoreApart(const AddrMode& am);
    bool IsTempSlot(int32_t offset);
    bool TryFoldLoad(InterpOpcode load, int32_t operand, int32_t* base, int32_t* offset);
    bool TryFoldConstant(int32_t operand, int32_t* bits);
    bool TryFoldBoundsCheck(int32_t array, int32_t index);
    bool TryEmitAddToField(int32_t base, int32_t offset, int32_t src);
    bool TryEmitBinaryFolded(genTreeOps oper, var_types type, int32_t dst, int32_t a, int32_t b);

    // Temps
    int32_t  AllocTemp(TempKind kind);
    TempKind KindOf(var_types type);
    int32_t  AllocStructTemp(ClassLayout* layout);
    void     ReleaseConsumed(size_t mark = 0);
    void     SetTemp(NodeInfo& info, var_types type);

    // Operands
    NodeInfo& Info(GenTree* node);
    int32_t   Use(GenTree* node);
    int32_t   UseAs(var_types type, GenTree* node);
    int32_t   Constant(int64_t value, bool is8);
    void      EmitConstant(int32_t dst, int64_t value, bool is8);
    int32_t   LocalOffset(GenTreeLclVarCommon* node);
    bool      IsSmallInPlace(LclVarDsc* varDsc);
    bool      IsInParent(LclVarDsc* varDsc);
    bool      IsImm(GenTree* node, int32_t* value);
    AddrMode  GetAddr(GenTree* addr);
    bool      MatchAddr(GenTree* addr, AddrMode* am, bool mark, int32_t root);
    bool      TryDecomposeScaled(GenTree* node, AddrMode* am);

    // Containment
    void AnalyzeBlock(BasicBlock* block);
    bool IsExposed(LclVarDsc* varDsc);
    bool CanMoveLocalRead(int32_t from, int32_t to, GenTreeLclVarCommon* lcl);
    bool NoEffectsBetween(int32_t from, int32_t to);
    bool MayThrowBetween(int32_t from, int32_t to);
    void Contain(NodeInfo& info, int32_t root);
    void ContainAddr(GenTree* addr, GenTree* user, int32_t root);

    // Nodes
    void    EmitBlock(BasicBlock* block);
    void    EmitNode(int32_t index);
    int32_t DestFor(int32_t index);
    void    EmitValue(GenTree* node, int32_t dst);
    void    EmitMove(var_types type, int32_t dst, int32_t src);
    void    EmitStructMove(int32_t dst, int32_t src, unsigned size);
    void    EmitLoad(var_types type, int32_t dst, const AddrMode& am, bool singleUse = false);
    void    EmitStore(var_types type, const AddrMode& am, int32_t src, bool barrier);
    int32_t EmitBase(const AddrMode& am, int32_t* offset);
    bool    IsScaledIndex(const AddrMode& am, var_types type);
    bool    FillsSlots(GenTree* addr, unsigned size);
    void    EmitLocalStore(var_types type, int32_t dst, int32_t src);
    void    EmitLea(int32_t dst, const AddrMode& am);
    void    EmitBoundsCheck64(int32_t index, int32_t length, bool isLength64);
    void    EmitIndexAddr(GenTreeIndexAddr* node, int32_t dst);
    void    EmitStructTo(int32_t dst, GenTree* data, ClassLayout* layout);
    void    EmitBlockStore(GenTreeBlk* store);
    void    EmitBinary(GenTree* node, int32_t dst);
    void    EmitCompareValue(GenTree* node, int32_t dst);
    void    EmitCast(GenTreeCast* cast, int32_t dst);
    void    EmitIntrinsic(GenTreeIntrinsic* node, int32_t dst);
    void    EmitJTrue(GenTree* node);
    void    EmitSwitch(GenTree* node);
    void    EmitReturn(GenTree* node);
    void    EmitReturnStruct(int32_t src, unsigned size);
    int32_t ParentFrame();
    void    EmitParentLoad(var_types type, int32_t dst, GenTreeLclVarCommon* lcl, unsigned size);
    void    EmitParentStore(GenTreeLclVarCommon* store);
    void    EmitParentStore(var_types type, int32_t offset, int32_t src);
    void    EmitFilterEntry(BasicBlock* block);
    bool    IsMarshaledPInvoke(CORINFO_METHOD_HANDLE method);
    bool    IsNativeStructCall(GenTreeCall* call);
    void    EmitCall(GenTreeCall* call, int32_t dst);
    bool    TryEmitHelper(GenTreeCall* call, int32_t dst);
    void    EmitArg(int32_t dst, CallArg& arg);
    void    CheckFrameSize(int32_t size);
    void    CheckFrameGrowth();
    int32_t PlaceArg(int32_t* next, ClassLayout* structLayout);
    int32_t ArgumentSlot(int32_t index);

    void     FindUsedLocals();
    void     RecordAccess(const NodeInfo& info, int32_t index);
    void     ComputeLiveRanges();
    SlotKind SlotKindOf(LclVarDsc* varDsc, unsigned slot);
    unsigned PlaceLocal(const PlacedLocal& local, jitstd::vector<FrameSlot>& slots, bool canGrow);
    void     Layout();
    void     EmitAll();
    void     PatchBranches();
    void     CombineInstructions();
    void     BuildOutput(void** methodCodePtr, uint32_t* methodCodeSize);
    void     BuildEHInfo();
    void     AddILMapping(IPmappingDscKind kind, const DebugInfo& di);
    void     BuildILMappings();
    void     BuildGCInfo(uint32_t codeSizeBytes);

public:
    InterpCodeGen(Compiler* compiler);
    void CompileMethod(void** methodCodePtr, uint32_t* methodCodeSize);
};

#endif // _CODEGENINTERP_H_
