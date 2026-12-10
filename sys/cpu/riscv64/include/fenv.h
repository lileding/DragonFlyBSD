#ifndef _CPU_FENV_H_
#define _CPU_FENV_H_
typedef unsigned int fexcept_t;
typedef unsigned int fenv_t;
#define FE_INEXACT	1
#define FE_UNDERFLOW	2
#define FE_OVERFLOW	4
#define FE_DIVBYZERO	8
#define FE_INVALID	16
#define FE_ALL_EXCEPT	31
#define FE_TONEAREST	0
#define FE_TOWARDZERO	1
#define FE_DOWNWARD	2
#define FE_UPWARD	3
extern const fenv_t __fe_dfl_env;
#define FE_DFL_ENV	(&__fe_dfl_env)
#endif
