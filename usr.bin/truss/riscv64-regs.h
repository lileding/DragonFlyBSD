/* DragonFly RISC-V passes the syscall number in t0 and arguments in a0-a7. */
static inline int
syscall_number(const struct reg *regs, int *first)
{
	int number = regs->t[0];

	*first = number == SYS_syscall || number == SYS___syscall;
	return *first ? (int)regs->a[0] : number;
}

static inline int
syscall_failed(const struct reg *regs)
{
	/* The syscall sets t0 on error. */
	return regs->t[0] != 0;
}
