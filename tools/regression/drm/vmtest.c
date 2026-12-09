#include <sys/types.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/wait.h>
#define CHECK(x)                                                                       \
	do {                                                                           \
		if (!(x)) {                                                            \
			printf("USER FAIL %d: %s ", __LINE__, #x);                     \
			perror("test");                                                \
			return 1;                                                      \
		}                                                                      \
	} while (0)
int
main(void)
{
	int a = open("/dev/gemtest0", O_RDWR), b = open("/dev/gemtest1", O_RDWR);
	uint64_t off[3];
	size_t p = getpagesize();
	char *x[3], *y[3];
	setbuf(stdout, NULL);
	CHECK(a >= 0 && b >= 0);
	CHECK(ioctl(a, _IOR('Z', 1, uint64_t[3]), off) == 0);
	for (int i = 0; i < 3; i++) {
		printf("USER mmap %d at %jx\n", i, (uintmax_t)off[i]);
		CHECK(mmap(NULL, p, PROT_READ, MAP_SHARED, b, off[i]) == MAP_FAILED);
		CHECK(
		    mmap(NULL, 3 * p, PROT_READ, MAP_SHARED, a, off[i]) == MAP_FAILED);
		x[i] = mmap(NULL, p, PROT_READ | PROT_WRITE, MAP_SHARED, a, off[i]);
		CHECK(x[i] != MAP_FAILED);
		y[i] = mmap(NULL, 2 * p, PROT_READ | PROT_WRITE, MAP_SHARED, a, off[i]);
		CHECK(y[i] != MAP_FAILED);
		CHECK(x[i][i] == 0);
		x[i][i] = 40 + i;
		CHECK(y[i][i] == 40 + i);
	}
	CHECK(ioctl(a, _IO('Z', 2)) == 0);
	for (int i = 0; i < 3; i++)
		CHECK(mmap(NULL, p, PROT_READ, MAP_SHARED, a, off[i]) == MAP_FAILED);
	close(a);
	for (int i = 0; i < 3; i++) {
		CHECK(munmap(x[i], p) == 0);
		y[i][p + i] = 50 + i;
		CHECK(y[i][i] == 40 + i && y[i][p + i] == 50 + i);
	}
	CHECK(y[0][p + 2] == 52 && y[2][p] == 50);
	int syncfd[2], status;
	CHECK(pipe(syncfd) == 0);
	pid_t kid = fork();
	CHECK(kid >= 0);
	if (!kid) {
		char ch;
		close(syncfd[1]);
		CHECK(read(syncfd[0], &ch, 1) == 1);
		for (int j = 0; j < 3; j++) {
			CHECK(y[j][j] == 40 + j && y[j][p + j] == 50 + j);
			y[j][p + j] += 1;
			CHECK(munmap(y[j], 2 * p) == 0);
		}
		_exit(0);
	}
	close(syncfd[0]);
	for (int i = 0; i < 3; i++)
		CHECK(munmap(y[i], 2 * p) == 0);
	CHECK(write(syncfd[1], "x", 1) == 1);
	CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0);
	puts("USER PASS fork inherited mappings after parent munmap");
	CHECK(ioctl(b, _IO('Z', 3)) == 0);
	close(b);
	puts("USER PASS shmem, DMA and TTM mmap, access, bounds, aliases, "
	     "close-before-fault, munmap");
	return 0;
}
