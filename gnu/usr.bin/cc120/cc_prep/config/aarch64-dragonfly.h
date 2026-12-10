/* DragonFly uses the AArch64 LP64 ELF ABI. */
#undef CPP_SPEC
#define CPP_SPEC "%{posix:-D_POSIX_SOURCE}"
#undef EXTRA_SPECS
#define EXTRA_SPECS \
  { "asm_cpu_spec", ASM_CPU_SPEC }, \
  { "dfbsd_dynamic_linker", DFBSD_DYNAMIC_LINKER }
#define TARGET_ASM_FILE_END file_end_indicate_exec_stack
#define TARGET_DEFAULT_ASYNC_UNWIND_TABLES 1
