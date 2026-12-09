/* Reproduce Mesa ANV's concurrent sparse state tables without a GPU. */
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	struct stat st;
	int i;

	if (!dir || !*dir || stat(dir, &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 077)) {
		fprintf(stderr, "Set XDG_RUNTIME_DIR to a private directory you own\n");
		return 1;
	}

	/* Keep every file and mapping live until process exit. */
	for (i = 1; i <= 8; ++i) {
		char *path;
		int fd;
		volatile unsigned char *p;

		if (asprintf(&path, "%s/mesa-shared-state table-XXXXXX", dir) < 0)
			return 1;
		fd = mkostemp(path, O_CLOEXEC);
		if (fd < 0 || unlink(path) < 0) {
			perror(path);
			return 1;
		}
		free(path);
		if (ftruncate(fd, 1LL << 30) < 0) {
			int error = errno;
			fprintf(stderr, "table %d ftruncate errno=%d %s\n",
			    i, error, strerror(error));
			return 1;
		}
		p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (p == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		*p = i;
		if (*p != i)
			return 1;
	}
	puts("PASS 8 concurrent 1 GiB tables mapped and written");
	return 0;
}
