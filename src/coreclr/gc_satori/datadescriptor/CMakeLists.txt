# cDAC contract descriptor of the Satori GC (GC contract version "satori1").
# Satori has a single heap kind, so one descriptor serves both workstation and server configurations.

add_library(satori_dll_descriptor_interface INTERFACE)
target_include_directories(satori_dll_descriptor_interface INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..)
add_dependencies(satori_dll_descriptor_interface eventing_headers)
generate_data_descriptors(
    LIBRARY_NAME satori_dll_descriptor
    CONTRACT_NAME "GCContractDescriptorSatori"
    INTERFACE_TARGET satori_dll_descriptor_interface)
