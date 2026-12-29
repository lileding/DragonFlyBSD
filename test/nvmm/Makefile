all: /tmp/calc-vm irqchip

/tmp/calc-vm: calc-vm.c
	cc -g -std=c99 -Wall -Wextra -o ${.TARGET} ${.ALLSRC} -lnvmm

irqchip: irqchip.c
	cc -g -std=c99 -Wall -Wextra -Werror -I../../lib/libnvmm -I../../sys \
	    -o $@ irqchip.c ${LIBNVMM:U-lnvmm}

clean:
	rm -f /tmp/calc-vm irqchip
