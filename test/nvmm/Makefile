TESTS= irqchip level

all: /tmp/calc-vm ${TESTS}

/tmp/calc-vm: calc-vm.c
	cc -g -std=c99 -Wall -Wextra -o ${.TARGET} ${.ALLSRC} -lnvmm

.for test in ${TESTS}
${test}: ${test}.c
	cc -g -std=c99 -Wall -Wextra -Werror -I../../lib/libnvmm -I../../sys \
	    -pthread -o $@ ${.ALLSRC} ${LIBNVMM:U-lnvmm}
.endfor

clean:
	rm -f /tmp/calc-vm ${TESTS}
