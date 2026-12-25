# CMake toolchain file for ARM Cortex-M4 (arm-none-eabi-gcc)
# First release explicitly locks soft-float ABI (-mfloat-abi=soft) while
# reserving TCB layout anchors for Phase 2 FPU lazy stacking.

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR cortex-m4)

# Allow compiler probing without requiring a board-specific linker script
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(MR_ARMGCC_HINT "E:/ARMCC_Toolchain/arm-gnu-toolchain-13.2.Rel1-mingw-w64-i686-arm-none-eabi/bin")

find_program(MR_ARM_GCC     arm-none-eabi-gcc     HINTS "${MR_ARMGCC_HINT}" REQUIRED)
find_program(MR_ARM_AR      arm-none-eabi-ar      HINTS "${MR_ARMGCC_HINT}" REQUIRED)
find_program(MR_ARM_RANLIB  arm-none-eabi-ranlib  HINTS "${MR_ARMGCC_HINT}" REQUIRED)
find_program(MR_ARM_OBJCOPY arm-none-eabi-objcopy HINTS "${MR_ARMGCC_HINT}" REQUIRED)
find_program(MR_ARM_OBJDUMP arm-none-eabi-objdump HINTS "${MR_ARMGCC_HINT}" REQUIRED)
find_program(MR_ARM_SIZE    arm-none-eabi-size    HINTS "${MR_ARMGCC_HINT}" REQUIRED)

set(CMAKE_C_COMPILER   "${MR_ARM_GCC}")
set(CMAKE_ASM_COMPILER "${MR_ARM_GCC}")
set(CMAKE_AR           "${MR_ARM_AR}")
set(CMAKE_RANLIB       "${MR_ARM_RANLIB}")

set(MR_CPU_FLAGS "-mcpu=cortex-m4 -mthumb -mfloat-abi=soft")

set(CMAKE_C_FLAGS_INIT   "${MR_CPU_FLAGS} -ffunction-sections -fdata-sections")
set(CMAKE_ASM_FLAGS_INIT "${MR_CPU_FLAGS} -x assembler-with-cpp")
