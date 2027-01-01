cmake_minimum_required(VERSION 3.20)

# Linux 6.13 is the first kernel version with support for MO= flag
# in the Kbuild system. This might be bumped up, as time progress
# and I don't intend to support older kernels.
set(MIN_KERNEL_VERSION "6.13")

# --------------------------------------------------
# Buildroot vs Native (host) mode selection
# --------------------------------------------------
set(BUILDROOT_DIR "" CACHE PATH "Buildroot root directory")
set(TOOLCHAIN_PREFIX "" CACHE STRING "Toolchain architecture prefix")
set(KERNEL_RELEASE "" CACHE STRING
    "Kernel version for a native build, empty for the running kernel")

set(KERNEL_MODULE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/kernel)
set(KMOD_STAGE ${CMAKE_BINARY_DIR}/kmod)
set(STAMP ${KMOD_STAGE}/.stamp)

if(BUILDROOT_DIR STREQUAL "")
    set(NATIVE_MODE ON)
else()
    set(NATIVE_MODE OFF)
endif()

message(STATUS "Native mode: ${NATIVE_MODE}")

project(ufedm C)

message(STATUS "C compiler: ${CMAKE_C_COMPILER}")
message(STATUS "System: ${CMAKE_SYSTEM_NAME}")

if(TOOLCHAIN_PREFIX MATCHES "x86_64")
    set(KERNEL_ARCH "x86")

elseif(TOOLCHAIN_PREFIX MATCHES "aarch64")
    set(KERNEL_ARCH "arm64")

elseif(TOOLCHAIN_PREFIX MATCHES "^arm")
    set(KERNEL_ARCH "arm")

elseif(TOOLCHAIN_PREFIX MATCHES "riscv64")
    set(KERNEL_ARCH "riscv")

else()
    message(FATAL_ERROR "Unknown toolchain prefix: ${TOOLCHAIN_PREFIX}")
endif()

if(KERNEL_ARCH STREQUAL "")
    message(FATAL_ERROR
        "KERNEL_ARCH is not set.\n"
        "Are you running on a non-supported architecture?")
endif()

if(NATIVE_MODE)

    message(STATUS "Building against native host kernel")

    if(KERNEL_RELEASE STREQUAL "")
        execute_process(
            COMMAND uname -r
            OUTPUT_VARIABLE KERNEL_RELEASE
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
    endif()

    set(LINUX_TREE "/lib/modules/${KERNEL_RELEASE}/build")

    if(NOT EXISTS "${LINUX_TREE}")
        message(FATAL_ERROR
            "Kernel build directory not found:\n"
            "  ${LINUX_TREE}\n"
            "Install the headers for this kernel.")
    endif()

    message(STATUS "Native compile: ${KERNEL_ARCH}")

    set(KERNEL_MAKE_ARGS
        -C ${LINUX_TREE}
	    M=${KERNEL_MODULE_SRC}
        MO=${CMAKE_BINARY_DIR}/kmod
        modules
    )

else()

    message(STATUS "Building against Buildroot")

    set(BR_OUTPUT "${BUILDROOT_DIR}/output")

    #
    # Find kernel tree
    #
    file(GLOB KERNEL_DIRS
        "${BR_OUTPUT}/build/linux-*")

    list(LENGTH KERNEL_DIRS NUM_KERNELS)

    if(NUM_KERNELS EQUAL 0)
        message(FATAL_ERROR "No linux-* directory found")
    endif()

    list(GET KERNEL_DIRS 0 LINUX_TREE)

    #
    # Find cross compiler
    #
    file(GLOB GCC_CANDIDATES
        "${BR_OUTPUT}/host/bin/*gcc")

    list(LENGTH GCC_CANDIDATES NUM_GCC)

    if(NUM_GCC EQUAL 0)
        message(FATAL_ERROR "No Buildroot gcc found")
    endif()

    list(GET GCC_CANDIDATES 0 GCC_PATH)

    string(REPLACE "gcc" "" CROSS_COMPILE "${GCC_PATH}")

    message(STATUS "Linux tree: ${LINUX_TREE}")
    message(STATUS "Cross compile: ${CROSS_COMPILE}")
    message(STATUS "Cross compile target: ${KERNEL_ARCH}")

    set(KERNEL_MAKE_ARGS
        -C ${LINUX_TREE}
	    M=${KERNEL_MODULE_SRC}
        MO=${CMAKE_BINARY_DIR}/kmod
        ARCH=${KERNEL_ARCH}
        CROSS_COMPILE=${CROSS_COMPILE}
        modules
    )

endif()

# Check kernel version now
execute_process(
    COMMAND make -s -C "${LINUX_TREE}" kernelversion
    OUTPUT_VARIABLE KERNEL_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE KERNEL_VERSION_RESULT
)

# There could be a problem fetching the version, so exit now
if(NOT KERNEL_VERSION_RESULT EQUAL 0 OR KERNEL_VERSION STREQUAL "")
    message(FATAL_ERROR
        "Cannot determine kernel version from: ${LINUX_TREE}"
    )
endif()

# Or it's just an old kernel...
if(KERNEL_VERSION VERSION_LESS MIN_KERNEL_VERSION)
    message(FATAL_ERROR
        "Kernel ${KERNEL_VERSION} is too old. "
        "Minimum supported version is ${MIN_KERNEL_VERSION}."
    )
endif()

add_custom_target(kernel_module ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory
            ${CMAKE_BINARY_DIR}/kmod

    COMMAND ${CMAKE_MAKE_PROGRAM} ${KERNEL_MAKE_ARGS}

    COMMAND ${CMAKE_COMMAND} -E copy
    	    ${CMAKE_BINARY_DIR}/kmod/ufedm.ko
    	    ${KMOD_STAGE}/

    WORKING_DIRECTORY ${KERNEL_MODULE_SRC}
    VERBATIM
)

add_custom_target(kernel_module_clean
    COMMAND ${CMAKE_COMMAND} -E make_directory
            ${CMAKE_BINARY_DIR}/kmod

    COMMAND ${CMAKE_MAKE_PROGRAM}
	-C ${LINUX_TREE}
	M=${KERNEL_MODULE_SRC}
    MO=${CMAKE_BINARY_DIR}/kmod
        clean

    WORKING_DIRECTORY ${KERNEL_MODULE_SRC}
    VERBATIM
)

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/user)
