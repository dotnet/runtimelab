set(CMAKE_INCLUDE_CURRENT_DIR ON)

if(FEATURE_STANDALONE_GC)
  add_definitions(-DFEATURE_STANDALONE_GC)
  remove_definitions(-DSTRESS_HEAP)
  remove_definitions(-DWRITE_BARRIER_CHECK)
endif(FEATURE_STANDALONE_GC)

add_definitions(-DFEATURE_SVR_GC)
add_definitions(-DFEATURE_SATORI_GC)
add_definitions(-DFEATURE_SATORI_EXTERNAL_OBJECTS)

set(GC_SOURCES
  ../gc/gceventstatus.cpp
  ../gc/gcconfig.cpp
  ../gc/gccommon.cpp
  ../gc/gcscan.cpp
  ../gc/handletable.cpp
  ../gc/handletablecore.cpp
  ../gc/handletablescan.cpp
  ../gc/objecthandle.cpp
  ../gc/gchandletable.cpp
  ../gc/gcload.cpp
  ../gc/gcbridge.cpp
  ../gc/handletablecache.cpp
  SatoriGC.cpp
  SatoriHandlePartitioner.cpp
  SatoriHeap.cpp
  SatoriPage.cpp
  SatoriRegion.cpp
  SatoriEscape.cpp
  SatoriObject.cpp
  SatoriRegionQueue.cpp
  SatoriAllocator.cpp
  SatoriRecycler.cpp
  SatoriIncrementalRelocation.cpp
  SatoriFullGCNotification.cpp
  SatoriNoGC.cpp
  SatoriTrimmer.cpp
  SatoriFinalizationQueue.cpp
  SatoriAllocationContext.cpp
  SatoriUtil.cpp
  SatoriLock.cpp
  SatoriWorkList.cpp
)

include_directories(../gc)
include_directories(../pal/inc)

if (CLR_CMAKE_TARGET_WIN32)
  list(APPEND GC_SOURCES ../gc/windows/Native.rc)

  set(GC_WRITE_BARRIER_SOURCES
    ${ARCH_SOURCES_DIR}/writebarrier.asm
    ${ARCH_SOURCES_DIR}/SatoriEscapeStub.asm
  )

  set(GC_HEADERS
    ../gc/env/common.h
    ../gc/env/etmdummy.h
    ../gc/env/gcenv.base.h
    ../gc/env/gcenv.ee.h
    ../gc/env/gcenv.h
    ../gc/env/gcenv.interlocked.h
    ../gc/env/gcenv.interlocked.inl
    ../gc/env/gcenv.object.h
    ../gc/env/gcenv.os.h
    ../gc/env/gcenv.structs.h
    ../gc/env/gcenv.sync.h
    ../gc/env/gcenv.windows.inl
    ../gc/env/volatile.h
    ../gc/gc.h
    ../gc/gcinternal.h
    ../gc/gcconfig.h
    ../gc/gcbridge.h
    ../gc/gcdesc.h
    ../gc/gcenv.ee.standalone.inl
    ../gc/gcenv.inl
    ../gc/gcevent_serializers.h
    ../gc/gcevents.h
    ../gc/gceventstatus.h
    ../gc/gchandletableimpl.h
    ../gc/gcimpl.h
    ../gc/gcinterface.dac.h
    ../gc/gcinterface.ee.h
    ../gc/gcinterface.h
    ../gc/gcpriv.h
    ../gc/gcrecord.h
    ../gc/gcscan.h
    ../gc/handletable.h
    ../gc/handletable.inl
    ../gc/handletablepriv.h
    ../gc/objecthandle.h
    ../gc/softwarewritewatch.h
    SatoriGC.h
    SatoriHandlePartitioner.h
    SatoriHeap.h
    SatoriPage.h
    SatoriRegion.h
    ThreadLocalCollection.h
    SatoriRegion.inl
    SatoriObject.h
    SatoriObject.inl
    SatoriPrefetchQueue.h
    SatoriQueue.h
    SatoriRegionQueue.h
    SatoriAllocator.h
    SatoriRecycler.h
    SatoriTrimmer.h
    SatoriFinalizationQueue.h
    SatoriWorkChunk.h
    SatoriWorkList.h
    SatoriAllocationContext.h
    SatoriUtil.h
    SatoriLock.h
    satoriconstants.h
  )
else()
  set(GC_WRITE_BARRIER_SOURCES
    ${ARCH_SOURCES_DIR}/writebarrier.S
    ${ARCH_SOURCES_DIR}/SatoriEscapeStub.S
  )
endif(CLR_CMAKE_TARGET_WIN32)

if(CLR_CMAKE_HOST_WIN32)
  set (GC_LINK_LIBRARIES
    ${STATIC_MT_CRT_LIB}
    ${STATIC_MT_VCRT_LIB}
    kernel32.lib
    advapi32.lib
    coreclrminipal)
endif(CLR_CMAKE_HOST_WIN32)

set (GC_LINK_LIBRARIES
    ${GC_LINK_LIBRARIES}
    gc_pal
    minipal)

list(APPEND GC_SOURCES ${GC_HEADERS})

convert_to_absolute_path(GC_SOURCES ${GC_SOURCES})

# SatoriEscapeStub relies on SatoriEscape.cpp not using vector registers. MSVC has no option for that, we can only check its
# code, see SatoriEscapeCheck.py below.
if(CLR_CMAKE_HOST_UNIX)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # The options that disable the registers would also disable types that <math.h> may use (_Float16 in macOS SDKs,
    # NEON types in glibc). This one only keeps the compiler from using the registers when the code does not ask for it.
    set(NO_VECTOR_REGISTERS -mno-implicit-float)
  elseif(CLR_CMAKE_HOST_ARCH_AMD64)
    # GCC does not have -mno-implicit-float.
    set(NO_VECTOR_REGISTERS -mno-sse)
  else()
    set(NO_VECTOR_REGISTERS -mgeneral-regs-only)
  endif()

  set_source_files_properties(SatoriEscape.cpp PROPERTIES COMPILE_OPTIONS ${NO_VECTOR_REGISTERS})
elseif(MSVC)
  # With /GL the linker generates the code, and there is nothing in the object file to check.
  set_source_files_properties(SatoriEscape.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/GL->")
endif()

if (CLR_CMAKE_TARGET_WIN32)
  if (CLR_CMAKE_HOST_ARCH_ARM64)
    # The Microsoft ARM64 assembler does not have a built-in C preprocessor,
    # unlike ml64, so the asm sources need to be preprocessed first.
    include_directories(
      ${ARCH_SOURCES_DIR}
      ../vm/${ARCH_SOURCES_DIR}
      ${CMAKE_CURRENT_BINARY_DIR}/../vm/wks)
    convert_to_absolute_path(GC_WRITE_BARRIER_SOURCES ${GC_WRITE_BARRIER_SOURCES})
    preprocess_files(GC_WRITE_BARRIER_SOURCES ${GC_WRITE_BARRIER_SOURCES})
  elseif (CMAKE_GENERATOR MATCHES "Visual Studio")
    # MASM does not get the definitions of a target that has only assembly files.
    set_source_files_properties(${GC_WRITE_BARRIER_SOURCES} PROPERTIES
      COMPILE_DEFINITIONS "FEATURE_SATORI_EXTERNAL_OBJECTS;$<$<OR:$<CONFIG:Debug>,$<CONFIG:Checked>>:_DEBUG>")
  endif()
endif (CLR_CMAKE_TARGET_WIN32)

add_library_clr(satori_writebarrier OBJECT ${GC_WRITE_BARRIER_SOURCES})
target_include_directories(satori_writebarrier PRIVATE
  ${ARCH_SOURCES_DIR}
  ../vm/${ARCH_SOURCES_DIR}
  ${CMAKE_CURRENT_BINARY_DIR}/../vm/wks)

if (CLR_CMAKE_TARGET_WIN32 AND NOT CLR_CMAKE_HOST_ARCH_ARM AND NOT CLR_CMAKE_HOST_ARCH_ARM64)
  # writebarrier.asm includes the generated AsmConstants.inc
  add_dependencies(satori_writebarrier asmconstants_inc)
endif()

if(FEATURE_STANDALONE_GC)
  add_library_clr(satorigc SHARED ${GC_SOURCES} $<TARGET_OBJECTS:satori_writebarrier>)
  add_dependencies(satorigc eventing_headers)
  target_link_libraries(satorigc PRIVATE ${GC_LINK_LIBRARIES})

  # Before satorigc is linked, check that the code of SatoriEscape.cpp does not use vector registers and does not call
  # anything that may use them. Every architecture has its own script for that, next to its SatoriEscapeStub.
  # With sanitizers every memory access is a call, so the check would always fail.
  if(NOT CLR_CMAKE_ENABLE_SANITIZERS)
    if(MSVC)
      set(DISASSEMBLER ${CMAKE_LINKER})
    else()
      set(DISASSEMBLER ${CMAKE_OBJDUMP})
    endif()

    if(DISASSEMBLER)
      include(FindPython)
      add_custom_command(TARGET satorigc PRE_LINK
        COMMAND ${Python_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/${ARCH_SOURCES_DIR}/SatoriEscapeCheck.py ${DISASSEMBLER} $<CONFIG>
          "$<FILTER:$<TARGET_OBJECTS:satorigc>,INCLUDE,SatoriEscape\\.(cpp\\.)?o(bj)?$>"
        VERBATIM)
    else()
      message(WARNING "objdump is not found, the code of SatoriEscape.cpp will not be checked.")
    endif()
  endif()

  # target_link_libraries(satorigc PRIVATE gc_dll_wks_descriptor)
  # if(FEATURE_SVR_GC)
  #   target_link_libraries(satorigc PRIVATE gc_dll_svr_descriptor)
  # endif()
  install_clr(TARGETS satorigc DESTINATIONS . COMPONENT runtime)

  add_definitions(-DBUILD_AS_STANDALONE)

  add_definitions(-DFX_VER_INTERNALNAME_STR=satorigc.dll)
  add_definitions(-DVERIFY_HEAP)
  add_definitions(-DGC_CONFIG_DRIVEN)
  if(CLR_CMAKE_HOST_APPLE)
    # The implementation of GCToOSInterface on Apple platforms makes use of non-POSIX
    # pthreads APIs, which by default are not included in the pthreads header
    # unless we define this macro.
    add_definitions(-D_DARWIN_C_SOURCE)
  endif(CLR_CMAKE_HOST_APPLE)

  include_directories(../gc/env)

  # add_definitions(-DGC_DESCRIPTOR)
  # add_subdirectory(datadescriptor)

  install_clr(TARGETS satorigc DESTINATIONS . sharedFramework COMPONENT runtime)
endif(FEATURE_STANDALONE_GC)
