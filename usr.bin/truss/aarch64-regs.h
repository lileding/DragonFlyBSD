/* DragonFly AArch64 passes the syscall number in x8, arguments in x0-x7. */
static inline int
syscall_number(const struct reg *regs, int *first)
{
	int number = regs->r_x[8];

	*first = number == SYS_syscall || number == SYS___syscall;
	return *first ? (int)regs->r_x[0] : number;
}

static inline int
syscall_failed(const struct reg *regs)
{
	/* The carry bit in NZCV indicates an error. */
	return (regs->r_spsr & (1U << 29)) != 0;
}
