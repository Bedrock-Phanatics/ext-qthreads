/*
  +----------------------------------------------------------------------+
  | pmmpthread                                                             |
  +----------------------------------------------------------------------+
  | Copyright (c) Joe Watkins 2015                                       |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,      |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | http://www.php.net/license/3_01.txt                                  |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Author: Joe Watkins <krakjoe@php.net>                                |
  +----------------------------------------------------------------------+
 */

#include <src/pmmpthread.h>
#include <src/monitor.h>
#ifndef _WIN32
#	include <time.h>
#endif

#if (defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)) && defined(CLOCK_MONOTONIC)
#	define PMMPTHREAD_HAVE_MONOTONIC_COND 1
#endif

TSRM_TLS pmmpthread_monitor_held_t pmmpthread_monitor_held TSRM_TLS_MODEL_ATTR = {0};

static pthread_mutexattr_t pmmpthread_recursive_mutexattr;
static pthread_condattr_t pmmpthread_condattr;
static zend_bool pmmpthread_monitor_attrs_ready = 0;
#ifdef PMMPTHREAD_HAVE_MONOTONIC_COND
static zend_bool pmmpthread_cond_monotonic = 0;
#endif

void pmmpthread_monitor_startup(void) {
	if (pmmpthread_monitor_attrs_ready) {
		return;
	}
	pthread_mutexattr_init(&pmmpthread_recursive_mutexattr);
#if defined(PTHREAD_MUTEX_RECURSIVE) || defined(__FreeBSD__)
	pthread_mutexattr_settype(&pmmpthread_recursive_mutexattr, PTHREAD_MUTEX_RECURSIVE);
#else
	pthread_mutexattr_settype(&pmmpthread_recursive_mutexattr, PTHREAD_MUTEX_RECURSIVE_NP);
#endif
	pthread_condattr_init(&pmmpthread_condattr);
#ifdef PMMPTHREAD_HAVE_MONOTONIC_COND
	if (pthread_condattr_setclock(&pmmpthread_condattr, CLOCK_MONOTONIC) == 0) {
		pmmpthread_cond_monotonic = 1;
	}
#endif
	pmmpthread_monitor_attrs_ready = 1;
}

void pmmpthread_monitor_shutdown(void) {
	if (!pmmpthread_monitor_attrs_ready) {
		return;
	}
	pthread_mutexattr_destroy(&pmmpthread_recursive_mutexattr);
	pthread_condattr_destroy(&pmmpthread_condattr);
	pmmpthread_monitor_attrs_ready = 0;
#ifdef PMMPTHREAD_HAVE_MONOTONIC_COND
	pmmpthread_cond_monotonic = 0;
#endif
}

int pmmpthread_cond_init(pthread_cond_t *cond) {
	return pthread_cond_init(cond, pmmpthread_monitor_attrs_ready ? &pmmpthread_condattr : NULL);
}

int pmmpthread_deadline(struct timespec *spec, zend_long timeout_us) {
#ifdef PMMPTHREAD_HAVE_MONOTONIC_COND
	if (pmmpthread_cond_monotonic) {
		if (clock_gettime(CLOCK_MONOTONIC, spec) != 0) {
			return -1;
		}
		zend_long nsec = spec->tv_nsec + (timeout_us % 1000000) * 1000;
		spec->tv_sec += (timeout_us / 1000000) + (nsec / 1000000000L);
		spec->tv_nsec = nsec % 1000000000L;
		return 0;
	}
#endif
	struct timeval now;
	if (gettimeofday(&now, NULL) != 0) {
		return -1;
	}
	zend_long usec = now.tv_usec + (timeout_us % 1000000);
	spec->tv_sec = (time_t) now.tv_sec + (timeout_us / 1000000) + (usec / 1000000);
	spec->tv_nsec = (usec % 1000000) * 1000;
	return 0;
}

void pmmpthread_monitor_unwind(uint32_t depth) {
	while (pmmpthread_monitor_held.depth > depth) {
		if (--pmmpthread_monitor_held.depth < PMMPTHREAD_MONITOR_HELD_MAX) {
			pmmpthread_monitor_t* m = pmmpthread_monitor_held.monitors[pmmpthread_monitor_held.depth];
			if (m != NULL) {
				pthread_mutex_unlock(&m->mutex);
			}
		}
	}
}

zend_result pmmpthread_monitor_init(pmmpthread_monitor_t* m) {
	m->state = 0;
#ifdef HAVE_VALGRIND
	DRD_IGNORE_VAR(m->state);
#endif

	if (pthread_mutex_init(&m->mutex, &pmmpthread_recursive_mutexattr) != 0) {
#ifdef HAVE_VALGRIND
		DRD_STOP_IGNORING_VAR(m->state);
#endif
		return FAILURE;
	}

	if (pmmpthread_cond_init(&m->cond) != 0) {
		pthread_mutex_destroy(&m->mutex);
#ifdef HAVE_VALGRIND
		DRD_STOP_IGNORING_VAR(m->state);
#endif
		return FAILURE;
	}

	return SUCCESS;
}

void pmmpthread_monitor_destroy(pmmpthread_monitor_t* m) {
	//still locked if a fatal error interrupted this thread under it, and unwinding it later would touch freed memory
	for (uint32_t i = MIN(pmmpthread_monitor_held.depth, PMMPTHREAD_MONITOR_HELD_MAX); i-- > 0;) {
		if (pmmpthread_monitor_held.monitors[i] == m) {
			pmmpthread_monitor_held.monitors[i] = NULL;
			pthread_mutex_unlock(&m->mutex);
		}
	}
#ifdef HAVE_VALGRIND
	DRD_STOP_IGNORING_VAR(m->state);
#endif
	pthread_mutex_destroy(&m->mutex);
	pthread_cond_destroy(&m->cond);
}

int pmmpthread_monitor_wait(pmmpthread_monitor_t *m, zend_long timeout) {
	struct timespec spec;

	if (timeout == 0) {
		return pthread_cond_wait(&m->cond, &m->mutex);
	}
	if (timeout < 0) {
		return -1;
	}
	if (pmmpthread_deadline(&spec, timeout) != 0) {
		return -1;
	}

	return pthread_cond_timedwait(&m->cond, &m->mutex, &spec);
}

void pmmpthread_monitor_wait_until(pmmpthread_monitor_t *m, pmmpthread_monitor_state_t state) {
	if (pmmpthread_monitor_lock(m)) {
		while (!(m->state & state)) {
			if (pmmpthread_monitor_wait(m, 0) != 0) {
				break;
			}
		}
		pmmpthread_monitor_unlock(m);
	}
}

void pmmpthread_monitor_add(pmmpthread_monitor_t *m, pmmpthread_monitor_state_t state) {
	if (pmmpthread_monitor_lock(m)) {
		pmmpthread_monitor_state_store(m, m->state | state);
		pmmpthread_monitor_notify(m);
		pmmpthread_monitor_unlock(m);
	}
}

void pmmpthread_monitor_remove(pmmpthread_monitor_t *m, pmmpthread_monitor_state_t state) {
	if (pmmpthread_monitor_lock(m)) {
		pmmpthread_monitor_state_store(m, m->state & ~state);
		pmmpthread_monitor_notify(m);
		pmmpthread_monitor_unlock(m);
	}
}
