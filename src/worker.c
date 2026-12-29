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

#ifdef HAVE_CONFIG_H
#	include <config.h>
#endif

#include <src/pmmpthread.h>
#include <src/globals.h>
#include "worker.h"
#include "queue.h"

#	include <Zend/zend_hrtime.h>
#	define pmmpthread_hrtime() zend_hrtime()

//only a hint, the queue itself is always checked under the monitor
#ifdef HAVE_VALGRIND
#	include <valgrind/drd.h>
#	define PMMPTHREAD_HINT_INIT(p) DRD_IGNORE_VAR(*(p))
#	define PMMPTHREAD_HINT_DESTROY(p) DRD_STOP_IGNORING_VAR(*(p))
#else
#	define PMMPTHREAD_HINT_INIT(p) ((void) 0)
#	define PMMPTHREAD_HINT_DESTROY(p) ((void) 0)
#endif
#ifdef _MSC_VER
#	define PMMPTHREAD_HINT_LOAD(p) (*(volatile zend_bool*) (p))
#	define PMMPTHREAD_HINT_STORE(p, v) (*(volatile zend_bool*) (p) = (v))
#else
#	include <sched.h>
#	define PMMPTHREAD_HINT_LOAD(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#	define PMMPTHREAD_HINT_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#endif

//waking a sleeping worker costs the submitter a syscall, often more than running a small task. So while tasks keep
//arriving soon after a worker runs out, it stays awake a while first. 0 disables it, see pmmpthread.worker_spin_us
uint64_t pmmpthread_worker_spin_max_ns = 0;
#define PMMPTHREAD_WORKER_SPIN_SEED_NS 20000

struct _pmmpthread_worker_data_t {
	pmmpthread_monitor_t   	*monitor;
	pmmpthread_queue queue;
	pmmpthread_queue gc;
	pmmpthread_queue_item_t *running;
	zend_ulong tasks_collected;
	pmmpthread_queue collecting; //tasks the creator is running collectors on, see pmmpthread_worker_collect_tasks()
	zend_bool in_collect;
	zend_bool pending; //PMMPTHREAD_HINT_* only
	zend_bool sleeping;
	zend_bool spin_pays; //set by the last submitter, see pmmpthread_worker_submitted()
	uint64_t idle_since;
	uint64_t spin_ns;
};

pmmpthread_worker_data_t* pmmpthread_worker_data_alloc(pmmpthread_monitor_t *monitor) {
	pmmpthread_worker_data_t *stack =
		(pmmpthread_worker_data_t*) ecalloc(1, sizeof(pmmpthread_worker_data_t));
	stack->spin_ns = MIN(PMMPTHREAD_WORKER_SPIN_SEED_NS, pmmpthread_worker_spin_max_ns);
	PMMPTHREAD_HINT_INIT(&stack->pending);

	stack->monitor = monitor;

	return stack;
}

zend_long pmmpthread_worker_task_queue_size(pmmpthread_worker_data_t *worker_data) {
	zend_long size = 0;

	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		size = worker_data->queue.size;
		pmmpthread_monitor_unlock(worker_data->monitor);
	}
	return size;
}

void pmmpthread_worker_data_free(pmmpthread_worker_data_t *worker_data) {
	pmmpthread_monitor_t *monitor = worker_data->monitor;

	if (pmmpthread_monitor_lock(monitor)) {
		pmmpthread_queue_clean(&worker_data->queue);
		pmmpthread_queue_clean(&worker_data->gc);
		pmmpthread_queue_clean(&worker_data->collecting);

		//we should never be freeing worker_data for a worker with active tasks
		ZEND_ASSERT(worker_data->running == NULL);

		PMMPTHREAD_HINT_DESTROY(&worker_data->pending);
		efree(worker_data);

		pmmpthread_monitor_unlock(monitor);
	}
}

//spinning only pays off while waking workers would eat over half of the submitting thread's time.
//Otherwise it just burns a core per worker to shave a few microseconds off each task's latency.
static void pmmpthread_worker_submitted(pmmpthread_worker_data_t *worker_data, zend_bool notify) {
	uint64_t now = pmmpthread_hrtime();
	uint64_t gap = MIN(now - PMMPTHREAD_ZG(submit_last), pmmpthread_worker_spin_max_ns);

	PMMPTHREAD_ZG(submit_last) = now;
	PMMPTHREAD_ZG(submit_gap) = PMMPTHREAD_ZG(submit_gap) - PMMPTHREAD_ZG(submit_gap) / 8 + gap / 8;
	worker_data->spin_pays = 2 * PMMPTHREAD_ZG(wake_cost) > PMMPTHREAD_ZG(submit_gap);

	if (notify && worker_data->sleeping) {
		pmmpthread_monitor_notify(worker_data->monitor);
		uint64_t cost = pmmpthread_hrtime() - now;
		PMMPTHREAD_ZG(wake_cost) = PMMPTHREAD_ZG(wake_cost) == 0 ? cost : PMMPTHREAD_ZG(wake_cost) - PMMPTHREAD_ZG(wake_cost) / 8 + cost / 8;
	}
}

zend_long pmmpthread_worker_add_task(pmmpthread_worker_data_t *worker_data, zval *value) {
	zend_long size = 0;

	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		//allow submitting tasks before the worker starts, but not after it exits
		if (worker_data->monitor->state & (PMMPTHREAD_MONITOR_ERROR | PMMPTHREAD_MONITOR_AWAIT_JOIN | PMMPTHREAD_MONITOR_JOINED)) {
			pmmpthread_monitor_unlock(worker_data->monitor);
			return -1;
		}
		size = worker_data->queue.size;
		pmmpthread_queue_push_new(&worker_data->queue, value);
		PMMPTHREAD_HINT_STORE(&worker_data->pending, 1);
		if (pmmpthread_worker_spin_max_ns > 0) {
			pmmpthread_worker_submitted(worker_data, size == 0);
		} else if (!size && worker_data->sleeping) {
			pmmpthread_monitor_notify(worker_data->monitor);
		}
		size = worker_data->queue.size;
		pmmpthread_monitor_unlock(worker_data->monitor);
	} else {
		size = -1;
	}

	return size;
}

void pmmpthread_worker_add_garbage(pmmpthread_worker_data_t *worker_data, pmmpthread_queue* done_tasks_cache, zval* work_zval) {
	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		pmmpthread_queue_push(&worker_data->gc, worker_data->running);
		worker_data->running = NULL;
		pmmpthread_monitor_notify(worker_data->monitor); //in case the main thread is waiting for a task
		pmmpthread_monitor_unlock(worker_data->monitor);
		pmmpthread_queue_push_move(done_tasks_cache, work_zval);
	} else {
		ZEND_ASSERT(0);
	}
}

zend_long pmmpthread_worker_dequeue_task(pmmpthread_worker_data_t *worker_data, zval *value) {
	zend_long size = 0;

	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		//as counterintuitive as this looks, it is in fact expected behaviour :(
		size = pmmpthread_queue_shift(&worker_data->queue, value, PMMPTHREAD_STACK_FREE);
		if (worker_data->queue.head == NULL) {
			PMMPTHREAD_HINT_STORE(&worker_data->pending, 0);
		}
		pmmpthread_monitor_unlock(worker_data->monitor);
	}

	return size;
}

zend_long pmmpthread_worker_collect_tasks(pmmpthread_worker_data_t *worker_data, pmmpthread_call_t *call, pmmpthread_worker_collect_function_t collect) {
	zend_long size = 0;
	zend_long tasks_collected = 0;
	pmmpthread_queue *done = &worker_data->collecting;

	if (!pmmpthread_monitor_lock(worker_data->monitor)) {
		return 0;
	}
	if (worker_data->in_collect || worker_data->gc.head == NULL) {
		//either called from a collector (collecting here too would mess up the order the worker frees its connections in)
		//or nothing finished yet
		size = (worker_data->queue.size + worker_data->gc.size + done->size) + (worker_data->running != NULL ? 1 : 0);
		pmmpthread_monitor_unlock(worker_data->monitor);
		return size;
	}
	//the worker would block on its monitor while we run collectors and free tasks, so do that without it
	*done = worker_data->gc;
	memset(&worker_data->gc, 0, sizeof(pmmpthread_queue));
	worker_data->in_collect = 1;
	pmmpthread_monitor_unlock(worker_data->monitor);

	zend_bool is_default_collector = (collect == pmmpthread_worker_collect_function && call != NULL && call->fcc.function_handler == PMMPTHREAD_G(worker_default_collector));

	while (done->head) {
		zend_object *task_obj = Z_OBJ(done->head->value);
		if (is_default_collector) {
			//if this queue holds the only reference on the creator thread and there is no destructor,
			//we only need to sync if the task references nested ThreadSafe objects
			if (GC_REFCOUNT(task_obj) == 1 && task_obj->ce->destructor == NULL) {
				pmmpthread_store_sync_discarded(task_obj);
			} else {
				pmmpthread_store_full_sync_local_properties(task_obj);
			}
		} else {
			pmmpthread_store_full_sync_local_properties(task_obj);
			if (!collect(call, &done->head->value)) {
				break;
			}
		}
		pmmpthread_queue_shift(done, NULL, PMMPTHREAD_STACK_FREE);
		tasks_collected++;
	}

	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		if (done->head) {
			//uncollected tasks go back in front of the ones finished meanwhile
			done->tail->next = worker_data->gc.head;
			if (worker_data->gc.head) {
				worker_data->gc.head->prev = done->tail;
			} else {
				worker_data->gc.tail = done->tail;
			}
			worker_data->gc.head = done->head;
			worker_data->gc.size += done->size;
			memset(done, 0, sizeof(pmmpthread_queue));
		}
		worker_data->in_collect = 0;
		if (tasks_collected > 0) {
			worker_data->tasks_collected += tasks_collected;
			pmmpthread_monitor_state_store(worker_data->monitor, worker_data->monitor->state | PMMPTHREAD_MONITOR_COLLECT_GARBAGE);
			PMMPTHREAD_HINT_STORE(&worker_data->pending, 1);
			if (worker_data->sleeping) {
				pmmpthread_monitor_notify(worker_data->monitor);
			}
		}

		size = (worker_data->queue.size + worker_data->gc.size) + (worker_data->running != NULL ? 1 : 0);

		pmmpthread_monitor_unlock(worker_data->monitor);
	}

	return size;
}

/* {{{ makes the properties of finished tasks available to the creator. Tasks take their own monitors while syncing,
	which their users may hold while waiting for ours, so they're synced without it */
void pmmpthread_worker_sync_collectable_tasks(pmmpthread_worker_data_t* worker_data) {
	zval *tasks = NULL;
	zend_long count = 0;

	if (!pmmpthread_monitor_lock(worker_data->monitor)) {
		return;
	}
	if (worker_data->gc.size + worker_data->collecting.size > 0) {
		tasks = safe_emalloc(worker_data->gc.size + worker_data->collecting.size, sizeof(zval), 0);
		for (pmmpthread_queue_item_t* item = worker_data->gc.head; item != NULL; item = item->next) {
			ZVAL_COPY(&tasks[count++], &item->value);
		}
		for (pmmpthread_queue_item_t* item = worker_data->collecting.head; item != NULL; item = item->next) {
			ZVAL_COPY(&tasks[count++], &item->value);
		}
	}
	pmmpthread_monitor_unlock(worker_data->monitor);

	for (zend_long i = 0; i < count; i++) {
		pmmpthread_store_full_sync_local_properties(Z_OBJ(tasks[i]));
		zval_ptr_dtor(&tasks[i]);
	}
	if (tasks != NULL) {
		efree(tasks);
	}
} /* }}} */

static void pmmpthread_worker_spin(pmmpthread_worker_data_t *worker_data, uint64_t deadline) {
	do {
		for (int i = 0; i < 32; i++) {
			if (PMMPTHREAD_HINT_LOAD(&worker_data->pending)) {
				return;
			}
			PMMPTHREAD_CPU_RELAX();
		}
		//don't hold up other threads when there are fewer cores than busy threads
#ifdef PHP_WIN32
		SwitchToThread();
#else
		sched_yield();
#endif
	} while (pmmpthread_hrtime() < deadline);
}

//spin about as long as tasks have recently taken to arrive, but only while that saves wakeups
static void pmmpthread_worker_adapt_spin(pmmpthread_worker_data_t *worker_data, uint64_t idle) {
	uint64_t max = pmmpthread_worker_spin_max_ns;

	if (idle <= worker_data->spin_ns) {
		//caught it while spinning; drift towards the gaps we actually see
		worker_data->spin_ns = MAX(2 * idle, worker_data->spin_ns - worker_data->spin_ns / 8);
	} else if (idle < max) {
		//slept, but spinning a bit longer would have saved the wakeup
		worker_data->spin_ns = 2 * idle;
	} else {
		//spinning wouldn't have helped
		worker_data->spin_ns /= 2;
	}
	worker_data->spin_ns = MIN(worker_data->spin_ns, max);
}

pmmpthread_monitor_state_t pmmpthread_worker_next_task(pmmpthread_worker_data_t *worker_data, pmmpthread_queue* done_tasks_cache, zval *value) {
	pmmpthread_monitor_t *monitor = worker_data->monitor;
	pmmpthread_monitor_state_t state = PMMPTHREAD_MONITOR_JOINED;

	if (pmmpthread_monitor_lock(monitor)) {
		while (1) {
			if (monitor->state & PMMPTHREAD_MONITOR_COLLECT_GARBAGE) {
				zend_long collected = worker_data->tasks_collected;

				worker_data->tasks_collected = 0;
				pmmpthread_monitor_state_store(monitor, monitor->state & ~PMMPTHREAD_MONITOR_COLLECT_GARBAGE);
				pmmpthread_monitor_notify(monitor);
				//releasing a task takes its monitor, which its users may hold while calling into this worker
				pmmpthread_monitor_unlock(monitor);
				while (collected-- > 0) {
					pmmpthread_queue_shift(done_tasks_cache, NULL, PMMPTHREAD_STACK_FREE);
				}
				if (!pmmpthread_monitor_lock(monitor)) {
					return PMMPTHREAD_MONITOR_JOINED;
				}
				continue;
			}
			if (worker_data->queue.head) {
				if (worker_data->idle_since != 0) {
					pmmpthread_worker_adapt_spin(worker_data, pmmpthread_hrtime() - worker_data->idle_since);
					worker_data->idle_since = 0;
				}
				//this is allocated on the creator thread's ZMM, so we can't free it
				worker_data->running = worker_data->queue.head;
				pmmpthread_queue_shift(&worker_data->queue, value, PMMPTHREAD_STACK_NOTHING);
				if (worker_data->queue.head == NULL) {
					PMMPTHREAD_HINT_STORE(&worker_data->pending, 0);
				}
				state = PMMPTHREAD_MONITOR_RUNNING;
				break;
			}
			if (monitor->state & PMMPTHREAD_MONITOR_JOINED) {
				break;
			}
			if (worker_data->idle_since == 0 && pmmpthread_worker_spin_max_ns > 0) {
				worker_data->idle_since = pmmpthread_hrtime();
				if (worker_data->spin_ns > 0 && worker_data->spin_pays) {
					pmmpthread_monitor_unlock(monitor);
					pmmpthread_worker_spin(worker_data, worker_data->idle_since + worker_data->spin_ns);
					if (!pmmpthread_monitor_lock(monitor)) {
						return PMMPTHREAD_MONITOR_JOINED;
					}
					continue;
				}
			}
			worker_data->sleeping = 1;
			pmmpthread_monitor_wait(monitor, 0);
			worker_data->sleeping = 0;
		}
		pmmpthread_monitor_unlock(monitor);
	}

	return state;
}

zend_get_gc_buffer* pmmpthread_worker_get_gc_extra(pmmpthread_worker_data_t* worker_data) {
	zend_get_gc_buffer* buffer = zend_get_gc_buffer_create();
	if (pmmpthread_monitor_lock(worker_data->monitor)) {
		pmmpthread_queue_item_t* item = NULL;

		item = worker_data->queue.head;
		while (item != NULL) {
			zend_get_gc_buffer_add_zval(buffer, &item->value);
			item = item->next;
		}

		if (worker_data->running != NULL) {
			zend_get_gc_buffer_add_zval(buffer, &worker_data->running->value);
		}

		item = worker_data->gc.head;
		while (item != NULL) {
			zend_get_gc_buffer_add_zval(buffer, &item->value);
			item = item->next;
		}

		item = worker_data->collecting.head;
		while (item != NULL) {
			zend_get_gc_buffer_add_zval(buffer, &item->value);
			item = item->next;
		}

		pmmpthread_monitor_unlock(worker_data->monitor);
	}

	return buffer;
}

/* {{{ */
zend_bool pmmpthread_worker_collect_function(pmmpthread_call_t* call, zval* collectable) {
	zval param, result;
	zend_bool remove = 0;

	//a by-reference collector would turn the queued task into a reference, so it gets a copy
	ZVAL_COPY(&param, collectable);
	ZVAL_UNDEF(&result);

	call->fci.retval = &result;
	call->fci.params = &param;
	call->fci.param_count = 1;

	if (zend_call_function(&call->fci, &call->fcc) == SUCCESS && Z_TYPE(result) != IS_UNDEF) {
		remove = zend_is_true(&result);
		zval_ptr_dtor(&result);
	}
	zval_ptr_dtor(&param);

	return remove;
} /* }}} */
