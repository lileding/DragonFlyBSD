/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <unistd.h>
#include <nvmm.h>

enum { ROUNDS = 20000 };

struct writer {
	int fd;
	int ack;
	unsigned int slow;
};

static void *
send_notifications(void *arg)
{
	struct writer *writer = arg;
	struct timespec start, end;
	uint64_t value;

	for (int i = 0; i < ROUNDS; ++i) {
		assert(read(writer->ack, &value, sizeof(value)) == sizeof(value));
		assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
		assert(write(writer->fd, &value, sizeof(value)) == sizeof(value));
		assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
		if ((end.tv_sec - start.tv_sec) * 1000000000L +
		    end.tv_nsec - start.tv_nsec > 500000)
			++writer->slow;
	}
	return NULL;
}

/* Race the read filter against each zero-to-one transition, as QEMU does. */
static void
test_contention(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	struct writer writer = { .fd = fd };
	const struct timespec timeout = { 0, 0 };
	uint64_t value = 1;
	pthread_t thread;
	int ack[2], n;

	alarm(30);
	assert(pipe(ack) == 0);
	writer.ack = ack[0];
	assert(pthread_create(&thread, NULL, send_notifications, &writer) == 0);
	for (int i = 0; i < ROUNDS; ++i) {
		assert(write(ack[1], &value, sizeof(value)) == sizeof(value));
		do {
			n = ppoll(&pfd, 1, &timeout, NULL);
		} while (n == 0);
		assert(n == 1 && pfd.revents == POLLIN);
		assert(read(fd, &value, sizeof(value)) == sizeof(value));
		assert(value == 1);
	}
	assert(pthread_join(thread, NULL) == 0);
	alarm(0);
	assert(close(ack[0]) == 0 && close(ack[1]) == 0);
	printf("notify: %u/%d writes over 500 us\n", writer.slow, ROUNDS);
}

int
main(void)
{
	struct nvmm_ctl_notify notify;
	struct kevent ev;
	struct timespec timeout = { 0, 0 };
	uint64_t value = 1, buffer[64];
	int fd, kq;
	void *bad;

	if (nvmm_init() == -1 ||
	    nvmm_ctl(NVMM_CTL_NOTIFY_CREATE, &notify, sizeof(notify)) == -1)
		err(1, "notify create");
	assert(write(notify.fd, &value, 4) == -1 && errno == EINVAL);
	assert(read(notify.fd, &value, 4) == -1 && errno == EINVAL);
	value = UINT64_MAX - 1;
	assert(write(notify.fd, &value, 8) == 8);
	value = 1;
	assert(write(notify.fd, &value, 8) == -1 && errno == EAGAIN);
	assert(read(notify.fd, buffer, 8) == 8 && buffer[0] == UINT64_MAX - 1);
	assert((fcntl(notify.fd, F_GETFD) & FD_CLOEXEC) != 0);
	assert((fcntl(notify.fd, F_GETFL) & O_NONBLOCK) != 0);
	fd = dup(notify.fd);
	assert(fd >= 0 && close(notify.fd) == 0);
	kq = kqueue();
	assert(kq >= 0);
	EV_SET(&ev, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
	assert(kevent(kq, &ev, 1, NULL, 0, NULL) == 0);
	assert(read(fd, buffer, sizeof(buffer)) == -1 && errno == EAGAIN);
	/* Copyout can fail after the counter has been consumed. */
	bad = mmap(NULL, sizeof(value), PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	assert(bad != MAP_FAILED);
	assert(write(fd, &value, sizeof(value)) == 8);
	assert(kevent(kq, NULL, 0, &ev, 1, &timeout) == 1);
	assert(read(fd, bad, sizeof(value)) == -1 && errno == EFAULT);
	assert(munmap(bad, sizeof(value)) == 0);
	assert(read(fd, buffer, sizeof(buffer)) == -1 && errno == EAGAIN);
	assert(kevent(kq, NULL, 0, &ev, 1, &timeout) == 0);
	for (int i = 0; i < 3; ++i)
		assert(write(fd, &value, sizeof(value)) == 8);
	assert(kevent(kq, NULL, 0, &ev, 1, &timeout) == 1);
	assert(read(fd, buffer, sizeof(buffer)) == 8 && buffer[0] == 3);
	assert(kevent(kq, NULL, 0, &ev, 1, &timeout) == 0);
	assert(close(kq) == 0);
	test_contention(fd);
	assert(close(fd) == 0);
	puts("PASS notify");
	return 0;
}
