/*
  +----------------------------------------------------------------------+
  | pmmpthread                                                             |
  +----------------------------------------------------------------------+
  | Copyright (c) Joe Watkins 2012 - 2015                                |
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
#include <src/object.h>
#include <src/copy.h>
#include <src/store.h>
#include <src/globals.h>
#include <src/prepare.h>
#include <src/store_types.h>
#include <src/thread.h>
#include <Zend/zend_ast.h>
#include <Zend/zend_enum.h>

#define PMMPTHREAD_STORAGE_EMPTY {0, 0, 0, 0, NULL}

/* {{{ */
static zend_always_inline zend_result pmmpthread_store_save_zval(pmmpthread_ident_t* source, zval* zstorage, zval* write);
static void pmmpthread_store_restore_zval_ex(zval* unstore, zval* zstorage, zend_bool* may_be_locally_cached);
static void pmmpthread_store_restore_zval(zval* unstore, zval* zstorage); /* }}} */
static void pmmpthread_store_storage_dtor(zval* element);

/* {{{ */
static inline void pmmpthread_store_invalidate_bounds(pmmpthread_store_t* store) {
	store->first = HT_INVALID_IDX;
	store->last = HT_INVALID_IDX;
} /* }}} */

/* {{{ */
void pmmpthread_store_init(pmmpthread_store_t* store) {
	store->modcount = 0;
	zend_hash_init(
		&store->hash, 8, NULL,
		(dtor_func_t)pmmpthread_store_storage_dtor, 1);
	pmmpthread_store_invalidate_bounds(store);
} /* }}} */

/* {{{ */
void pmmpthread_store_destroy(pmmpthread_store_t* store) {
	zend_hash_destroy(&store->hash);
} /* }}} */

/* {{{ Prepares local property table to cache items.
We may use integer keys, so the ht must be explicitly initialized to avoid zend allocating it as packed, which will cause assert failures. */
static void pmmpthread_store_init_local_properties(zend_object* object) {
	zend_std_get_properties_ex(object);
	if (HT_FLAGS(object->properties) & HASH_FLAG_UNINITIALIZED) {
		zend_hash_real_init_mixed(object->properties);
	}
} /* }}} */

void pmmpthread_store_sync_local_properties_slow(zend_object* object) { /* {{{ */
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;
	zend_ulong idx;
	zend_string *name;
	zval *val;
	pmmpthread_storage *ts_val;
	zend_bool remove;

	if (threaded->std.properties) {
		ZEND_HASH_FOREACH_KEY_VAL(threaded->std.properties, idx, name, val) {
			if (!name) {
				ts_val = TRY_PMMPTHREAD_STORAGE_PTR_P(zend_hash_index_find(&ts_obj->props.hash, idx));
			} else {
				ts_val = TRY_PMMPTHREAD_STORAGE_PTR_P(zend_hash_find(&ts_obj->props.hash, name));
			}

			remove = 1;
			if (ts_val) {
				ZVAL_DEINDIRECT(val);
				if (ts_val->type == STORE_TYPE_THREADSAFE_OBJECT && IS_THREADSAFE_CLASS_INSTANCE(val)) {
					pmmpthread_zend_object_t* shared = ((pmmpthread_zend_object_storage_t*)ts_val)->object;
					pmmpthread_zend_object_t* local = PMMPTHREAD_FETCH_FROM(Z_OBJ_P(val));

					if (
						shared == local || //same object
						(pmmpthread_globals_object_valid(shared) && shared->ts_obj == local->ts_obj) //connection to a valid foreign object
					) {
						remove = 0;
					}
				} else if (ts_val->type == STORE_TYPE_CLOSURE && IS_CLOSURE_OBJECT(val)) {
					zend_closure* shared = ((pmmpthread_closure_storage_t*)ts_val)->closure;
					zend_closure* local = (zend_closure*)Z_OBJ_P(val);
					if (shared == local) {
						remove = 0;
					}
#if HAVE_PMMPTHREAD_EXT_SOCKETS_SUPPORT
				} else if (ts_val->type == STORE_TYPE_SOCKET && IS_EXT_SOCKETS_OBJECT(val)) {
					pmmpthread_socket_storage_t* shared = (pmmpthread_socket_storage_t*)ts_val;
					php_socket* local = Z_SOCKET_P(val);
					if (shared->bsd_socket == local->bsd_socket) {
						remove = 0;
					}
#endif
				} else if (ts_val->type == STORE_TYPE_STRING_PTR && Z_TYPE_P(val) == IS_STRING) {
					pmmpthread_string_storage_t* string = (pmmpthread_string_storage_t*)ts_val;
					if (string->owner.ls == TSRMLS_CACHE && string->string == Z_STR_P(val)) {
						//local caching of this by other threads is probably fine too, but fully caching it would probably
						//require bytewise comparison, which isn't gonna be very performant
						//it should be sufficient to only persist the owner thread's ref, since that's where copies will be
						//made from anyway.
						remove = 0;
					}
				}
			}

			if (remove) {
				if (!name) {
					zend_hash_index_del(threaded->std.properties, idx);
				}
				else {
					zend_hash_del(threaded->std.properties, name);
				}
			}
		} ZEND_HASH_FOREACH_END();
		HT_FLAGS(threaded->std.properties) &= ~HASH_FLAG_HAS_EMPTY_IND;
	}
	threaded->local_props_modcount = ts_obj->props.modcount;
} /* }}} */

static inline zend_bool pmmpthread_store_retain_in_local_cache(zval* val) {
	return IS_THREADSAFE_CLASS_INSTANCE(val)
		|| IS_CLOSURE_OBJECT(val)
		|| IS_EXT_SOCKETS_OBJECT(val)
		|| (Z_TYPE_P(val) == IS_STRING && !(GC_FLAGS(Z_STR_P(val)) & IS_STR_PERMANENT));
}

static inline zend_bool pmmpthread_store_valid_local_cache_item(zval* val) {
	//zend_std_get_properties_ex() may add IS_INDIRECT zvals to point to the linear property table
	//we don't want that, because they aren't used by pmmpthread and are always uninitialized
	return Z_TYPE_P(val) != IS_INDIRECT;
}

/* {{{ */
static inline zend_bool pmmpthread_store_storage_is_cacheable(zval* zstorage) {
	if (zstorage == NULL) {
		return 0;
	}
	if (Z_TYPE_P(zstorage) == IS_STRING) {
		//only persisted non-permanent strings benefit from local caching; permanent ones restore in one pointer copy
		return !(GC_FLAGS(Z_STR_P(zstorage)) & IS_STR_PERMANENT);
	}
	pmmpthread_storage* storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
	return storage && (storage->type == STORE_TYPE_THREADSAFE_OBJECT || storage->type == STORE_TYPE_CLOSURE || storage->type == STORE_TYPE_SOCKET || storage->type == STORE_TYPE_STRING_PTR);
} /* }}} */

static inline zend_bool pmmpthread_store_storage_is_local_owned(zval* zstorage) {
	pmmpthread_storage* storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
	return storage != NULL && (storage->type == STORE_TYPE_STRING_PTR || storage->type == STORE_TYPE_CLOSURE);
}

/* {{{ */
static inline zend_bool pmmpthread_store_storage_is_pmmpthread_obj(zval* zstorage) {
	pmmpthread_storage* storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
	return storage != NULL && (storage->type == STORE_TYPE_THREADSAFE_OBJECT);
} /* }}} */

/* {{{ Syncs all the cacheable properties from TS storage into local cache */
void pmmpthread_store_full_sync_local_properties(zend_object *object) {
	pmmpthread_zend_object_t* threaded = PMMPTHREAD_FETCH_FROM(object);

	//queued values belong to whoever pops them, not the local cache
	if (GC_IS_RECURSIVE(&threaded->std) || PMMPTHREAD_IS_QUEUE(threaded)) {
		return;
	}

	if (!pmmpthread_monitor_lock(&threaded->ts_obj->monitor)) {
		return;
	}
	GC_PROTECT_RECURSION(&threaded->std);

	pmmpthread_store_sync_local_properties(object); //remove any outdated cache elements

	pmmpthread_object_t* ts_obj = threaded->ts_obj;

	if (zend_hash_num_elements(&ts_obj->props.hash) > 0) {
		zend_long idx;
		zend_string* name;
		zval* zstorage;

		ZEND_HASH_FOREACH_KEY_VAL(&ts_obj->props.hash, idx, name, zstorage) {
			zval* cached = NULL;
			zval pzval;

			//we just synced local cache, so if something is already here, it doesn't need to be modified
			if (threaded->std.properties != NULL) {
				if (!name) {
					cached = zend_hash_index_find(threaded->std.properties, idx);
				} else {
					cached = zend_hash_find(threaded->std.properties, name);
				}
				if (cached && pmmpthread_store_valid_local_cache_item(cached)) {
					if (pmmpthread_store_storage_is_pmmpthread_obj(zstorage)) {
						pmmpthread_store_full_sync_local_properties(Z_OBJ_P(cached));
					}
					continue;
				}
			}
			if (pmmpthread_store_storage_is_cacheable(zstorage)) {
				pmmpthread_store_restore_zval(&pzval, zstorage);

				if (pmmpthread_store_storage_is_pmmpthread_obj(zstorage)) {
					pmmpthread_store_full_sync_local_properties(Z_OBJ(pzval));
				}

				if (threaded->std.properties == NULL) {
					pmmpthread_store_init_local_properties(&threaded->std);
				}

				if (!name) {
					if (!zend_hash_index_update(threaded->std.properties, idx, &pzval)) {
						zval_ptr_dtor(&pzval);
					}
				} else {
					/* we can't use zend_hash_update() here - the string from store.props must not be returned to user code */
					if (!zend_hash_str_update(threaded->std.properties, ZSTR_VAL(name), ZSTR_LEN(name), &pzval))
						zval_ptr_dtor(&pzval);
				}
			}
		} ZEND_HASH_FOREACH_END();
	}

	pmmpthread_monitor_unlock(&threaded->ts_obj->monitor);

	if (threaded->worker_data != NULL) {
		pmmpthread_worker_sync_collectable_tasks(threaded->worker_data);
	}

	GC_UNPROTECT_RECURSION(&threaded->std);
} /* }}} */

/* {{{ For a last-ref object about to be freed (e.g. default-collected Worker task with no destructor),
	skip allocating std.properties and copying strings/closures unless nested ThreadSafe objects exist */
void pmmpthread_store_sync_discarded(zend_object *object) {
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);

	if (PMMPTHREAD_IS_QUEUE(threaded)) {
		return;
	}
	if (threaded->worker_data != NULL) {
		pmmpthread_store_full_sync_local_properties(object);
		return;
	}
	if (!pmmpthread_monitor_lock(&threaded->ts_obj->monitor)) {
		return;
	}
	zend_bool has_ts_obj = 0;
	if (zend_hash_num_elements(&threaded->ts_obj->props.hash) > 0) {
		zval *zstorage;
		ZEND_HASH_FOREACH_VAL(&threaded->ts_obj->props.hash, zstorage) {
			if (pmmpthread_store_storage_is_pmmpthread_obj(zstorage)) {
				has_ts_obj = 1;
				break;
			}
		} ZEND_HASH_FOREACH_END();
	}
	pmmpthread_monitor_unlock(&threaded->ts_obj->monitor);

	if (has_ts_obj) {
		pmmpthread_store_full_sync_local_properties(object);
	}
} /* }}} */

/* {{{ */
static inline void _pmmpthread_store_bump_modcount_nolock(pmmpthread_zend_object_t *threaded) {
	if (threaded->local_props_modcount == threaded->ts_obj->props.modcount) {
		/* It's possible we may have caused a modification via a connection whose property table was not in sync. This is OK
		 * for writes, because these cases usually cause destruction of outdated caches anyway, but we have to avoid
		 * incorrectly marking the local table as in-sync.
		 */
		threaded->local_props_modcount++;
	}
	threaded->ts_obj->props.modcount++;
} /* }}} */

static inline zend_bool pmmpthread_store_coerce(zval *key, zval *member) {
	zend_ulong hval;

	switch (Z_TYPE_P(key)) {
		case IS_STRING:
			if (ZEND_HANDLE_NUMERIC(Z_STR_P(key), hval)) {
				ZVAL_LONG(member, hval);
				return 0;
			}
		case IS_LONG:
			ZVAL_ZVAL(member, key, 0, 0);
			return 0;

		default:
			ZVAL_STR(member, zval_get_string(key));
			return 1;
	}
}

/* {{{ */
static int pmmpthread_store_delete_ex(zend_object *object, zval *member) {
	int result = FAILURE;
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval *existing;
		if (Z_TYPE_P(member) == IS_LONG) {
			existing = zend_hash_index_find(&ts_obj->props.hash, Z_LVAL_P(member));
			if (existing != NULL) {
				zend_bool was_cacheable = pmmpthread_store_storage_is_cacheable(existing);
				result = zend_hash_index_del(&ts_obj->props.hash, Z_LVAL_P(member));
				if (result == SUCCESS && was_cacheable) {
					_pmmpthread_store_bump_modcount_nolock(threaded);
				}
				pmmpthread_store_invalidate_bounds(&ts_obj->props);
			}
		} else {
			existing = zend_hash_find(&ts_obj->props.hash, Z_STR_P(member));
			if (existing != NULL) {
				zend_bool was_cacheable = pmmpthread_store_storage_is_cacheable(existing);
				result = zend_hash_del(&ts_obj->props.hash, Z_STR_P(member));
				if (result == SUCCESS && was_cacheable) {
					_pmmpthread_store_bump_modcount_nolock(threaded);
				}
				pmmpthread_store_invalidate_bounds(&ts_obj->props);
			}
		}

		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}

	if (result == SUCCESS && threaded->std.properties) {
		if (Z_TYPE_P(member) == IS_LONG) {
			zend_hash_index_del(threaded->std.properties, Z_LVAL_P(member));
		} else {
			zend_hash_del(threaded->std.properties, Z_STR_P(member));
		}
	}

	return result;
}

int pmmpthread_store_delete(zend_object *object, zval *key) {
	zval member;
	zend_bool coerced = pmmpthread_store_coerce(key, &member);
	int result = pmmpthread_store_delete_ex(object, &member);
	if (coerced) {
		zval_ptr_dtor(&member);
	}
	return result;
}

int pmmpthread_store_delete_prop(zend_object *object, zend_string *key) {
	zval member;
	ZVAL_STR(&member, key);
	return pmmpthread_store_delete_ex(object, &member);
}
/* }}} */

/* {{{ */
static zend_bool pmmpthread_store_isset_ex(zend_object *object, zval *member, int has_set_exists) {
	zend_bool isset = 0;
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval *zstorage;

		if (Z_TYPE_P(member) == IS_LONG) {
			zstorage = zend_hash_index_find(&ts_obj->props.hash, Z_LVAL_P(member));
		} else {
			zstorage = zend_hash_find(&ts_obj->props.hash, Z_STR_P(member));
		}

		if (zstorage) {
			isset = 1;
			if (has_set_exists == ZEND_PROPERTY_NOT_EMPTY) {
				switch (Z_TYPE_P(zstorage)) {
					case IS_NULL:
					case IS_FALSE:
						isset = 0;
						break;
					case IS_LONG:
						if (Z_LVAL_P(zstorage) == 0) {
							isset = 0;
						}
						break;
					case IS_DOUBLE:
						if (Z_DVAL_P(zstorage) == 0.0) {
							isset = 0;
						}
						break;
					case IS_STRING:
						if (Z_STRLEN_P(zstorage) == 0 || (Z_STRLEN_P(zstorage) == 1 && Z_STRVAL_P(zstorage)[0] == '0')) {
							isset = 0;
						}
						break;
					case IS_ARRAY:
						if (zend_hash_num_elements(Z_ARRVAL_P(zstorage)) == 0) {
							isset = 0;
						}
						break;
					case IS_PTR: {
						pmmpthread_storage* storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
						if (storage->type == STORE_TYPE_STRING_PTR) {
							pmmpthread_string_storage_t* string = (pmmpthread_string_storage_t*)storage;
							if (ZSTR_LEN(string->string) == 0 || (ZSTR_LEN(string->string) == 1 && ZSTR_VAL(string->string)[0] == '0')) {
								isset = 0;
							}
						}
					} break;
					default:
						break;
				}
			} else if (has_set_exists == ZEND_PROPERTY_ISSET) {
				if (Z_TYPE_P(zstorage) == IS_NULL) {
					isset = 0;
				}
			} else if (has_set_exists != ZEND_PROPERTY_EXISTS) {
				ZEND_ASSERT(0);
			}
		}
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}

	return isset;
}

zend_bool pmmpthread_store_isset(zend_object *object, zval *key, int has_set_exists) {
	zval member;
	zend_bool coerced = pmmpthread_store_coerce(key, &member);
	zend_bool isset = pmmpthread_store_isset_ex(object, &member, has_set_exists);
	if (coerced) {
		zval_ptr_dtor(&member);
	}
	return isset;
}

zend_bool pmmpthread_store_isset_prop(zend_object *object, zend_string *key, int has_set_exists) {
	zval member;
	ZVAL_STR(&member, key);
	return pmmpthread_store_isset_ex(object, &member, has_set_exists);
} /* }}} */

static inline void pmmpthread_store_update_local_property(zend_object* object, zval* key, zval* value) {
	if (pmmpthread_store_retain_in_local_cache(value)) {
		pmmpthread_store_init_local_properties(object);
		if (Z_TYPE_P(key) == IS_LONG) {
			zend_hash_index_update(object->properties, Z_LVAL_P(key), value);
		} else {
			zend_string* str_key = Z_STR_P(key);
			if ((GC_FLAGS(str_key) & (IS_STR_PERSISTENT|IS_STR_INTERNED)) == IS_STR_PERSISTENT) {
				//refcounted persistent string from pmmpthread_store - we can't use it directly
				//if a bucket with this key already exists, it'll be reused
				zend_hash_str_update(object->properties, Z_STRVAL_P(key), Z_STRLEN_P(key), value);
			} else {
				//any other interned or emalloc'd strings should be safe to use directly here
				zend_hash_update(object->properties, str_key, value);
			}
		}
		Z_TRY_ADDREF_P(value);
	}
}

static inline zend_bool pmmpthread_store_add_new_shared_property(pmmpthread_object_t* ts_obj, zval* key, zval* zstorage) {
	if (Z_TYPE_P(key) == IS_LONG) {
		return zend_hash_index_add_new(&ts_obj->props.hash, Z_LVAL_P(key), zstorage) != NULL ? SUCCESS : FAILURE;
	}
	zend_string* str_key = Z_STR_P(key);
	if (GC_FLAGS(str_key) & IS_STR_PERMANENT) {
		return zend_hash_add_new(&ts_obj->props.hash, str_key, zstorage) != NULL ? SUCCESS : FAILURE;
	}
	return zend_hash_str_add_new(&ts_obj->props.hash, ZSTR_VAL(str_key), ZSTR_LEN(str_key), zstorage) != NULL ? SUCCESS : FAILURE;
}

/* {{{ */
static int pmmpthread_store_read_ex(zend_object *object, zval *member, int type, zval *read) {
	int result = FAILURE;
	zval *property = NULL;
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		if (threaded->std.properties) {
			pmmpthread_store_sync_local_properties(object);

			if (zend_hash_num_elements(threaded->std.properties) > 0) {
				/* check if there's still a ref in local cache after sync - this ensures ref reuse for ThreadSafe and Closure objects */
				if (Z_TYPE_P(member) == IS_LONG) {
					property = zend_hash_index_find(threaded->std.properties, Z_LVAL_P(member));
				} else {
					property = zend_hash_find(threaded->std.properties, Z_STR_P(member));
				}

				if (property && pmmpthread_store_valid_local_cache_item(property)) {
					pmmpthread_monitor_unlock(&ts_obj->monitor);
					ZVAL_COPY(read, property);
					return SUCCESS;
				}
			}
		}

		zval *zstorage;

		if (Z_TYPE_P(member) == IS_LONG) {
			zstorage = zend_hash_index_find(&ts_obj->props.hash, Z_LVAL_P(member));
		} else {
			zstorage = zend_hash_find(&ts_obj->props.hash, Z_STR_P(member));
		}

		pmmpthread_storage *serialized = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
		/* strictly only reads are supported */
		if ((serialized == NULL || serialized->type != STORE_TYPE_THREADSAFE_OBJECT) && type != BP_VAR_R && type != BP_VAR_IS) {
			zend_throw_error(zend_ce_error, "Indirect modification of non-ThreadSafe members of %s is not supported", ZSTR_VAL(object->ce->name));
			result = FAILURE;
		} else if (zstorage != NULL) {
			pmmpthread_store_restore_zval(read, zstorage);
			result = SUCCESS;
		}
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}

	if (result != SUCCESS) {
		ZVAL_UNDEF(read);
	} else if (pmmpthread_store_retain_in_local_cache(read)) {
		pmmpthread_store_update_local_property(&threaded->std, member, read);
	}

	return result;
}

int pmmpthread_store_read(zend_object *object, zval *key, int type, zval *read) {
	zval member;
	zend_bool coerced = pmmpthread_store_coerce(key, &member);
	int result = pmmpthread_store_read_ex(object, &member, type, read);
	if (coerced) {
		zval_ptr_dtor(&member);
	}
	return result;
}

int pmmpthread_store_read_prop(zend_object *object, zend_string *key, int type, zval *read) {
	zval member;
	ZVAL_STR(&member, key);
	return pmmpthread_store_read_ex(object, &member, type, read);
} /* }}} */

/* {{{ Copies strings (as needed) for use in thread-safe object tables */
static zend_string* pmmpthread_store_save_string(zend_string* string) {
	zend_string* result;
	if (GC_FLAGS(string) & IS_STR_PERMANENT) { //interned by OPcache, or provided by builtin class
		result = string;
	}
	else {
		result = zend_string_init(ZSTR_VAL(string), ZSTR_LEN(string), 1);
	}

	return result;
} /* }}} */

static zend_string* pmmpthread_store_restore_string(zend_string* string) {
	zend_string* result;
	if (GC_FLAGS(string) & IS_STR_PERMANENT) {
		/* string from OPcache or internal class */
		result = string;
	} else {
		result = zend_string_init(ZSTR_VAL(string), ZSTR_LEN(string), 0);
	}
	return result;
}

/* {{{ */
static int pmmpthread_store_write_ex(zend_object *object, zval *key, zval *write, zend_bool coerce_array_to_threaded, zend_bool coerce_key) {
	int result = FAILURE;
	zval vol, member, zstorage;
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;
	zend_bool coerced_key = 0;
	zend_bool coerced_array = 0;
	zend_bool deferred_string = 0;

	if (Z_TYPE_P(write) == IS_ARRAY && coerce_array_to_threaded == PMMPTHREAD_STORE_COERCE_ARRAY) {
		/* coerce arrays into threaded objects */
		object_init_ex(&vol, pmmpthread_ce_array);
		if (pmmpthread_store_from_array(Z_OBJ(vol), write) == FAILURE) {
			zval_ptr_dtor(&vol);
			return FAILURE;
		}
		coerced_array = 1;
		write = &vol;
	}

	if (key != NULL && Z_TYPE_P(write) == IS_STRING && !(GC_FLAGS(Z_STR_P(write)) & IS_STR_PERMANENT)) {
		//defer allocation so an existing STORE_TYPE_STRING_PTR slot can be reused in place under the lock
		deferred_string = 1;
	} else if (pmmpthread_store_save_zval(&threaded->owner, &zstorage, write) != SUCCESS) {
		if (coerced_array) {
			zval_ptr_dtor(&vol);
		}
		return FAILURE;
	}

	zend_bool was_cacheable = 0;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		if (!key) {
			zend_ulong next = zend_hash_next_free_element(&ts_obj->props.hash);
			if (next == ZEND_LONG_MIN) next = 0;
			ZVAL_LONG(&member, next);

			result = zend_hash_index_add_new(&ts_obj->props.hash, next, &zstorage) != NULL ? SUCCESS : FAILURE;
			if (result == SUCCESS) {
				if (pmmpthread_store_storage_is_local_owned(&zstorage)) {
					threaded->has_local_owned_props = 1;
				}
				if (ts_obj->props.first != HT_INVALID_IDX && ts_obj->props.first != 0) {
					HashPosition start = 0;
					if (zend_hash_get_current_data_ex(&ts_obj->props.hash, &start) != NULL) {
						pmmpthread_store_invalidate_bounds(&ts_obj->props);
					}
				}
				if (ts_obj->props.last != HT_INVALID_IDX) {
					if (zend_hash_move_forward_ex(&ts_obj->props.hash, &ts_obj->props.last) == FAILURE) {
						ZEND_ASSERT(0);
					}
				}
			}
		} else {
			if (coerce_key) {
				coerced_key = pmmpthread_store_coerce(key, &member);
			} else {
				ZVAL_COPY_VALUE(&member, key);
			}

			zval *existing = (Z_TYPE(member) == IS_LONG)
				? zend_hash_index_find(&ts_obj->props.hash, Z_LVAL(member))
				: zend_hash_find(&ts_obj->props.hash, Z_STR(member));

			if (deferred_string) {
				pmmpthread_storage *existing_storage = TRY_PMMPTHREAD_STORAGE_PTR_P(existing);
				if (existing_storage != NULL && existing_storage->type == STORE_TYPE_STRING_PTR) {
					pmmpthread_string_storage_t *str_storage = (pmmpthread_string_storage_t*) existing_storage;
					was_cacheable = 1;
					str_storage->owner = threaded->owner;
					str_storage->string = Z_STR_P(write);
					threaded->has_local_owned_props = 1;
					result = SUCCESS;
				} else if (pmmpthread_store_save_zval(&threaded->owner, &zstorage, write) == SUCCESS) {
					deferred_string = 0;
				}
			}

			if (!deferred_string) {
				if (existing != NULL) {
					was_cacheable = pmmpthread_store_storage_is_cacheable(existing);
					pmmpthread_store_storage_dtor(existing);
					ZVAL_COPY_VALUE(existing, &zstorage);
					result = SUCCESS;
				} else {
					result = pmmpthread_store_add_new_shared_property(ts_obj, &member, &zstorage);
				}
				if (result == SUCCESS && pmmpthread_store_storage_is_local_owned(&zstorage)) {
					threaded->has_local_owned_props = 1;
				}
			}

			if (result == SUCCESS && was_cacheable) {
				_pmmpthread_store_bump_modcount_nolock(threaded);
			}
			pmmpthread_store_invalidate_bounds(&ts_obj->props);
		}

		//this isn't necessary for any specific property write, but since we don't have any other way to clean up local
		//cached ThreadSafe references that are dead, we have to take the opportunity
		pmmpthread_store_sync_local_properties(object);

		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}

	if (result != SUCCESS) {
		if (!deferred_string) {
			pmmpthread_store_storage_dtor(&zstorage);
		}
	} else if (pmmpthread_store_retain_in_local_cache(write)) {
		pmmpthread_store_update_local_property(&threaded->std, &member, write);
	} else if (was_cacheable && threaded->std.properties != NULL) {
		//overwriting a cached entry with a non-cacheable value (scalar or permanent string) must evict the stale cache
		if (Z_TYPE(member) == IS_LONG) {
			zend_hash_index_del(threaded->std.properties, Z_LVAL(member));
		} else {
			zend_hash_del(threaded->std.properties, Z_STR(member));
		}
	}

	if (coerced_key) {
		zval_ptr_dtor(&member);
	}
	if (coerced_array) {
		zval_ptr_dtor(&vol);
	}

	return result;
}

int pmmpthread_store_write(zend_object *object, zval *key, zval *write, zend_bool coerce_array_to_threaded) {
	return pmmpthread_store_write_ex(object, key, write, coerce_array_to_threaded, 1);
}

int pmmpthread_store_write_prop(zend_object *object, zend_string *key, zval *write) {
	zval member;
	//defined property names are a bounded set, so interning them permanently avoids malloc/free per new object when opcache is off
	if (!(GC_FLAGS(key) & IS_STR_PERMANENT)) {
		zend_string *perm = pmmpthread_globals_add_interned_string(key);
		if (perm != NULL) {
			key = perm;
		}
	}
	ZVAL_STR(&member, key);
	return pmmpthread_store_write_ex(object, &member, write, PMMPTHREAD_STORE_NO_COERCE_ARRAY, 0);
}

/* {{{ writes a default property onto a brand-new unshared object without locking */
int pmmpthread_store_write_default(zend_object *object, zend_string *interned_key, zval *write) {
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	zval zstorage;

	if (pmmpthread_store_save_zval(&threaded->owner, &zstorage, write) != SUCCESS) {
		return FAILURE;
	}
	if (!zend_hash_update(&threaded->ts_obj->props.hash, interned_key, &zstorage)) {
		pmmpthread_store_storage_dtor(&zstorage);
		return FAILURE;
	}
	if (pmmpthread_store_storage_is_local_owned(&zstorage)) {
		threaded->has_local_owned_props = 1;
	}
	if (pmmpthread_store_retain_in_local_cache(write)) {
		zval member;
		ZVAL_INTERNED_STR(&member, interned_key);
		pmmpthread_store_update_local_property(&threaded->std, &member, write);
	}
	return SUCCESS;
} /* }}} */

/* {{{ */
int pmmpthread_store_count(zend_object *object, zend_long *count) {
	pmmpthread_object_t* ts_obj = PMMPTHREAD_FETCH_TS_FROM(object);

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		(*count) = zend_hash_num_elements(&ts_obj->props.hash);
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	} else (*count) = 0L;

	return SUCCESS;
} /* }}} */

/* {{{ */
int pmmpthread_store_shift(zend_object *object, zval *member) {
	pmmpthread_zend_object_t* threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval *zstorage;
		HashPosition position = ts_obj->props.first;

		if (position == HT_INVALID_IDX) {
			zend_hash_internal_pointer_reset_ex(&ts_obj->props.hash, &position);
		}
		if ((zstorage = zend_hash_get_current_data_ex(&ts_obj->props.hash, &position))) {
			zend_string *str_key;
			zend_ulong num_key;
			int key_type = zend_hash_get_current_key_ex(&ts_obj->props.hash, &str_key, &num_key, &position);

			if (zend_hash_num_elements(&ts_obj->props.hash) == 1) { //we're about to delete the last element
				pmmpthread_store_invalidate_bounds(&ts_obj->props);
			} else {
				zend_hash_move_forward_ex(&ts_obj->props.hash, &position);
				ts_obj->props.first = position;
			}

			zend_bool may_be_locally_cached;

			pmmpthread_store_restore_zval_ex(member, zstorage, &may_be_locally_cached);
			if (key_type == HASH_KEY_IS_LONG) {
				if (threaded->std.properties) {
					zend_hash_index_del(threaded->std.properties, num_key);
				}
				zend_hash_index_del(&ts_obj->props.hash, num_key);
			} else {
				if (threaded->std.properties) {
					zend_hash_del(threaded->std.properties, str_key);
				}
				zend_hash_del(&ts_obj->props.hash, str_key);
			}

			if (may_be_locally_cached) {
				_pmmpthread_store_bump_modcount_nolock(threaded);
			}
			//TODO: maybe we should be syncing local properties here?
		} else ZVAL_NULL(member);
		pmmpthread_monitor_unlock(&ts_obj->monitor);

		return SUCCESS;
	}

	return FAILURE;
} /* }}} */

/* {{{ */
int pmmpthread_store_chunk(zend_object *object, zend_long size, zend_bool preserve, zval *chunk) {
	pmmpthread_zend_object_t* threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (size <= 0) {
		array_init(chunk);
		return SUCCESS;
	}

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval *zstorage;

		HashPosition position = ts_obj->props.first;
		if (position == HT_INVALID_IDX) {
			zend_hash_internal_pointer_reset_ex(&ts_obj->props.hash, &position);
		}
		array_init(chunk);
		zend_bool stale_local_cache = 0;
		while(((zend_long)zend_hash_num_elements(Z_ARRVAL_P(chunk)) < size) &&
			(zstorage = zend_hash_get_current_data_ex(&ts_obj->props.hash, &position))) {

			zval key, zv;

			zend_hash_get_current_key_zval_ex(&ts_obj->props.hash, &key, &position);

			if (zend_hash_num_elements(&ts_obj->props.hash) == 1) { //we're about to delete the last element
				pmmpthread_store_invalidate_bounds(&ts_obj->props);
			} else {
				zend_hash_move_forward_ex(&ts_obj->props.hash, &position);
				ts_obj->props.first = position;
			}

			zend_bool may_be_locally_cached;
			pmmpthread_store_restore_zval_ex(&zv, zstorage, &may_be_locally_cached);
			if (!stale_local_cache) {
				stale_local_cache = may_be_locally_cached;
			}
			if (Z_TYPE(key) == IS_LONG) {
				zend_hash_index_update(
					Z_ARRVAL_P(chunk), Z_LVAL(key), &zv);
				zend_hash_index_del(&ts_obj->props.hash, Z_LVAL(key));
				if (threaded->std.properties) {
					zend_hash_index_del(threaded->std.properties, Z_LVAL(key));
				}
			} else {
				/* we can't use zend_hash_update() here - the string from store.props must not be returned to user code */
				zend_hash_str_update(
					Z_ARRVAL_P(chunk), Z_STRVAL(key), Z_STRLEN(key), &zv);
				zend_hash_del(&ts_obj->props.hash, Z_STR(key));
				if (threaded->std.properties) {
					zend_hash_del(threaded->std.properties, Z_STR(key));
				}
				zend_string_release(Z_STR(key));
			}
		}
		if (stale_local_cache) {
			_pmmpthread_store_bump_modcount_nolock(threaded);
		}
		//TODO: sync local properties?
		pmmpthread_monitor_unlock(&ts_obj->monitor);

		return SUCCESS;
	}

	return FAILURE;
} /* }}} */

/* {{{ */
int pmmpthread_store_pop(zend_object *object, zval *member) {
	pmmpthread_zend_object_t* threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval key;
		zval *zstorage;
		HashPosition position = ts_obj->props.last;

		if (position == HT_INVALID_IDX) {
			zend_hash_internal_pointer_end_ex(&ts_obj->props.hash, &position);
		}
		if ((zstorage = zend_hash_get_current_data_ex(&ts_obj->props.hash, &position))) {
			zend_hash_get_current_key_zval_ex(&ts_obj->props.hash, &key, &position);

			if (zend_hash_num_elements(&ts_obj->props.hash) == 1) { //we're about to delete the last element
				pmmpthread_store_invalidate_bounds(&ts_obj->props);
			} else {
				zend_hash_move_backwards_ex(&ts_obj->props.hash, &position);
				ts_obj->props.last = position;
			}

			zend_bool may_be_locally_cached;
			pmmpthread_store_restore_zval_ex(member, zstorage, &may_be_locally_cached);

			if (Z_TYPE(key) == IS_LONG) {
				zend_hash_index_del(
					&ts_obj->props.hash, Z_LVAL(key));
				if (threaded->std.properties) {
					zend_hash_index_del(threaded->std.properties, Z_LVAL(key));
				}
			} else {
				zend_hash_del(
					&ts_obj->props.hash, Z_STR(key));
				if (threaded->std.properties) {
					zend_hash_del(threaded->std.properties, Z_STR(key));
				}
				zend_string_release(Z_STR(key));
			}
			if (may_be_locally_cached) {
				_pmmpthread_store_bump_modcount_nolock(threaded);
			}
			//TODO: sync local properties?
		} else ZVAL_NULL(member);

		pmmpthread_monitor_unlock(&ts_obj->monitor);

		return SUCCESS;
	}

   return FAILURE;
} /* }}} */

/* {{{ */
void pmmpthread_store_tohash(zend_object *object, HashTable *hash) {
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;

	pmmpthread_store_init_local_properties(&threaded->std);

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zend_string *name = NULL;
		zend_ulong idx;
		zval *zstorage;
		zend_bool changed = 0;

		pmmpthread_store_sync_local_properties(object);


		ZEND_HASH_FOREACH_KEY_VAL(&ts_obj->props.hash, idx, name, zstorage) {
			zval *cached;
			zval pzval;

			//we just synced local cache, so if something is already here, it doesn't need to be modified
			if (hash == threaded->std.properties) {
				if (!name) {
					cached = zend_hash_index_find(threaded->std.properties, idx);
				} else {
					cached = zend_hash_find(threaded->std.properties, name);
				}
				if (cached && pmmpthread_store_valid_local_cache_item(cached)) {
					continue;
				}
			} else {
				if (!name) {
					cached = zend_hash_index_find(threaded->std.properties, idx);
					if (cached && pmmpthread_store_valid_local_cache_item(cached)) {
						zend_hash_index_update(hash, idx, cached);
						Z_TRY_ADDREF_P(cached);
						continue;
					}
				} else {
					cached = zend_hash_find(threaded->std.properties, name);
					if (cached && pmmpthread_store_valid_local_cache_item(cached)) {
						/* we can't use zend_hash_update() here - the string from store.props must not be returned to user code */
						zend_hash_str_update(hash, ZSTR_VAL(name), ZSTR_LEN(name), cached);
						Z_TRY_ADDREF_P(cached);
						continue;
					}
				}
			}

			pmmpthread_store_restore_zval(&pzval, zstorage);

			if (!name) {
				if (!zend_hash_index_update(hash, idx, &pzval)) {
					zval_ptr_dtor(&pzval);
				}
			} else {
				/* we can't use zend_hash_update() here - the string from store.props must not be returned to user code */
				if (!zend_hash_str_update(hash, ZSTR_VAL(name), ZSTR_LEN(name), &pzval))
					zval_ptr_dtor(&pzval);
			}
			changed = 1;
		} ZEND_HASH_FOREACH_END();

		for (int i = 0; i < object->ce->default_properties_count; i++) {
			zend_property_info* info = object->ce->properties_info_table[i];
			if (info == NULL || !PMMPTHREAD_OBJECT_PROPERTY(info)) {
				continue;
			}

			zval pzval;
			if (zend_hash_find(hash, info->name) == NULL) {
				//uninitialized typed property
				ZVAL_INDIRECT(&pzval, &object->properties_table[OBJ_PROP_TO_NUM(info->offset)]);
				zend_hash_update(hash, info->name, &pzval);
				HT_FLAGS(hash) |= HASH_FLAG_HAS_EMPTY_IND;
				changed = 1;
			}
		}

		if (changed && hash == threaded->std.properties) {
			//if this is the object's own properties table, we need to ensure that junk added here
			//doesn't get incorrectly treated as gospel
			threaded->local_props_modcount = ts_obj->props.modcount - 1;
		}

		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}
} /* }}} */

static void pmmpthread_store_persist_queue(pmmpthread_queue_object_t *queue);

/* {{{ */
void pmmpthread_store_persist_local_properties(zend_object* object) {
	pmmpthread_zend_object_t* threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_object_t* ts_obj = threaded->ts_obj;

	if (PMMPTHREAD_IS_QUEUE(threaded)) {
		pmmpthread_store_persist_queue((pmmpthread_queue_object_t*) ts_obj);
		return;
	}
	if (!threaded->has_local_owned_props) {
		return;
	}

	if (pthread_mutex_lock(&ts_obj->monitor.mutex) == 0) {
		zval *zstorage;
		ZEND_HASH_FOREACH_VAL(&ts_obj->props.hash, zstorage) {
			pmmpthread_storage* storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);

			if (storage != NULL && storage->type == STORE_TYPE_STRING_PTR) {
				pmmpthread_string_storage_t* string = (pmmpthread_string_storage_t*)storage;
				if (string->owner.ls == TSRMLS_CACHE) {
					//we can't guarantee this string will continue to be available once we stop referencing it on this thread,
					//so we must create a persistent copy now

					zend_string* persistent_string = pmmpthread_store_save_string(string->string);
					pmmpthread_store_storage_dtor(zstorage);

					ZVAL_STR(zstorage, persistent_string);
				}
			} else if (storage != NULL && storage->type == STORE_TYPE_CLOSURE) {
				pmmpthread_closure_storage_t* closure = (pmmpthread_closure_storage_t*)storage;
				if (closure->owner.ls == TSRMLS_CACHE) {
					//the closure dies with this connection's cache
					closure->closure = NULL;
					closure->this_obj = NULL;
				}
			}
		} ZEND_HASH_FOREACH_END();
		threaded->has_local_owned_props = 0;

		pthread_mutex_unlock(&ts_obj->monitor.mutex);
	}
} /* }}} */

static zend_bool pmmpthread_closure_thread_safe(zend_closure* closure) {
	if (
		!Z_ISUNDEF(closure->this_ptr) &&
		!(Z_TYPE(closure->this_ptr) == IS_OBJECT && instanceof_function(Z_OBJCE(closure->this_ptr), pmmpthread_ce_thread_safe))
	) {
		//closures must be unbound or static when assigned, because they won't be bound when restored onto another thread
		//however, this is OK for thread-safe objects which we can copy
		zend_throw_error(
			pmmpthread_ce_nts_value_error,
			"Closures with non-thread-safe $this cannot be made thread-safe"
		);
		return 0;
	}

	zend_function* func = &closure->func;
	if (
		func->common.type == ZEND_USER_FUNCTION &&
		!(func->common.fn_flags & ZEND_ACC_FAKE_CLOSURE)
	) {
		HashTable* static_variables = ZEND_MAP_PTR_GET(func->op_array.static_variables_ptr);
		if (static_variables != NULL) {
			//TODO: we need to check for non-thread-safe objects and other variables here

			//copied closures must not have static variables or use-by-ref - their state may change in ways that
			//we can't control, potentially making them unsafe after assignment (e.g. a static variable assigned
			//an object)
			//fake closures (first-class callables) are allowed to have statics, since they directly refer to the
			//statics of the original function, so we can just treat them as if they are a classic callable.
			zend_op* opline = func->op_array.opcodes;
			zend_op* last = func->op_array.opcodes + func->op_array.last;
			for (; opline < last; opline++) {
				if (opline->opcode == ZEND_BIND_STATIC && opline->extended_value & ZEND_BIND_REF) {
					zend_throw_error(
						pmmpthread_ce_nts_value_error,
						"Closures with local static variables or use-by-reference cannot be made thread-safe"
					);
					return 0;
				}
			}
		}
	}

	return 1;

}
/* {{{ */
static pmmpthread_storage* pmmpthread_store_create(pmmpthread_ident_t* source, zval *unstore){
	pmmpthread_storage *result = NULL;

#define MAKE_STORAGE(enum_type, struct_type) \
	struct_type *storage = malloc(sizeof(struct_type)); \
	if (storage == NULL) { \
		break; \
	} \
	storage->common.type = enum_type; \
	result = (pmmpthread_storage*) storage; \

	switch(Z_TYPE_P(unstore)){
		case IS_STRING: {
			MAKE_STORAGE(STORE_TYPE_STRING_PTR, pmmpthread_string_storage_t);
			storage->owner = *source;
			storage->string = Z_STR_P(unstore);
		} break;

		case IS_OBJECT:
			if (Z_OBJCE_P(unstore)->ce_flags & ZEND_ACC_ENUM) {
				MAKE_STORAGE(STORE_TYPE_ENUM, pmmpthread_enum_storage_t);
				zval* zname = zend_enum_fetch_case_name(Z_OBJ_P(unstore));

				storage->class_name = pmmpthread_store_save_string(Z_OBJCE_P(unstore)->name);
				storage->member_name = pmmpthread_store_save_string(Z_STR_P(zname));
				break;
			}

			if (instanceof_function(Z_OBJCE_P(unstore), zend_ce_closure)) {
				zend_closure* closure = (zend_closure*)Z_OBJ_P(unstore);

				if (!pmmpthread_closure_thread_safe(closure)) {
					break;
				}

				MAKE_STORAGE(STORE_TYPE_CLOSURE, pmmpthread_closure_storage_t);
				//only valid while the owner's local cache holds it, see pmmpthread_store_persist_local_properties()
				if (Z_TYPE(closure->this_ptr) == IS_OBJECT) {
					pmmpthread_zend_object_t* this_object = PMMPTHREAD_FETCH_FROM(Z_OBJ(closure->this_ptr));
					storage->this_obj = this_object;
				} else {
					storage->this_obj = NULL;
				}
				storage->closure = closure;
				storage->owner = *source;
				pmmpthread_exports_publish();
				break;
			}

			if (instanceof_function(Z_OBJCE_P(unstore), pmmpthread_ce_thread_safe)) {
				pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(Z_OBJ_P(unstore));
				MAKE_STORAGE(STORE_TYPE_THREADSAFE_OBJECT, pmmpthread_zend_object_storage_t);
				storage->object = threaded;
				pmmpthread_exports_publish();
				break;
			}

#if HAVE_PMMPTHREAD_EXT_SOCKETS_SUPPORT
			if (instanceof_function(Z_OBJCE_P(unstore), socket_ce)) {
				php_socket *socket = Z_SOCKET_P(unstore);
				if (!Z_ISUNDEF(socket->zstream)) {
					break; // we can't handle these; resources can't be shared safely
				}
				if (!IS_INVALID_SOCKET(socket)) {
					//we still copy invalid sockets, for consistency with normal objects
					pmmpthread_globals_shared_socket_track(socket->bsd_socket);
				}

				MAKE_STORAGE(STORE_TYPE_SOCKET, pmmpthread_socket_storage_t);
				storage->bsd_socket = socket->bsd_socket;
				storage->type = socket->type;
				storage->error = socket->error;
				storage->blocking = socket->blocking;
				break;
			}
#endif

			/* fallthru to default, non-threaded, non-closure objects cannot be stored */
		default:
			break;
	}
#undef MAKE_STORAGE
	return result;
}
/* }}} */

/* {{{ */
static zend_always_inline zend_result pmmpthread_store_save_zval(pmmpthread_ident_t* source, zval *zstorage, zval *write) {
	zend_result result = FAILURE;
	switch (Z_TYPE_P(write)) {
		case IS_NULL:
		case IS_FALSE:
		case IS_TRUE:
		case IS_LONG:
		case IS_DOUBLE:
			ZVAL_COPY(zstorage, write);
			result = SUCCESS;
			break;
		case IS_STRING:
			//permanent strings can be used directly
			//non-permanent strings are handled differently
			if (GC_FLAGS(Z_STR_P(write)) & IS_STR_PERMANENT) {
				ZVAL_STR(zstorage, Z_STR_P(write));

				result = SUCCESS;
				break;
			}
		default: {
			pmmpthread_storage *storage = pmmpthread_store_create(source, write);
			if (storage != NULL) {
				ZVAL_PTR(zstorage, storage);
				result = SUCCESS;
			} else {
				result = FAILURE;
			}
		} break;
	}
	return result;
} /* }}} */

/* {{{ */
static int pmmpthread_store_convert(pmmpthread_storage *storage, zval *pzval){
	int result = SUCCESS;

	switch(storage->type) {
		case STORE_TYPE_STRING_PTR: {
			pmmpthread_string_storage_t* string = (pmmpthread_string_storage_t*)storage;

			if (string->owner.ls == TSRMLS_CACHE) {
				//this thread owns the string - we can use it directly
				ZVAL_STR_COPY(pzval, string->string);
			} else {
				//this thread does not own the string - create a copy
				ZVAL_STR(pzval, pmmpthread_store_restore_string(string->string));
			}
		} break;

		case STORE_TYPE_CLOSURE: {
			const pmmpthread_closure_storage_t* closure_data = (const pmmpthread_closure_storage_t* )storage;
			if (closure_data->closure == NULL) {
				zend_throw_exception_ex(
					pmmpthread_ce_connection_exception, 0,
					"pmmpthread detected an attempt to use a closure which has already been destroyed by the thread which stored it");
				result = FAILURE;
			} else {
				result = pmmpthread_copy_closure(&closure_data->owner, closure_data->closure, 0, pzval);
			}
		} break;

		case STORE_TYPE_THREADSAFE_OBJECT: {
			pmmpthread_zend_object_t* threaded = ((pmmpthread_zend_object_storage_t*)storage)->object;

			if (!pmmpthread_object_connect(threaded, pzval)) {
				zend_throw_exception_ex(
					pmmpthread_ce_connection_exception, 0,
					"pmmpthread detected an attempt to connect to an object which has already been destroyed");
				result = FAILURE;
			}
		} break;

#if HAVE_PMMPTHREAD_EXT_SOCKETS_SUPPORT
		case STORE_TYPE_SOCKET: {
			pmmpthread_socket_storage_t *stored_socket = (pmmpthread_socket_storage_t*)storage;

			object_init_ex(pzval, socket_ce);
			php_socket *socket = Z_SOCKET_P(pzval);
			socket->bsd_socket = stored_socket->bsd_socket;
			socket->type = stored_socket->type;
			socket->error = stored_socket->error;
			socket->blocking = stored_socket->blocking;
			result = SUCCESS;
		} break;
#endif
		case STORE_TYPE_ENUM: {
			pmmpthread_enum_storage_t* enum_data = (pmmpthread_enum_storage_t*)storage;

			zend_class_entry* enum_ce = zend_lookup_class(enum_data->class_name);

			result = pmmpthread_resolve_enum_reference(
				enum_ce,
				enum_data->class_name,
				enum_data->member_name,
				pzval
			);

			break;
		}
		default: ZEND_ASSERT(0);
	}

	if (result == FAILURE) {
		ZVAL_NULL(pzval);
	}

	return result;
}
/* }}} */

/* {{{ */
static void pmmpthread_store_restore_zval_ex(zval *unstore, zval *zstorage, zend_bool *may_be_locally_cached) {
	*may_be_locally_cached = pmmpthread_store_storage_is_cacheable(zstorage);
	switch (Z_TYPE_P(zstorage)) {
		case IS_NULL:
		case IS_FALSE:
		case IS_TRUE:
		case IS_LONG:
		case IS_DOUBLE:
			/* simple values are stored directly */
			ZVAL_COPY(unstore, zstorage);
			break;
		case IS_STRING:
			/* permanent interned string, or persisted string from a dead thread */
			ZVAL_STR(unstore, pmmpthread_store_restore_string(Z_STR_P(zstorage)));
			break;
		case IS_PTR:
			{
				/* thread-safe object */
				pmmpthread_storage *storage = (pmmpthread_storage *) Z_PTR_P(zstorage);
				pmmpthread_store_convert(storage, unstore);
			}
			break;
		default:
			ZEND_ASSERT(0);
	}
} /* }}} */

/* {{{ */
static void pmmpthread_store_restore_zval(zval *unstore, zval *zstorage) {
	zend_bool dummy;
	pmmpthread_store_restore_zval_ex(unstore, zstorage, &dummy);
} /* }}} */

/* {{{ */
static void pmmpthread_store_hard_copy_storage(zval *new_zstorage, zval *zstorage) {
	if (Z_TYPE_P(zstorage) == IS_PTR) {
		pmmpthread_storage *storage = (pmmpthread_storage *) Z_PTR_P(zstorage);
		if (storage->type == STORE_TYPE_STRING_PTR) {
			//hard-copy string ptrs here, since the destination object might not exist on the thread which owns the string
			//this means that the owning thread may not be aware that this new ref now exists and won't persist the string when it dies
			pmmpthread_string_storage_t* string = (pmmpthread_string_storage_t*)storage;
			ZVAL_STR(new_zstorage, pmmpthread_store_save_string(string->string));

		} else if (storage->type == STORE_TYPE_ENUM) {
			const pmmpthread_enum_storage_t* source = (const pmmpthread_enum_storage_t*)storage;
			pmmpthread_enum_storage_t* copy = pemalloc(sizeof(pmmpthread_enum_storage_t), 1);
			copy->common.type = STORE_TYPE_ENUM;
			copy->class_name = pmmpthread_store_save_string(source->class_name);
			copy->member_name = pmmpthread_store_save_string(source->member_name);
			ZVAL_PTR(new_zstorage, copy);
		} else {

#define CASE_STORAGE(enum_type, struct_type) \
				case enum_type: { \
					struct_type* copy = pemalloc(sizeof(struct_type), 1); \
					memcpy(copy, storage, sizeof(struct_type)); \
					ZVAL_PTR(new_zstorage, copy); \
				} break;

			switch (storage->type) {
				CASE_STORAGE(STORE_TYPE_CLOSURE, pmmpthread_closure_storage_t);
				CASE_STORAGE(STORE_TYPE_THREADSAFE_OBJECT, pmmpthread_zend_object_storage_t);
#if HAVE_PMMPTHREAD_EXT_SOCKETS_SUPPORT
				CASE_STORAGE(STORE_TYPE_SOCKET, pmmpthread_socket_storage_t);
#endif
				default: {
					ZEND_ASSERT(0);
					ZVAL_UNDEF(new_zstorage);
				} break;
			}
		}
#undef CASE_STORAGE
	} else if (Z_TYPE_P(zstorage) == IS_STRING) {
		ZVAL_STR(new_zstorage, pmmpthread_store_save_string(Z_STR_P(zstorage)));
	} else {
		ZEND_ASSERT(!Z_REFCOUNTED_P(zstorage));
		ZVAL_COPY(new_zstorage, zstorage);
	}
} /* }}} */

/* {{{ always the same order, otherwise A->merge(B) and B->merge(A) can deadlock */
static zend_bool pmmpthread_store_lock_pair(pmmpthread_object_t* a, pmmpthread_object_t* b) {
	if (a == b) {
		return pmmpthread_monitor_lock(&a->monitor);
	}
	pmmpthread_object_t* first = (uintptr_t) a < (uintptr_t) b ? a : b;
	pmmpthread_object_t* second = first == a ? b : a;

	if (!pmmpthread_monitor_lock(&first->monitor)) {
		return 0;
	}
	if (!pmmpthread_monitor_lock(&second->monitor)) {
		pmmpthread_monitor_unlock(&first->monitor);
		return 0;
	}
	return 1;
} /* }}} */

static void pmmpthread_store_unlock_pair(pmmpthread_object_t* a, pmmpthread_object_t* b) {
	if (a != b) {
		pmmpthread_monitor_unlock(&((uintptr_t) a < (uintptr_t) b ? b : a)->monitor);
	}
	pmmpthread_monitor_unlock(&((uintptr_t) a < (uintptr_t) b ? a : b)->monitor);
}

/* {{{ only grows empty tables, since most keys may already exist in a populated one */
static inline void pmmpthread_store_reserve(HashTable* ht, uint32_t count) {
	if (zend_hash_num_elements(ht) == 0 && count > ht->nTableSize) {
		zend_hash_extend(ht, count, HT_IS_PACKED(ht));
	}
} /* }}} */

/* {{{ */
static int pmmpthread_store_merge_hashtable(zend_object *destination, HashTable *table, zend_bool overwrite, zend_bool coerce_array_to_threaded, zend_bool is_array, zend_bool is_new) {
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(destination);
	pmmpthread_object_t *ts_obj = threaded->ts_obj;
	zval *pzval;
	zend_ulong idx;
	zend_string *name;
	zend_bool overwrote_cacheable = 0;

	pmmpthread_store_reserve(&ts_obj->props.hash, zend_hash_num_elements(table));

	ZEND_HASH_FOREACH_KEY_VAL(table, idx, name, pzval) {
		zval key, vol, zstorage;
		zval *val = pzval;
		zend_bool coerced_array = 0;

		while (Z_TYPE_P(val) == IS_INDIRECT) {
			val = Z_INDIRECT_P(val);
		}

		if (name) {
			zend_ulong hval;
			if (!is_array && ZEND_HANDLE_NUMERIC(name, hval)) {
				ZVAL_LONG(&key, hval);
			} else {
				ZVAL_STR(&key, name);
			}
		} else {
			ZVAL_LONG(&key, idx);
		}

		zval *existing = NULL;
		if (!is_new) {
			existing = (Z_TYPE(key) == IS_LONG)
				? zend_hash_index_find(&ts_obj->props.hash, Z_LVAL(key))
				: zend_hash_find(&ts_obj->props.hash, Z_STR(key));
			if (!overwrite && existing != NULL) {
				continue;
			}
		}

		if (Z_TYPE_P(val) == IS_ARRAY && coerce_array_to_threaded == PMMPTHREAD_STORE_COERCE_ARRAY) {
			object_init_ex(&vol, pmmpthread_ce_array);
			if (pmmpthread_store_from_array(Z_OBJ(vol), val) == FAILURE) {
				zval_ptr_dtor(&vol);
				break;
			}
			coerced_array = 1;
			val = &vol;
		}

		if (pmmpthread_store_save_zval(&threaded->owner, &zstorage, val) == FAILURE) {
			if (coerced_array) {
				zval_ptr_dtor(&vol);
			}
			if (!EG(exception)) {
				if (Z_TYPE(key) == IS_LONG) {
					zend_throw_error(
						pmmpthread_ce_nts_value_error,
						"Cannot merge non-thread-safe value of type %s (input key %zd) into %s",
						zend_zval_type_name(val),
						Z_LVAL(key),
						ZSTR_VAL(destination->ce->name)
					);
				} else {
					zend_throw_error(
						pmmpthread_ce_nts_value_error,
						"Cannot merge non-thread-safe value of type %s (input key \"%s\") into %s",
						zend_zval_type_name(val),
						Z_STRVAL(key),
						ZSTR_VAL(destination->ce->name)
					);
				}
			}
			break;
		}

		if (existing != NULL) {
			if (!overwrote_cacheable && pmmpthread_store_storage_is_cacheable(existing)) {
				overwrote_cacheable = 1;
			}
			pmmpthread_store_storage_dtor(existing);
			ZVAL_COPY_VALUE(existing, &zstorage);
		} else {
			if (pmmpthread_store_add_new_shared_property(ts_obj, &key, &zstorage) != SUCCESS) {
				pmmpthread_store_storage_dtor(&zstorage);
				if (coerced_array) {
					zval_ptr_dtor(&vol);
				}
				break;
			}
		}

		if (pmmpthread_store_storage_is_local_owned(&zstorage)) {
			threaded->has_local_owned_props = 1;
		}
		if (pmmpthread_store_retain_in_local_cache(val)) {
			pmmpthread_store_update_local_property(destination, &key, val);
		} else if (!is_new && destination->properties != NULL) {
			if (Z_TYPE(key) == IS_LONG) {
				zend_hash_index_del(destination->properties, Z_LVAL(key));
			} else {
				zend_hash_del(destination->properties, Z_STR(key));
			}
		}
		if (coerced_array) {
			zval_ptr_dtor(&vol);
		}
	} ZEND_HASH_FOREACH_END();

	if (!is_new) {
		if (overwrote_cacheable) {
			_pmmpthread_store_bump_modcount_nolock(threaded);
		}
		pmmpthread_store_invalidate_bounds(&ts_obj->props);
		pmmpthread_store_sync_local_properties(destination);
	}

	return EG(exception) ? FAILURE : SUCCESS;
}

int pmmpthread_store_from_array(zend_object *destination, zval *from) {
	return pmmpthread_store_merge_hashtable(destination, Z_ARRVAL_P(from), 1, PMMPTHREAD_STORE_COERCE_ARRAY, 1, 1);
}

int pmmpthread_store_merge(zend_object *destination, zval *from, zend_bool overwrite, zend_bool coerce_array_to_threaded) {
	if (Z_TYPE_P(from) != IS_ARRAY &&
		Z_TYPE_P(from) != IS_OBJECT) {
		return FAILURE;
	}

	switch (Z_TYPE_P(from)) {
		case IS_OBJECT: {
			if (instanceof_function(Z_OBJCE_P(from), pmmpthread_ce_array)) {
				pmmpthread_zend_object_t *dest_threaded = PMMPTHREAD_FETCH_FROM(destination);
				pmmpthread_object_t* threaded[2] = {dest_threaded->ts_obj, PMMPTHREAD_FETCH_TS_FROM(Z_OBJ_P(from))};

				if (threaded[0] == threaded[1]) {
					return SUCCESS;
				}

				if (pmmpthread_store_lock_pair(threaded[0], threaded[1])) {
					zval *storage;
					HashTable *tables[2] = {&threaded[0]->props.hash, &threaded[1]->props.hash};
					zval key;
					zend_ulong idx;
					zend_string *name;
					zend_bool overwrote_pmmpthread_object = 0;

					pmmpthread_store_reserve(tables[0], zend_hash_num_elements(tables[1]));

					ZEND_HASH_FOREACH_KEY_VAL(tables[1], idx, name, storage) {
						zval *existing;
						if (name) {
							ZVAL_STR(&key, name);
							existing = zend_hash_find(tables[0], name);
						} else {
							ZVAL_LONG(&key, idx);
							existing = zend_hash_index_find(tables[0], idx);
						}

						if (!overwrite && existing != NULL) {
							continue;
						}

						if (!overwrote_pmmpthread_object && pmmpthread_store_storage_is_cacheable(existing)) {
							overwrote_pmmpthread_object = 1;
						}

						zval new_zstorage, closure;
						pmmpthread_storage* source_storage = TRY_PMMPTHREAD_STORAGE_PTR_P(storage);
						ZVAL_UNDEF(&closure);
						if (source_storage != NULL && source_storage->type == STORE_TYPE_CLOSURE) {
							//the source closure can die with its owner, so keep our own copy
							pmmpthread_store_restore_zval(&closure, storage);
							if (EG(exception)) {
								zval_ptr_dtor(&closure);
								break;
							}
							if (pmmpthread_store_save_zval(&dest_threaded->owner, &new_zstorage, &closure) == FAILURE) {
								zval_ptr_dtor(&closure);
								break;
							}
							dest_threaded->has_local_owned_props = 1;
						} else {
							pmmpthread_store_hard_copy_storage(&new_zstorage, storage);
						}
						if (existing != NULL) {
							pmmpthread_store_storage_dtor(existing);
							ZVAL_COPY_VALUE(existing, &new_zstorage);
						} else {
							pmmpthread_store_add_new_shared_property(threaded[0], &key, &new_zstorage);
						}
						if (destination->properties != NULL) {
							if (Z_TYPE(key) == IS_LONG) {
								zend_hash_index_del(destination->properties, Z_LVAL(key));
							} else {
								zend_hash_del(destination->properties, Z_STR(key));
							}
						}
						if (!Z_ISUNDEF(closure)) {
							pmmpthread_store_update_local_property(destination, &key, &closure);
							zval_ptr_dtor(&closure);
						}
					} ZEND_HASH_FOREACH_END();
					if (overwrote_pmmpthread_object) {
						_pmmpthread_store_bump_modcount_nolock(dest_threaded);
					}
					pmmpthread_store_invalidate_bounds(&threaded[0]->props);

					//TODO: sync local properties?

					pmmpthread_store_unlock_pair(threaded[0], threaded[1]);

					return EG(exception) ? FAILURE : SUCCESS;

				} else return FAILURE;
			}
		}

		/* fall through on purpose to handle normal objects and arrays */

		default: {
			pmmpthread_object_t* ts_obj = PMMPTHREAD_FETCH_TS_FROM(destination);
			zend_bool is_array = Z_TYPE_P(from) == IS_ARRAY;
			//before locking: a thread-safe source takes its own monitor here
			HashTable *table = is_array ? Z_ARRVAL_P(from) : Z_OBJPROP_P(from);

			if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
				pmmpthread_store_merge_hashtable(destination, table, overwrite, coerce_array_to_threaded, is_array, 0);
				pmmpthread_monitor_unlock(&ts_obj->monitor);
			}
		} break;
	}

	return EG(exception) ? FAILURE : SUCCESS;
} /* }}} */


/* {{{ Will free store element */
static void pmmpthread_store_storage_dtor (zval *zstorage){
	if (!zstorage) return;

	if (Z_TYPE_P(zstorage) == IS_PTR) {
		pmmpthread_storage *storage = (pmmpthread_storage *) Z_PTR_P(zstorage);
		switch (storage->type) {
			case STORE_TYPE_CLOSURE:
			case STORE_TYPE_THREADSAFE_OBJECT:
			case STORE_TYPE_SOCKET:
			case STORE_TYPE_STRING_PTR:
				/* no extra action necessary */
				break;
			case STORE_TYPE_ENUM: {
				pmmpthread_enum_storage_t* enum_storage = (pmmpthread_enum_storage_t*)storage;
				zend_string_free(enum_storage->class_name);
				zend_string_free(enum_storage->member_name);
			} break;
			default: break;
		}
		free(storage);
	} else if (Z_TYPE_P(zstorage) == IS_STRING) {
		zend_string *str = Z_STR_P(zstorage);
		zend_string_release_ex(str, 1);
	} else {
		/* no action necessary */
	}
} /* }}} */

/* {{{ pushers keep refs to queued values that point into their memory until a consumer takes them */
typedef struct _pmmpthread_queue_keepalive_item_t {
	zend_ulong seq;
	zval value;
} pmmpthread_queue_keepalive_item_t;

typedef struct _pmmpthread_queue_keepalive_t {
	pmmpthread_queue_keepalive_item_t *items;
	uint32_t head;
	uint32_t count;
	uint32_t size;
} pmmpthread_queue_keepalive_t;

void pmmpthread_store_queue_keepalive_dtor(zval *zv) {
	pmmpthread_queue_keepalive_t *keepalive = Z_PTR_P(zv);
	for (uint32_t i = 0; i < keepalive->count; i++) {
		zval_ptr_dtor(&keepalive->items[(keepalive->head + i) % keepalive->size].value);
	}
	efree(keepalive->items);
	efree(keepalive);
}

static pmmpthread_queue_keepalive_t* pmmpthread_queue_keepalive_reserve(pmmpthread_object_t *ts_obj) {
	HashTable *table = &PMMPTHREAD_ZG(queue_keepalive);
	pmmpthread_queue_keepalive_t *keepalive;

	keepalive = zend_hash_index_find_ptr(table, PMMPTHREAD_PTR_KEY(ts_obj));
	if (keepalive == NULL) {
		keepalive = ecalloc(1, sizeof(pmmpthread_queue_keepalive_t));
		zend_hash_index_add_new_ptr(table, PMMPTHREAD_PTR_KEY(ts_obj), keepalive);
	}
	if (keepalive->count == keepalive->size) {
		uint32_t size = keepalive->size ? keepalive->size * 2 : 16;
		pmmpthread_queue_keepalive_item_t *items = safe_emalloc(size, sizeof(pmmpthread_queue_keepalive_item_t), 0);
		for (uint32_t i = 0; i < keepalive->count; i++) {
			items[i] = keepalive->items[(keepalive->head + i) % keepalive->size];
		}
		if (keepalive->items != NULL) {
			efree(keepalive->items);
		}
		keepalive->items = items;
		keepalive->head = 0;
		keepalive->size = size;
	}
	return keepalive;
}

static void pmmpthread_queue_keepalive_prune(pmmpthread_object_t *ts_obj, zend_ulong head) {
	pmmpthread_queue_keepalive_t *keepalive;

	if (zend_hash_num_elements(&PMMPTHREAD_ZG(queue_keepalive)) == 0) {
		return;
	}
	//releasing may run destructors, which can push to this queue or drop it, so look it up again each time
	while ((keepalive = zend_hash_index_find_ptr(&PMMPTHREAD_ZG(queue_keepalive), PMMPTHREAD_PTR_KEY(ts_obj))) != NULL &&
		keepalive->count > 0 && keepalive->items[keepalive->head].seq < head) {
		zval value;
		ZVAL_COPY_VALUE(&value, &keepalive->items[keepalive->head].value);
		keepalive->head = (keepalive->head + 1) % keepalive->size;
		keepalive->count--;
		zval_ptr_dtor(&value);
	}
}

void pmmpthread_store_queue_release(pmmpthread_object_t *ts_obj) {
	if (zend_hash_num_elements(&PMMPTHREAD_ZG(queue_keepalive)) > 0) {
		zend_hash_index_del(&PMMPTHREAD_ZG(queue_keepalive), PMMPTHREAD_PTR_KEY(ts_obj));
	}
}

//lets the GC see through the keepalive, so pushing a queue into itself (directly or not) can be collected
void pmmpthread_store_queue_gc(pmmpthread_object_t *ts_obj, zend_get_gc_buffer *buffer) {
	if (zend_hash_num_elements(&PMMPTHREAD_ZG(queue_keepalive)) == 0) {
		return;
	}
	pmmpthread_queue_keepalive_t *keepalive = zend_hash_index_find_ptr(&PMMPTHREAD_ZG(queue_keepalive), PMMPTHREAD_PTR_KEY(ts_obj));
	if (keepalive != NULL) {
		for (uint32_t i = 0; i < keepalive->count; i++) {
			zend_get_gc_buffer_add_zval(buffer, &keepalive->items[(keepalive->head + i) % keepalive->size].value);
		}
	}
}

static void pmmpthread_store_persist_queue(pmmpthread_queue_object_t *queue) {
	if (zend_hash_num_elements(&PMMPTHREAD_ZG(queue_keepalive)) == 0) {
		return;
	}
	pmmpthread_queue_keepalive_t *keepalive = zend_hash_index_find_ptr(&PMMPTHREAD_ZG(queue_keepalive), PMMPTHREAD_PTR_KEY(&queue->base));
	if (keepalive == NULL || keepalive->count == 0) {
		return;
	}

	if (pthread_mutex_lock(&queue->mutex) == 0) {
		while (queue->restoring > 0) {
			queue->persist_waiters++;
			pthread_cond_wait(&queue->cond, &queue->mutex);
			queue->persist_waiters--;
		}
		if (queue->available > 0 && queue->ring != NULL) {
			uint32_t mask = queue->ring_cap - 1;
			for (zend_long i = 0; i < queue->available; i++) {
				zval *zstorage = &queue->ring[(queue->head + (zend_ulong) i) & mask];
				pmmpthread_storage *storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
				if (storage != NULL && storage->type == STORE_TYPE_STRING_PTR) {
					pmmpthread_string_storage_t *string = (pmmpthread_string_storage_t*) storage;
					if (string->owner.ls == TSRMLS_CACHE) {
						zend_string *persistent_string = pmmpthread_store_save_string(string->string);
						pmmpthread_store_storage_dtor(zstorage);
						ZVAL_STR(zstorage, persistent_string);
					}
				} else if (storage != NULL && storage->type == STORE_TYPE_CLOSURE) {
					pmmpthread_closure_storage_t *closure = (pmmpthread_closure_storage_t*) storage;
					if (closure->owner.ls == TSRMLS_CACHE) {
						closure->closure = NULL;
						closure->this_obj = NULL;
					}
				}
			}
		}
		pthread_mutex_unlock(&queue->mutex);
	}
}

void pmmpthread_store_queue_destroy(pmmpthread_object_t *ts_obj) {
	pmmpthread_queue_object_t *queue = (pmmpthread_queue_object_t*) ts_obj;
	if (queue->ring != NULL) {
		uint32_t mask = queue->ring_cap - 1;
		for (zend_long i = 0; i < queue->available; i++) {
			pmmpthread_store_storage_dtor(&queue->ring[(queue->head + (zend_ulong) i) & mask]);
		}
		free(queue->ring);
		queue->ring = NULL;
		queue->ring_cap = 0;
		queue->available = 0;
	}
} /* }}} */

static inline zend_bool pmmpthread_store_storage_needs_owner(zval *zstorage) {
	pmmpthread_storage *storage = TRY_PMMPTHREAD_STORAGE_PTR_P(zstorage);
	return storage != NULL && (storage->type == STORE_TYPE_STRING_PTR || storage->type == STORE_TYPE_CLOSURE || storage->type == STORE_TYPE_THREADSAFE_OBJECT);
}

/* {{{ */
zend_result pmmpthread_store_queue_push(zend_object *object, zval *value) {
	pmmpthread_zend_object_t *threaded = PMMPTHREAD_FETCH_FROM(object);
	pmmpthread_queue_object_t *queue = (pmmpthread_queue_object_t*) threaded->ts_obj;
	zval coerced, zstorage;
	zend_ulong seq, prune_head;
	zend_bool needs_owner;

	ZVAL_UNDEF(&coerced);
	if (Z_TYPE_P(value) == IS_ARRAY) {
		object_init_ex(&coerced, pmmpthread_ce_array);
		if (pmmpthread_store_from_array(Z_OBJ(coerced), value) == FAILURE) {
			zval_ptr_dtor(&coerced);
			return FAILURE;
		}
		value = &coerced;
	}

	if (Z_TYPE_P(value) == IS_STRING) {
		//copied now so consumed strings don't stay pinned in the pusher's keepalive
		ZVAL_STR(&zstorage, pmmpthread_store_save_string(Z_STR_P(value)));
	} else if (pmmpthread_store_save_zval(&threaded->owner, &zstorage, value) == FAILURE) {
		zval_ptr_dtor(&coerced);
		return FAILURE;
	}

	//a consumer may free the storage as soon as it's queued; reserve keepalive space before publishing so OOM cannot leave an untracked entry
	needs_owner = pmmpthread_store_storage_needs_owner(&zstorage);
	pmmpthread_queue_keepalive_t *keepalive = needs_owner ? pmmpthread_queue_keepalive_reserve(&queue->base) : NULL;

	pthread_mutex_lock(&queue->mutex);
	if (queue->closed) {
		pthread_mutex_unlock(&queue->mutex);
		pmmpthread_store_storage_dtor(&zstorage);
		zval_ptr_dtor(&coerced);
		zend_throw_exception_ex(spl_ce_RuntimeException, 0, "Cannot push to a closed %s", ZSTR_VAL(object->ce->name));
		return FAILURE;
	}
	if ((uint32_t) queue->available == queue->ring_cap) {
		uint32_t new_cap = queue->ring_cap ? queue->ring_cap * 2 : 16;
		zval *new_ring = (new_cap > queue->ring_cap && new_cap <= SIZE_MAX / sizeof(zval))
			? malloc((size_t) new_cap * sizeof(zval))
			: NULL;
		if (new_ring == NULL) {
			pthread_mutex_unlock(&queue->mutex);
			pmmpthread_store_storage_dtor(&zstorage);
			zval_ptr_dtor(&coerced);
			zend_error_noreturn(E_ERROR, "Out of memory growing %s", ZSTR_VAL(object->ce->name));
		}
		if (queue->ring != NULL) {
			uint32_t old_mask = queue->ring_cap - 1;
			uint32_t new_mask = new_cap - 1;
			for (zend_long i = 0; i < queue->available; i++) {
				zend_ulong s = queue->head + (zend_ulong) i;
				new_ring[s & new_mask] = queue->ring[s & old_mask];
			}
			free(queue->ring);
		}
		queue->ring = new_ring;
		queue->ring_cap = new_cap;
	}

	seq = queue->tail++;
	queue->ring[seq & (queue->ring_cap - 1)] = zstorage;
	queue->available++;
	prune_head = queue->prune_head;
	if (queue->waiters > 0) {
		if (UNEXPECTED(queue->persist_waiters > 0)) {
			pthread_cond_broadcast(&queue->cond);
		} else {
			pthread_cond_signal(&queue->cond);
		}
	}
	pthread_mutex_unlock(&queue->mutex);

	if (keepalive != NULL) {
		pmmpthread_queue_keepalive_item_t *item = &keepalive->items[(keepalive->head + keepalive->count) % keepalive->size];
		item->seq = seq;
		ZVAL_COPY(&item->value, value);
		keepalive->count++;
	}
	pmmpthread_queue_keepalive_prune(&queue->base, prune_head);
	zval_ptr_dtor(&coerced);

	return SUCCESS;
} /* }}} */

/* {{{ */
zend_result pmmpthread_store_queue_pop(zend_object *object, zend_long timeout, zval *value) {
	pmmpthread_queue_object_t *queue = (pmmpthread_queue_object_t*) PMMPTHREAD_FETCH_TS_FROM(object);
	zval zstorage;
	zend_bool needs_owner;
	zend_ulong prune_head;
	struct timespec deadline;
	zend_bool deadline_set = 0;

	pthread_mutex_lock(&queue->mutex);
	while (queue->available == 0 && !queue->closed && timeout != 0) {
		if (timeout > 0 && !deadline_set) {
			if (pmmpthread_deadline(&deadline, timeout) != 0) {
				break;
			}
			deadline_set = 1;
		}
		queue->waiters++;
		int rc = (timeout < 0)
			? pthread_cond_wait(&queue->cond, &queue->mutex)
			: pthread_cond_timedwait(&queue->cond, &queue->mutex, &deadline);
		queue->waiters--;
		if (timeout > 0 && rc != 0) {
			//not compared with ETIMEDOUT: pthreads4w and PHP's Windows headers may disagree on its value
			break;
		}
	}
	if (queue->available == 0) {
		pthread_mutex_unlock(&queue->mutex);
		ZVAL_NULL(value);
		return SUCCESS;
	}

	zend_ulong seq = queue->head++;
	zstorage = queue->ring[seq & (queue->ring_cap - 1)];
	queue->available--;

	needs_owner = pmmpthread_store_storage_needs_owner(&zstorage);
	if (needs_owner) {
		queue->restoring++;
	} else if (queue->restoring == 0) {
		queue->prune_head = queue->head;
	}
	prune_head = queue->prune_head;
	pthread_mutex_unlock(&queue->mutex);

	if (needs_owner) {
		zend_bool bailed = 0;
		zend_try {
			pmmpthread_store_restore_zval(value, &zstorage);
		} zend_catch {
			bailed = 1;
		} zend_end_try();

		pmmpthread_store_storage_dtor(&zstorage);

		pthread_mutex_lock(&queue->mutex);
		if (--queue->restoring == 0) {
			queue->prune_head = queue->head;
			if (queue->persist_waiters > 0) {
				pthread_cond_broadcast(&queue->cond);
			}
		}
		prune_head = queue->prune_head;
		pthread_mutex_unlock(&queue->mutex);

		if (bailed) {
			zend_bailout();
		}
	} else {
		//may autoload enum classes, so outside the lock
		pmmpthread_store_restore_zval(value, &zstorage);
		pmmpthread_store_storage_dtor(&zstorage);
	}

	pmmpthread_queue_keepalive_prune(&queue->base, prune_head);

	return EG(exception) ? FAILURE : SUCCESS;
} /* }}} */

/* {{{ iteration helpers */
void pmmpthread_store_reset(zend_object *object, HashPosition *position) {
	pmmpthread_object_t *ts_obj = PMMPTHREAD_FETCH_TS_FROM(object);

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		if (ts_obj->props.first == HT_INVALID_IDX) {
			zend_hash_internal_pointer_reset_ex(&ts_obj->props.hash, position);
			if (zend_hash_has_more_elements_ex(&ts_obj->props.hash, position) == FAILURE) { //empty
				*position = HT_INVALID_IDX;
			} else {
				ts_obj->props.first = *position;
			}
		} else {
			*position = ts_obj->props.first;
		}
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}
}

void pmmpthread_store_key(zend_object *object, zval *key, HashPosition *position) {
	pmmpthread_object_t *ts_obj = PMMPTHREAD_FETCH_TS_FROM(object);
	zend_string *str_key;
	zend_ulong num_key;

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		switch (zend_hash_get_current_key_ex(&ts_obj->props.hash, &str_key, &num_key, position)) {
			case HASH_KEY_NON_EXISTENT:
				ZVAL_NULL(key);
			break;
			case HASH_KEY_IS_LONG:
				ZVAL_LONG(key, num_key);
			break;
			case HASH_KEY_IS_STRING:
				ZVAL_STR(key, zend_string_dup(str_key, 0));
			break;
		}
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}
}

void pmmpthread_store_data(zend_object *object, zval *value, HashPosition *position) {
	pmmpthread_object_t *ts_obj = PMMPTHREAD_FETCH_TS_FROM(object);

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zval key;
		zend_hash_get_current_key_zval_ex(&ts_obj->props.hash, &key, position);

		if (pmmpthread_store_read(object, &key, BP_VAR_R, value) == FAILURE) {
			ZVAL_UNDEF(value);
		}
		if (Z_TYPE(key) == IS_STRING) {
			zend_string_release(Z_STR(key));
		}

		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}
}

void pmmpthread_store_forward(zend_object *object, HashPosition *position) {
	pmmpthread_object_t *ts_obj = PMMPTHREAD_FETCH_TS_FROM(object);

	if (pmmpthread_monitor_lock(&ts_obj->monitor)) {
		zend_hash_move_forward_ex(
			&ts_obj->props.hash, position);
		if (zend_hash_has_more_elements_ex(&ts_obj->props.hash, position) == FAILURE) {
			*position = HT_INVALID_IDX;
		}
		pmmpthread_monitor_unlock(&ts_obj->monitor);
	}
} /* }}} */
