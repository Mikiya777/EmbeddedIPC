set(EMBEDDEDIPC_MPP_ROOT "" CACHE PATH "Root of the target Rockchip MPP SDK")

if(EMBEDDEDIPC_MPP_ROOT)
    find_path(RockchipMPP_INCLUDE_DIR NAMES rk_mpi.h
        HINTS "${EMBEDDEDIPC_MPP_ROOT}"
        PATH_SUFFIXES include/rockchip include
        NO_DEFAULT_PATH)
    find_library(RockchipMPP_LIBRARY NAMES rockchip_mpp librockchip_mpp.so.1
        HINTS "${EMBEDDEDIPC_MPP_ROOT}"
        PATH_SUFFIXES lib lib/aarch64-linux-gnu
        NO_DEFAULT_PATH)
else()
    find_path(RockchipMPP_INCLUDE_DIR NAMES rk_mpi.h PATH_SUFFIXES rockchip)
    find_library(RockchipMPP_LIBRARY NAMES rockchip_mpp librockchip_mpp.so.1)
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(RockchipMPP
    REQUIRED_VARS RockchipMPP_INCLUDE_DIR RockchipMPP_LIBRARY)
mark_as_advanced(RockchipMPP_INCLUDE_DIR RockchipMPP_LIBRARY)

if(RockchipMPP_FOUND AND NOT TARGET Rockchip::MPP)
    add_library(Rockchip::MPP UNKNOWN IMPORTED)
    set_target_properties(Rockchip::MPP PROPERTIES
        IMPORTED_LOCATION "${RockchipMPP_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${RockchipMPP_INCLUDE_DIR}")
endif()
