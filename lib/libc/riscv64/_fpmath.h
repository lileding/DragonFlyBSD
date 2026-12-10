/* Little-endian IEEE binary128 with an implicit leading bit. */
union IEEEl2bits {
	long double e;
	struct {
		unsigned long manl;
		unsigned long manh : 48;
		unsigned long exp : 15;
		unsigned long sign : 1;
	} bits;
};

#define LDBL_IMPLICIT_NBIT
#define LDBL_MANH_SIZE	48
#define LDBL_MANL_SIZE	64
#define LDBL_TO_ARRAY32(u, a) do {			\
	(a)[0] = (uint32_t)(u).bits.manl;		\
	(a)[1] = (uint32_t)((u).bits.manl >> 32);	\
	(a)[2] = (uint32_t)(u).bits.manh;		\
	(a)[3] = (uint32_t)((u).bits.manh >> 32);	\
} while (0)
#define mask_nbit_l(u) ((void)0)
