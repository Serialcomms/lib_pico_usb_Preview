# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

# pico, pico_w, pico2, pico2_w, pimoroni_pico_plus2_rp2350 ...
#
# Same bus ceiling on both chips; the RP2350 measured 11.3% faster outbound.
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB: leave it out of the SDK entirely, so a
# stray pico_enable_stdio_usb(... 1) cannot link a second USB stack.
set(SKIP_TINYUSB 1)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ncm_iperf C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# lwIP is an SDK submodule; without it the SDK quietly creates no lwIP
# targets.
if (NOT TARGET pico_lwip_core)
    message(FATAL_ERROR
        "lwIP is not present in the Pico SDK at ${PICO_SDK_PATH}.\n"
        "It is a git submodule and has not been fetched. Run:\n"
        "    git -C ${PICO_SDK_PATH} submodule update --init lib/lwip\n"
        "and configure again.")
endif()

# pico_lwip_iperf is lwiperf, and it is part of the SDK's own lwIP copy
# rather than anything this project vendors. Checked separately from
# pico_lwip_core because an older SDK could have the one without the other,
# and the failure then is a missing symbol at link time rather than
# something that names itself.
if (NOT TARGET pico_lwip_iperf)
    message(FATAL_ERROR
        "pico_lwip_iperf is not available in the Pico SDK at ${PICO_SDK_PATH}.\n"
        "This example needs lwIP's lwiperf application, which the SDK exposes\n"
        "as that target. Check that lib/lwip is fetched and up to date.")
endif()

add_executable(ncm_iperf
    main.c
)

pico_set_program_name(ncm_iperf "ncm_iperf")
pico_set_program_version(ncm_iperf "0.1")

# Console: usb (CDC, the default), uart, or none. The CDC endpoints are
# polled by the host and spend transaction slots the network wants; none
# measured 11% faster inbound. none has no menu, so only host-driven
# (inbound) tests run.
set(IPERF_CONSOLE "usb" CACHE STRING "Console transport: usb, uart or none")
set_property(CACHE IPERF_CONSOLE PROPERTY STRINGS usb uart none)

if (IPERF_CONSOLE STREQUAL "usb")
    set(IPERF_CONSOLE_VALUE 0)
elseif (IPERF_CONSOLE STREQUAL "uart")
    set(IPERF_CONSOLE_VALUE 1)
elseif (IPERF_CONSOLE STREQUAL "none")
    set(IPERF_CONSOLE_VALUE 2)
else()
    message(FATAL_ERROR "IPERF_CONSOLE must be usb, uart or none, not '${IPERF_CONSOLE}'")
endif()

message(STATUS "ncm_iperf: console ${IPERF_CONSOLE}")

# USB stdio would pull in TinyUSB; UART stdio only for the uart console
pico_enable_stdio_usb(ncm_iperf 0)

if (IPERF_CONSOLE STREQUAL "uart")
    pico_enable_stdio_uart(ncm_iperf 1)
else()
    pico_enable_stdio_uart(ncm_iperf 0)
endif()

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

# Only lwiperf: anything else on the link would be measured too
target_link_libraries(ncm_iperf
    hardware_adc
    pico_stdlib
    pico_usb_ncm_lwip
    pico_lwip_iperf
)

# The CDC driver only where the console is on the bus
if (IPERF_CONSOLE STREQUAL "usb")
    target_link_libraries(ncm_iperf pico_usb_cdc)
endif()

# DHCP client (PICO_USB_NCM_LWIP_ADDRESSING: 0 static, 2 DHCP client)
target_compile_definitions(ncm_iperf PRIVATE
    PICO_USB_NCM_LWIP_ADDRESSING=2
)

# iperf_lwipopts.h overrides the library's TCP window, pools and heap; the
# quotes must reach the compiler
target_compile_definitions(ncm_iperf PRIVATE
    PICO_USB_NCM_LWIPOPTS_EXTRA="iperf_lwipopts.h"
)

# Run from RAM instead of XIP flash. Measured no difference (6568 -> 6584
# in, 7656 -> 7696 out, inside the spread).
#   cmake -DIPERF_COPY_TO_RAM=1 ...
set(IPERF_COPY_TO_RAM 0 CACHE STRING "Run from RAM rather than XIP from flash")

if (IPERF_COPY_TO_RAM)
    pico_set_binary_type(ncm_iperf copy_to_ram)
    message(STATUS "ncm_iperf: binary type copy_to_ram (code runs from RAM)")
endif()

# System clock: the SDK's own -DPICO_USE_FASTEST_SUPPORTED_CLOCK=1 (200 MHz
# on the RP2040, certified since SDK 2.1.1; no change on the RP2350). It
# must be that variable, which reaches runtime_init_clocks.c; a define here
# would not.

# Core for the USB interrupt (0 or 1); lwIP stays on the core running
# main(). Measured no difference.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_iperf pico_usb_multicore)
endif()

target_compile_definitions(ncm_iperf PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# ----------------------------------------------------------------------------
# The experiment's knobs
# ----------------------------------------------------------------------------

# NTB_SIZE sets both directions at once, for a sweep:
#   cmake -DNTB_SIZE=2048 ...
set(NTB_SIZE 4096 CACHE STRING "NTB size in bytes, both directions")

# Measured optimum: IN 8192
# gains 3.4% outbound over 4096; OUT above 4096 gains nothing inbound.
if (NOT DEFINED PICO_USB_NCM_NTB_IN_SIZE)
    set(PICO_USB_NCM_NTB_IN_SIZE 8192)
endif()

if (NOT DEFINED PICO_USB_NCM_NTB_OUT_SIZE)
    set(PICO_USB_NCM_NTB_OUT_SIZE 4096)
endif()

# NTB_SIZE, when given, overrides both
if (NOT NTB_SIZE STREQUAL "4096")
    set(PICO_USB_NCM_NTB_IN_SIZE ${NTB_SIZE})
    set(PICO_USB_NCM_NTB_OUT_SIZE ${NTB_SIZE})
endif()

target_compile_definitions(ncm_iperf PRIVATE
    IPERF_CONSOLE=${IPERF_CONSOLE_VALUE}
    PICO_USB_NCM_NTB_IN_SIZE=${PICO_USB_NCM_NTB_IN_SIZE}
    PICO_USB_NCM_NTB_OUT_SIZE=${PICO_USB_NCM_NTB_OUT_SIZE}
)

# A larger CDC transmit buffer: a full console screen must not block the
# measured main loop
if (IPERF_CONSOLE STREQUAL "usb")
    target_compile_definitions(ncm_iperf PRIVATE
        PICO_USB_MAX_CLASS_INSTANCES=2
        PICO_USB_CDC_TX_BUFFER_SIZE=4096
        PICO_USB_CDC_RX_BUFFER_SIZE=256
    )
else()
    target_compile_definitions(ncm_iperf PRIVATE
        PICO_USB_MAX_CLASS_INSTANCES=1
    )
endif()

message(STATUS "ncm_iperf: NTB sizes ${PICO_USB_NCM_NTB_IN_SIZE} in, "
               "${PICO_USB_NCM_NTB_OUT_SIZE} out")

# Transmit queue, a power of two. The library's 2048 holds one MTU frame, so
# nothing aggregates; 8192 holds five, matching the IN block.
#   cmake -DNCM_TX_QUEUE_SIZE=2048 ...
set(NCM_TX_QUEUE_SIZE 8192 CACHE STRING "NCM transmit queue in bytes, power of two")

target_compile_definitions(ncm_iperf PRIVATE
    PICO_USB_NCM_TX_QUEUE_SIZE=${NCM_TX_QUEUE_SIZE}
)

message(STATUS "ncm_iperf: NCM transmit queue ${NCM_TX_QUEUE_SIZE} bytes")

# RP2040-E15 workaround, on by default on the RP2040. Measured no cost.
#   cmake -DPICO_USB_RP2040_E15_FIX=0 ...
if (DEFINED PICO_USB_RP2040_E15_FIX)
    target_compile_definitions(ncm_iperf PRIVATE PICO_USB_RP2040_E15_FIX=${PICO_USB_RP2040_E15_FIX})
    message(STATUS "ncm_iperf: RP2040-E15 workaround ${PICO_USB_RP2040_E15_FIX}")
endif()

# lwIP tuning, forwarded to iperf_lwipopts.h:
#   -DIPERF_TCP_WND_SEGMENTS=8   TCP window in MSS
#   -DIPERF_PBUF_POOL_SIZE=16    1536-byte receive buffers
#   -DIPERF_MEMP_NUM_TCP_SEG=48  TCP segment descriptors
#   -DIPERF_MEM_SIZE=24576       lwIP heap
#   -DIPERF_CHECK_RX_DATA=1      verify the received test pattern
foreach(IPERF_OPTION IPERF_TCP_WND_SEGMENTS IPERF_PBUF_POOL_SIZE
                     IPERF_MEMP_NUM_TCP_SEG IPERF_MEM_SIZE IPERF_CHECK_RX_DATA)
    if (DEFINED ${IPERF_OPTION})
        target_compile_definitions(ncm_iperf PRIVATE ${IPERF_OPTION}=${${IPERF_OPTION}})
        message(STATUS "ncm_iperf: ${IPERF_OPTION}=${${IPERF_OPTION}}")
    endif()
endforeach()

# Listening port, 5001 by default (iPerf 2's)
if (DEFINED IPERF_PORT)
    target_compile_definitions(ncm_iperf PRIVATE IPERF_PORT=${IPERF_PORT})
    message(STATUS "ncm_iperf: IPERF_PORT=${IPERF_PORT}")
endif()

# On-chip temperature; always passed, since main.c needs it before its
# includes
set(IPERF_TEMPERATURE 1 CACHE STRING "Show the on-chip temperature sensor reading")

target_compile_definitions(ncm_iperf PRIVATE IPERF_TEMPERATURE=${IPERF_TEMPERATURE})

target_include_directories(ncm_iperf PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine"). main.c carries the same
# default; keep them equal.
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

target_compile_definitions(ncm_iperf PRIVATE DEVICE_VERSION=${DEVICE_VERSION})

message(STATUS "ncm_iperf: device version ${DEVICE_VERSION}")

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_iperf PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# An RGB LED shows the stage reached as a colour. The pins come from the
# board header for the Pimoroni Tiny 2040 and Tiny 2350; name them here for
# any other RGB board:
#
#   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
#
# LED_RGB_ACTIVE_LOW defaults to 1, which is how both Tiny boards are wired.
foreach(LED_RGB_OPTION LED_RGB_R_PIN LED_RGB_G_PIN LED_RGB_B_PIN LED_RGB_ACTIVE_LOW)
    if (DEFINED ${LED_RGB_OPTION})
        target_compile_definitions(ncm_iperf PRIVATE ${LED_RGB_OPTION}=${${LED_RGB_OPTION}})
    endif()
endforeach()

# Put the git commit in the banner. build_version.h is regenerated at every
# build (not just at configure), so the banner always matches the code.
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_iperf_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_iperf ncm_iperf_version)
target_include_directories(ncm_iperf PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link. Worth more attention here
# than elsewhere: the buffer pools this example raises are the largest
# static allocation in the tree, and the RAM figure is what says whether a
# sweep's next step will fit.
target_link_options(ncm_iperf PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_iperf)

# A copy of the .uf2 carrying a version suffix, so that the newest one is
# identifiable at a glance among downloads. Bump this when making a build
# worth telling apart from the last; the unsuffixed ncm_iperf.uf2 is still
# written, so the VS Code extension's run and debug tasks are unaffected.
#
# On this example the suffix earns its keep: a sweep produces a .uf2 per
# setting and they are otherwise indistinguishable in a downloads folder.
set(UF2_VERSION "V01" CACHE STRING "Suffix added to a copy of the .uf2")

# ... and told to the firmware, so the banner names the file on the board.
# A git hash alone does not: several .uf2 files can share a commit.
target_compile_definitions(ncm_iperf PRIVATE BUILD_UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET ncm_iperf POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ncm_iperf>/ncm_iperf.uf2
            $<TARGET_FILE_DIR:ncm_iperf>/ncm_iperf_${UF2_VERSION}.uf2
    COMMENT "Copying ncm_iperf.uf2 to ncm_iperf_${UF2_VERSION}.uf2"
)
