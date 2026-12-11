add_library(lxr_descriptor_interface INTERFACE)
target_include_directories(lxr_descriptor_interface INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..)
add_dependencies(lxr_descriptor_interface eventing_headers)
if(NOT CLR_CMAKE_LXR_OBJECT_START_BITMAP)
    target_compile_definitions(lxr_descriptor_interface INTERFACE LXR_OBJECT_START_WALK)
endif()
generate_data_descriptors(
    LIBRARY_NAME lxr_dll_descriptor
    CONTRACT_NAME "GCContractDescriptorLxr"
    INTERFACE_TARGET lxr_descriptor_interface)

if(CLR_CMAKE_LXR_BUILD_BITMAP_VARIANT AND NOT CLR_CMAKE_LXR_OBJECT_START_BITMAP)
    add_library(lxr_bitmap_descriptor_interface INTERFACE)
    target_include_directories(lxr_bitmap_descriptor_interface INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_dependencies(lxr_bitmap_descriptor_interface eventing_headers)
    generate_data_descriptors(
        LIBRARY_NAME lxr_bitmap_dll_descriptor
        CONTRACT_NAME "GCContractDescriptorLxr"
        INTERFACE_TARGET lxr_bitmap_descriptor_interface)
endif()
