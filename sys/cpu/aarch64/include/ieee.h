#ifndef _CPU_IEEE_H_
#define _CPU_IEEE_H_
struct ieee_single {
	unsigned int sng_frac : 23, sng_exp : 8, sng_sign : 1;
};
struct ieee_double {
	unsigned int dbl_fracl;
	unsigned int dbl_frach : 20, dbl_exp : 11, dbl_sign : 1;
};
struct ieee_ext {
	unsigned long ext_fracl;
	unsigned long ext_frach : 48, ext_exp : 15, ext_sign : 1;
};
#define SNG_EXP_INFNAN	255
#define DBL_EXP_INFNAN	2047
#define EXT_EXP_INFNAN	32767
#define SNG_EXP_BIAS	127
#define DBL_EXP_BIAS	1023
#define EXT_EXP_BIAS	16383
#endif
