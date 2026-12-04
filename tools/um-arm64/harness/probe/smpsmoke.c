// SPDX-License-Identifier: GPL-2.0
/* Init for the diskless SMP smoke test: run a thread on every guest CPU. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

static void *worker(void *arg)
{
	int wanted = *(const int *)arg;
	unsigned int actual;
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(wanted, &mask);
	if (pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask) ||
	    syscall(SYS_getcpu, &actual, NULL, NULL) || actual != (unsigned int)wanted) {
		fprintf(stderr, "Could not run a guest thread on CPU %d\n", wanted);
		return NULL;
	}
	return arg;
}

int main(void)
{
	pthread_t threads[CPU_SETSIZE];
	int ids[CPU_SETSIZE];
	int count = 0, cpu, i;
	cpu_set_t mask;
	void *result;

	if (sched_getaffinity(0, sizeof(mask), &mask)) {
		perror("sched_getaffinity");
		return EXIT_FAILURE;
	}
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &mask))
			continue;
		ids[count] = cpu;
		if (pthread_create(&threads[count], NULL, worker, &ids[count])) {
			fprintf(stderr, "Could not start a guest thread for CPU %d\n", cpu);
			return EXIT_FAILURE;
		}
		count++;
	}
	for (i = 0; i < count; i++) {
		if (pthread_join(threads[i], &result) || result != &ids[i])
			return EXIT_FAILURE;
	}

	printf("UML_SMP_SMOKE_OK cpus=%d\n", count);
	fflush(stdout);
	/* Let the harness stop our UML process; returning as PID 1 panics. */
	if (getpid() == 1)
		for (;;)
			pause();
	return EXIT_SUCCESS;
}
