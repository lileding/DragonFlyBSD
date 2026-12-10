#ifndef _CPU_PROFILE_H_
#define _CPU_PROFILE_H_
#define FUNCTION_ALIGNMENT 4
#define _MCOUNT_DECL static void count_call
#define MCOUNT								\
	void _mcount(u_long) __attribute__((no_instrument_function));	\
	void _mcount(u_long frompc)					\
	{								\
		count_call(frompc, (u_long)__builtin_return_address(0));	\
	}
#endif
