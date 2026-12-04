cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Pull in the Raspberry Pi Pico SDK (from PICO_SDK_PATH or the installed location)
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB: keep the SDK's copy out entirely
set(SKIP_TINYUSB 1)

include(pico_sdk_import.cmake)

project(ssh_client C CXX ASM)

pico_sdk_init()

add_executable(ssh_client
    main.c
)

pico_set_program_name(ssh_client "ssh_client")
pico_set_program_version(ssh_client "0.1")

# Console on UART1 (GP4 TX / GP5 RX), not USB CDC, so USB carries only the
# NCM network link
pico_enable_stdio_uart(ssh_client 1)
pico_enable_stdio_usb(ssh_client 0)
target_compile_definitions(ssh_client PRIVATE PICO_DEFAULT_UART=1 PICO_DEFAULT_UART_TX_PIN=4 PICO_DEFAULT_UART_RX_PIN=5)

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

# Ethernet, lwIP on top, and the SSH client
target_link_libraries(ssh_client
    pico_stdlib
    pico_usb_ncm_lwip
    pico_usb_ncm_ssh
)

# Static address (192.168.137.2, set in main.c): no DHCP needed on the host
target_compile_definitions(ssh_client PRIVATE
    PICO_USB_NCM_LWIP_ADDRESSING=0
    PICO_USB_MAX_CLASS_INSTANCES=2
)

target_include_directories(ssh_client PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# -DSSH_SHELL=ON: interactive shell instead of the exec test command (main.c)
option(SSH_SHELL "Run an interactive shell instead of SSH_COMMAND" OFF)
if (SSH_SHELL)
    target_compile_definitions(ssh_client PRIVATE SSH_SHELL=1)
endif()

target_link_options(ssh_client PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ssh_client)
