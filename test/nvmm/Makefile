TESTS= irqchip notify ioevent irqfd level nmi cr8 paging contention

all: /tmp/calc-vm ${TESTS}

/tmp/calc-vm: calc-vm.c
	cc -g -std=c99 -Wall -Wextra -o ${.TARGET} ${.ALLSRC} -lnvmm

cr8: cr8_guest.S
contention: contention_guest.S
paging: paging.h

.for test in ${TESTS}
${test}: ${test}.c
	cc -g -std=c99 -Wall -Wextra -Werror -I../../lib/libnvmm -I../../sys \
	    -pthread -o $@ ${.ALLSRC:N*.h} ${LIBNVMM:U-lnvmm}
.endfor

clean:
	rm -f /tmp/calc-vm ${TESTS}
