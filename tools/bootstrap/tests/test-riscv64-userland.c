#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static __thread volatile int initialized __attribute__((aligned(64))) = 41;
static __thread volatile int zeroed;
static volatile sig_atomic_t delivered;

static void
handler(int signo)
{
	delivered = signo;
}

static void *
worker(void *parent)
{
	if (&initialized == parent || initialized != 41 || zeroed)
		return NULL;
	initialized = 7;
	return parent;
}

static int
check_thread(void)
{
	pthread_t thread;
	void *result;
	int error;

	error = pthread_create(&thread, NULL, worker, (void *)&initialized);
	if (error) {
		fprintf(stderr, "pthread_create: %s\n", strerror(error));
		return 1;
	}
	return pthread_join(thread, &result) || result != &initialized ||
	    initialized != 41;
}

int
main(int argc, char **argv)
{
	struct sigaction action = { .sa_handler = handler };
	sigjmp_buf jump;
	int fd[2];
	uintptr_t volatile address = (uintptr_t)&initialized;
	char byte;
	if (argc != 2 || strcmp(argv[1], "riscv64") || initialized != 41 || zeroed)
		return 1;
	if (address % 64 != 0)
		return 3;
	if (close(-1) != -1 || errno != EBADF || pipe(fd) ||
	    write(fd[1], "R", 1) != 1 || read(fd[0], &byte, 1) != 1 || byte != 'R')
		return 2;
	if (sigsetjmp(jump, 1) == 0)
		siglongjmp(jump, 1);
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGUSR1, &action, NULL) || raise(SIGUSR1) ||
	    delivered != SIGUSR1 || check_thread())
		return 4;
	printf("DragonFly riscv64 libc %d\n", ++initialized);
	return 0;
}
