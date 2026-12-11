# =============================================================================
# htOS -- RTOS kernel build system (layered C-OOD modular architecture)
#
#   Target : STM32F103C8T6  (Cortex-M3, 72 MHz, 64 KB FLASH / 20 KB SRAM)
#   Flasher: ST-Link v2 over SWD (OpenOCD) -- see bsp/stm32f103c8t6/openocd.cfg
#
# Quick start (Ninja + presets):
#   cmake --preset debug
#   cmake --build --preset debug
#   cmake --build --preset debug --target size
#
# Artefacts (build/<preset>/): htOS.elf, htOS.bin, htOS.hex, htOS.map
# =============================================================================
cmake_minimum_required(VERSION 3.21)

project(htOS
  VERSION     0.1.0
  DESCRIPTION "htOS RTOS kernel for STM32F103C8T6"
  LANGUAGES   C ASM)

# --- Build type default ------------------------------------------------------
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type (Debug|Release)" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release)
endif()

# --- Language standard -------------------------------------------------------
set(CMAKE_C_STANDARD          11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS        OFF)   # -std=c11, not -std=gnu11

# =============================================================================
# Paths
# =============================================================================
set(HTOS_ROOT   "${CMAKE_CURRENT_SOURCE_DIR}")
set(HTOS_VENDOR "${HTOS_ROOT}/vendor")
set(HTOS_BSP    "${HTOS_ROOT}/bsp/stm32f103c8t6")

set(HTOS_CMSIS_CORE_INC   "${HTOS_VENDOR}/CMSIS/Core/Include")
set(HTOS_CMSIS_DEVICE_INC "${HTOS_VENDOR}/CMSIS/Device/ST/STM32F1xx/Include")
set(HTOS_HAL_INC          "${HTOS_VENDOR}/STM32F1xx_HAL_Driver/Inc")
set(HTOS_HAL_SRC          "${HTOS_VENDOR}/STM32F1xx_HAL_Driver/Src")

set(HTOS_SYSTEM_SOURCE
    "${HTOS_VENDOR}/CMSIS/Device/ST/STM32F1xx/Source/Templates/system_stm32f1xx.c")
set(HTOS_STARTUP_SOURCE
    "${HTOS_VENDOR}/CMSIS/Device/ST/STM32F1xx/Source/Templates/gcc/startup_stm32f103xb.s")

# Linker script: 64 KB FLASH / 20 KB RAM for the STM32F103C8Tx (read-only).
set(HTOS_LINKER_SCRIPT "${HTOS_VENDOR}/linker/STM32F103C8TX_FLASH.ld")

foreach(_required_file IN ITEMS
    "${HTOS_SYSTEM_SOURCE}"
    "${HTOS_STARTUP_SOURCE}"
    "${HTOS_LINKER_SCRIPT}"
    "${HTOS_CMSIS_CORE_INC}/core_cm3.h"
    "${HTOS_CMSIS_DEVICE_INC}/stm32f103xb.h")
  if(NOT EXISTS "${_required_file}")
    message(FATAL_ERROR "Required toolchain/vendor file is missing: ${_required_file}")
  endif()
endforeach()

# =============================================================================
# Feature Options & Centralized Configuration Interface
# =============================================================================
set(HTOS_HEAP_BYTES 0 CACHE STRING "TLSF heap size in bytes for the firmware (0 = pure static)")
option(HTOS_STATS_FORMATTING "Compile htTaskList() and print it at boot" OFF)
option(HTOS_LATENCY_STATS "Compile the latency instrument and report it from the logger" OFF)
option(HTOS_USE_TIMERS "Compile software timer service (configUSE_TIMERS=1)" OFF)
option(HTOS_USE_EVENT_GROUPS "Compile 24-bit event groups (configUSE_EVENT_GROUPS=1)" OFF)
option(HTOS_USE_BLOCK_POOL "Compile deterministic fixed-size block pool (configUSE_BLOCK_POOL=1)" OFF)
option(HTOS_USE_STREAM_BUFFERS "Compile SPSC stream and message buffers (configUSE_STREAM_BUFFERS=1)" OFF)
option(HTOS_USE_FAIR_SHARE "Compile Fair-Share scheduling policy (configUSE_SCHED_POLICY_FAIR_SHARE=1)" OFF)
option(HTOS_USE_EDF "Compile Earliest-Deadline-First scheduling policy (configUSE_SCHED_POLICY_EDF=1)" OFF)
option(HTOS_ASYNC_CONSOLE "Use interrupt-driven ring-buffered UART console TX (BOARD_CONSOLE_ASYNC_TX=1)" OFF)
option(HTOS_USE_COREDUMP "Compile mCoreDump ELF fault-dump module (MCD_OS_HTOS=1)" OFF)
option(HTOS_USE_SHELL "Compile LetterShell interactive CLI over USART3 (HTOS_USE_SHELL=1)" OFF)
option(HTOS_USE_TICKLESS_IDLE "Enable Cortex-M3 SysTick Tickless Idle (configUSE_TICKLESS_IDLE=1)" OFF)

add_library(htos_mcu_flags INTERFACE)
target_compile_options(htos_mcu_flags INTERFACE
  -mcpu=cortex-m3
  -mthumb
  -ffunction-sections
  -fdata-sections)

add_library(htos_cmsis INTERFACE)
target_include_directories(htos_cmsis INTERFACE
  "${HTOS_CMSIS_CORE_INC}"
  "${HTOS_CMSIS_DEVICE_INC}")
target_compile_definitions(htos_cmsis INTERFACE STM32F103xB)

add_library(htos_config INTERFACE)
target_compile_definitions(htos_config INTERFACE configTOTAL_HEAP_SIZE=${HTOS_HEAP_BYTES})
if(HTOS_STATS_FORMATTING)
  target_compile_definitions(htos_config INTERFACE configUSE_STATS_FORMATTING_FUNCTIONS=1)
endif()
if(HTOS_LATENCY_STATS)
  target_compile_definitions(htos_config INTERFACE configUSE_LATENCY_STATS=1)
endif()
if(HTOS_USE_TIMERS)
  target_compile_definitions(htos_config INTERFACE configUSE_TIMERS=1)
endif()
if(HTOS_USE_EVENT_GROUPS)
  target_compile_definitions(htos_config INTERFACE configUSE_EVENT_GROUPS=1)
endif()
if(HTOS_USE_BLOCK_POOL)
  target_compile_definitions(htos_config INTERFACE configUSE_BLOCK_POOL=1)
endif()
if(HTOS_USE_STREAM_BUFFERS)
  target_compile_definitions(htos_config INTERFACE configUSE_STREAM_BUFFERS=1)
endif()
if(HTOS_USE_FAIR_SHARE)
  target_compile_definitions(htos_config INTERFACE configUSE_SCHED_POLICY_FAIR_SHARE=1)
endif()
if(HTOS_USE_EDF)
  target_compile_definitions(htos_config INTERFACE configUSE_SCHED_POLICY_EDF=1)
endif()
if(HTOS_ASYNC_CONSOLE)
  target_compile_definitions(htos_config INTERFACE BOARD_CONSOLE_ASYNC_TX=1)
endif()
if(HTOS_USE_TICKLESS_IDLE)
  target_compile_definitions(htos_config INTERFACE configUSE_TICKLESS_IDLE=1)
endif()
if(HTOS_USE_COREDUMP)
  target_compile_definitions(htos_config INTERFACE
    MCD_OS_HTOS=1
    HTOS_USE_COREDUMP=1)
endif()
if(HTOS_USE_SHELL)
  target_compile_definitions(htos_config INTERFACE
    HTOS_USE_SHELL=1
    BOARD_CONSOLE_RX_ENABLE=1)
endif()

# =============================================================================
# Sources Discovery
# =============================================================================
file(GLOB HTOS_KERNEL_SOURCES CONFIGURE_DEPENDS
  "${HTOS_ROOT}/kernel/core/*.c"
  "${HTOS_ROOT}/kernel/sched/*.c"
  "${HTOS_ROOT}/kernel/ipc/*.c"
  "${HTOS_ROOT}/kernel/mm/*.c"
  "${HTOS_ROOT}/kernel/diag/*.c")
file(GLOB HTOS_ARCH_SOURCES CONFIGURE_DEPENDS "${HTOS_ROOT}/arch/arm/cortex-m3/*.c")
file(GLOB HTOS_BSP_SOURCES  CONFIGURE_DEPENDS "${HTOS_BSP}/*.c")
file(GLOB HTOS_APP_SOURCES  CONFIGURE_DEPENDS "${HTOS_ROOT}/app/*.c")

set(HTOS_HAL_DRIVER_SOURCES
  "${HTOS_HAL_SRC}/stm32f1xx_hal.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_cortex.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_rcc.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_rcc_ex.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_gpio.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_gpio_ex.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_uart.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_pwr.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_iwdg.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_dma.c"
  "${HTOS_HAL_SRC}/stm32f1xx_hal_exti.c")

foreach(_hal_source IN LISTS HTOS_HAL_DRIVER_SOURCES)
  if(NOT EXISTS "${_hal_source}")
    message(FATAL_ERROR "Required HAL source is missing: ${_hal_source}")
  endif()
endforeach()

list(LENGTH HTOS_KERNEL_SOURCES _n_kernel)
list(LENGTH HTOS_ARCH_SOURCES   _n_arch)
list(LENGTH HTOS_BSP_SOURCES    _n_bsp)
list(LENGTH HTOS_APP_SOURCES    _n_app)
message(STATUS "htOS sources: kernel=${_n_kernel} arch=${_n_arch} bsp=${_n_bsp} app=${_n_app}")

# =============================================================================
# Layered Modular Targets (Compile-Time Encapsulation)
# =============================================================================

# 1. CPU Architecture Port Layer
add_library(htos_arch OBJECT ${HTOS_ARCH_SOURCES})
set_target_properties(htos_arch PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(htos_arch
  PUBLIC  "${HTOS_ROOT}/arch/arm/cortex-m3"
  PRIVATE "${HTOS_ROOT}/kernel/include")
target_link_libraries(htos_arch PUBLIC htos_cmsis htos_config htos_mcu_flags)
target_compile_options(htos_arch PRIVATE -Wall -Wextra -Werror)

# 2. HAL-Free Kernel Layer (encapsulates kernel/private/)
add_library(htos_kernel OBJECT ${HTOS_KERNEL_SOURCES})
set_target_properties(htos_kernel PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(htos_kernel
  PUBLIC  "${HTOS_ROOT}/kernel/include"
  PRIVATE "${HTOS_ROOT}/kernel/private")
target_link_libraries(htos_kernel PUBLIC htos_arch htos_config htos_mcu_flags)
target_compile_options(htos_kernel PRIVATE -Wall -Wextra -Werror)

# 3. Vendor STM32 HAL Drivers
add_library(htos_hal OBJECT ${HTOS_HAL_DRIVER_SOURCES} "${HTOS_SYSTEM_SOURCE}")
set_target_properties(htos_hal PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(htos_hal
  PUBLIC  "${HTOS_HAL_INC}"
  PRIVATE "${HTOS_BSP}")
target_link_libraries(htos_hal PUBLIC htos_cmsis htos_mcu_flags)
target_compile_options(htos_hal PRIVATE -Wall -Wextra -Werror)

# 4. STM32F103C8T6 Board Support Package (cannot access kernel/private/)
add_library(htos_bsp_stm32f103 OBJECT ${HTOS_BSP_SOURCES})
set_target_properties(htos_bsp_stm32f103 PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(htos_bsp_stm32f103 PUBLIC "${HTOS_BSP}")
target_link_libraries(htos_bsp_stm32f103 PUBLIC htos_hal htos_kernel htos_config htos_mcu_flags)
target_compile_options(htos_bsp_stm32f103 PRIVATE -Wall -Wextra -Werror)

# 5. Optional Middleware: mCoreDump (third_party upstream + OSAL adapter)
if(HTOS_USE_COREDUMP)
  add_library(htos_mcoredump_upstream OBJECT
    "${HTOS_ROOT}/third_party/mcoredump/src/coredump.c"
    "${HTOS_ROOT}/third_party/mcoredump/src/faultdump.c"
    "${HTOS_ROOT}/third_party/mcoredump/src/mcd_arm.c"
    "${HTOS_ROOT}/third_party/mcoredump/arch/armv7m.c")
  set_target_properties(htos_mcoredump_upstream PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_include_directories(htos_mcoredump_upstream
    PUBLIC  "${HTOS_ROOT}/third_party/mcoredump/inc"
            "${HTOS_ROOT}/third_party/mcoredump/arch"
            "${HTOS_ROOT}/third_party/mcoredump/src")
  target_link_libraries(htos_mcoredump_upstream PUBLIC htos_kernel htos_cmsis htos_config htos_mcu_flags)
  target_compile_options(htos_mcoredump_upstream PRIVATE -Wall -Wextra -Wno-unused-parameter)

  add_library(htos_coredump OBJECT "${HTOS_ROOT}/components/coredump/htosAdaptation.c")
  set_target_properties(htos_coredump PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_include_directories(htos_coredump
    PUBLIC  "${HTOS_ROOT}/components/coredump"
    PRIVATE "${HTOS_ROOT}/kernel/private")
  target_link_libraries(htos_coredump PUBLIC htos_mcoredump_upstream htos_kernel htos_config htos_mcu_flags)
  target_compile_options(htos_coredump PRIVATE -Wall -Wextra -Werror)
endif()

# 6. Optional Middleware: LetterShell (third_party upstream + commands + port adapter)
if(HTOS_USE_SHELL)
  add_library(htos_lettershell_upstream OBJECT
    "${HTOS_ROOT}/third_party/lettershell/src/shell.c"
    "${HTOS_ROOT}/third_party/lettershell/src/shell_ext.c")
  set_target_properties(htos_lettershell_upstream PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_include_directories(htos_lettershell_upstream
    PUBLIC  "${HTOS_ROOT}/third_party/lettershell/src"
    PRIVATE "${HTOS_ROOT}/components/shell")
  target_link_libraries(htos_lettershell_upstream PUBLIC htos_kernel htos_config htos_mcu_flags)
  target_compile_options(htos_lettershell_upstream PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-cast-function-type)

  add_library(htos_shell_cmds OBJECT "${HTOS_ROOT}/components/shell/shell_cmd_list.c")
  set_target_properties(htos_shell_cmds PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_include_directories(htos_shell_cmds PRIVATE "${HTOS_ROOT}/components/shell")
  target_link_libraries(htos_shell_cmds PUBLIC htos_lettershell_upstream htos_kernel htos_config htos_mcu_flags)
  if(HTOS_USE_COREDUMP)
    target_link_libraries(htos_shell_cmds PUBLIC htos_coredump)
  endif()
  target_compile_options(htos_shell_cmds PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-cast-function-type)

  add_library(htos_shell OBJECT "${HTOS_ROOT}/components/shell/shell_port.c")
  set_target_properties(htos_shell PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_include_directories(htos_shell PUBLIC "${HTOS_ROOT}/components/shell")
  target_link_libraries(htos_shell PUBLIC htos_lettershell_upstream htos_kernel htos_config htos_mcu_flags)
  if(HTOS_USE_COREDUMP)
    target_link_libraries(htos_shell PUBLIC htos_coredump)
  endif()
  target_compile_options(htos_shell PRIVATE -Wall -Wextra -Werror)
endif()

# =============================================================================
# Application Executable (cannot access kernel/private/)
# =============================================================================
add_executable(htOS
  ${HTOS_APP_SOURCES}
  "${HTOS_STARTUP_SOURCE}"
  $<TARGET_OBJECTS:htos_arch>
  $<TARGET_OBJECTS:htos_kernel>
  $<TARGET_OBJECTS:htos_hal>
  $<TARGET_OBJECTS:htos_bsp_stm32f103>)

set_target_properties(htOS PROPERTIES
  OUTPUT_NAME   "htOS"
  SUFFIX        ".elf"
  PREFIX        ""
  LINK_DEPENDS  "${HTOS_LINKER_SCRIPT}"
  C_STANDARD    11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS  OFF)

target_link_libraries(htOS PRIVATE htos_bsp_stm32f103 htos_kernel)
if(HTOS_USE_COREDUMP)
  target_sources(htOS PRIVATE
    $<TARGET_OBJECTS:htos_mcoredump_upstream>
    $<TARGET_OBJECTS:htos_coredump>)
  target_link_libraries(htOS PRIVATE htos_coredump)
endif()
if(HTOS_USE_SHELL)
  target_sources(htOS PRIVATE
    $<TARGET_OBJECTS:htos_lettershell_upstream>
    $<TARGET_OBJECTS:htos_shell_cmds>
    $<TARGET_OBJECTS:htos_shell>)
  target_link_libraries(htOS PRIVATE htos_shell)
endif()

target_compile_options(htOS PRIVATE
  $<$<COMPILE_LANGUAGE:C>:-Wall>
  $<$<COMPILE_LANGUAGE:C>:-Wextra>
  $<$<COMPILE_LANGUAGE:C>:-Werror>)

target_link_options(htOS PRIVATE
  "-T${HTOS_LINKER_SCRIPT}"
  --specs=nano.specs
  --specs=nosys.specs
  -Wl,--gc-sections
  -Wl,--no-warn-rwx-segments
  "-Wl,-Map=${CMAKE_BINARY_DIR}/htOS.map"
  -Wl,--print-memory-usage)

# =============================================================================
# ROM budget & Artefacts
# =============================================================================
set(HTOS_ROM_BUDGET_BYTES 61440 CACHE STRING "ROM budget in bytes (.text+.data)")
set(HTOS_RAM_BUDGET_BYTES 20480 CACHE STRING "RAM budget in bytes (.data+.bss)")
set(HTOS_SIZE_DIR "${HTOS_ROOT}/build" CACHE PATH "Where size.txt is recorded")
message(STATUS "htOS ROM budget: ${HTOS_ROM_BUDGET_BYTES} bytes of 65536 (64 KB)")

set(HTOS_SIZE_REPORT_SCRIPT "${HTOS_ROOT}/scripts/size-report.cmake")
set(HTOS_BIN "${CMAKE_BINARY_DIR}/htOS.bin")
set(HTOS_HEX "${CMAKE_BINARY_DIR}/htOS.hex")

add_custom_command(TARGET htOS POST_BUILD
  COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:htOS>" "${HTOS_BIN}"
  COMMAND "${CMAKE_OBJCOPY}" -O ihex   "$<TARGET_FILE:htOS>" "${HTOS_HEX}"
  COMMAND "${CMAKE_COMMAND}"
          "-DHTOS_ELF=$<TARGET_FILE:htOS>"
          "-DHTOS_SIZE_TOOL=${CMAKE_SIZE}"
          "-DHTOS_ROM_BUDGET=${HTOS_ROM_BUDGET_BYTES}"
          "-DHTOS_RAM_BUDGET=${HTOS_RAM_BUDGET_BYTES}"
          "-DHTOS_SIZE_DIR=${HTOS_SIZE_DIR}"
          "-DHTOS_BUILD_NAME=${CMAKE_BUILD_TYPE}"
          -P "${HTOS_SIZE_REPORT_SCRIPT}"
  BYPRODUCTS "${HTOS_BIN}" "${HTOS_HEX}"
  COMMENT "objcopy -> htOS.bin / htOS.hex, then ROM budget check")

add_custom_target(size
  COMMAND "${CMAKE_COMMAND}"
          "-DHTOS_ELF=$<TARGET_FILE:htOS>"
          "-DHTOS_SIZE_TOOL=${CMAKE_SIZE}"
          "-DHTOS_ROM_BUDGET=${HTOS_ROM_BUDGET_BYTES}"
          "-DHTOS_RAM_BUDGET=${HTOS_RAM_BUDGET_BYTES}"
          "-DHTOS_SIZE_DIR=${HTOS_SIZE_DIR}"
          "-DHTOS_BUILD_NAME=${CMAKE_BUILD_TYPE}"
          -P "${HTOS_SIZE_REPORT_SCRIPT}"
  DEPENDS htOS
  USES_TERMINAL
  COMMENT "htOS firmware size report (text/data/bss)")

message(STATUS "htOS: build type=${CMAKE_BUILD_TYPE} generator=${CMAKE_GENERATOR}")
message(STATUS "htOS: artefacts -> ${CMAKE_BINARY_DIR}/htOS.elf|.bin|.hex|.map")
