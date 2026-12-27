project(ClrJit)

set_source_files_properties(${JIT_EXPORTS_FILE} PROPERTIES GENERATED TRUE)

add_library_clr(clrjit_static
    OBJECT
    ${JIT_SOURCES}
    ${JIT_ARCH_SOURCES}
    ${JITSHARED_SOURCES}
)
set_target_properties(clrjit_static PROPERTIES IGNORE_FEATURE_INTERPRETER_DIRECT_CALLS TRUE)

if(CLR_CMAKE_HOST_UNIX)
    add_dependencies(clrjit_static gcinfo)
endif(CLR_CMAKE_HOST_UNIX)

target_include_directories(clrjit_static PRIVATE ${JIT_SOURCE_DIR})
target_precompile_headers(clrjit_static PRIVATE [["jitpch.h"]])

if (FEATURE_STATIC_INTERPRETER_OPTIMIZER)
    # The optimizing compiler for interpreted code. It is linked together with the interpreter's own compiler and its
    # GC info encoder, which contain functions and classes of the same names for another target.
    set(GCINFO_ENCODER_SOURCE ${JIT_SOURCE_DIR}/../gcinfo/gcinfoencoder.cpp)
    set_source_files_properties(${GCINFO_ENCODER_SOURCE} PROPERTIES SKIP_PRECOMPILE_HEADERS TRUE)
    if(CLR_CMAKE_HOST_UNIX)
        # The JIT is compiled with this warning, the encoder isn't
        set_source_files_properties(${GCINFO_ENCODER_SOURCE} PROPERTIES COMPILE_OPTIONS "-Wno-tautological-compare")
    endif(CLR_CMAKE_HOST_UNIX)

    add_library_clr(clrjit_interp_static
        OBJECT
        ${JIT_SOURCES}
        ${JIT_INTERP_SOURCES}
        ${GCINFO_ENCODER_SOURCE}
    )
    set_target_definitions_to_custom_os_and_arch(TARGET clrjit_interp_static OS universal ARCH interp)
    set_target_properties(clrjit_interp_static PROPERTIES IGNORE_FEATURE_STATICALLY_LINKED TRUE)
    target_compile_definitions(clrjit_interp_static PRIVATE
        jitStartup=interpOptimizerStartup
        getJit=getInterpOptimizer
        assertAbort=interpOptimizerAssertAbort
        NOMEM=InterpOptimizerNOMEM
        TGcInfoEncoder=TInterpOptimizerGcInfoEncoder
        BitStreamWriter=InterpOptimizerBitStreamWriter
        GcInfoSize=InterpOptimizerGcInfoSize
        g_FiGcInfoSize=g_interpOptimizerFiGcInfoSize
        g_PiGcInfoSize=g_interpOptimizerPiGcInfoSize
        g_NumSlimHeaders=g_interpOptimizerNumSlimHeaders
        g_NumFatHeaders=g_interpOptimizerNumFatHeaders
        MethodSet=InterpOptimizerMethodSet
        EnsureInstructionSetFlagsAreValid=InterpOptimizerEnsureInstructionSetFlagsAreValid
        Set64BitInstructionSetVariants=InterpOptimizerSet64BitInstructionSetVariants
    )
    target_include_directories(clrjit_interp_static PRIVATE ${JIT_SOURCE_DIR} ${JIT_SOURCE_DIR}/../interpreter/inc)
    target_precompile_headers(clrjit_interp_static PRIVATE [["jitpch.h"]])
endif()
