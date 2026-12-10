/* Binutils 2.34 implements the ISA 2.2 spelling of RV64GC. */
#define TARGET_DEFAULT_ISA_SPEC ISA_SPEC_CLASS_2P2
#define TARGET_RISCV_DEFAULT_ARCH rv64gc
#define TARGET_RISCV_DEFAULT_ABI lp64d
#define TARGET_RISCV_ATTRIBUTE 1
#define TARGET_DEFAULT_ASYNC_UNWIND_TABLES 1
#define EXTRA_SPECS \
  { "dfbsd_dynamic_linker", DFBSD_DYNAMIC_LINKER }, \
  { "subtarget_asm_debugging_spec", "" }, { "subtarget_asm_spec", "" }
#define TARGET_ASM_FILE_END file_end_indicate_exec_stack
