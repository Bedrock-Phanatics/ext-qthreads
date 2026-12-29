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

#include <src/copy.h>
#include <src/object.h>
#include <src/prepare.h>
#include <Zend/zend_enum.h>
#ifdef HAVE_VALGRIND
#	include <valgrind/drd.h>
#endif

/* {{{ references being copied further up the stack, so arrays that contain themselves don't recurse forever */
typedef struct _pmmpthread_copy_ref_t {
	const zend_reference* ref;
	const struct _pmmpthread_copy_ref_t* outer;
} pmmpthread_copy_ref_t; /* }}} */

static HashTable* pmmpthread_copy_hash(const pmmpthread_ident_t* owner, HashTable* source, const pmmpthread_copy_ref_t* refs);
static zend_ast_ref* pmmpthread_copy_ast(const pmmpthread_ident_t* owner, zend_ast* ast);
static void* pmmpthread_copy_ast_tree(const pmmpthread_ident_t* owner, zend_ast* ast, void* buf);

zend_string* pmmpthread_copy_string(zend_string* s) {
	zend_string* ret;
	if (ZSTR_IS_INTERNED(s)) {
		if (GC_FLAGS(s) & IS_STR_PERMANENT) { /* usually opcache SHM */
			return s;
		}

		//we can no longer risk sharing request-local interned strings in 8.1, because their CE_CACHE may be populated
		//and cause bad stuff to happen when opcache is not used. This sucks for memory usage, but we don't have a choice.
		ret = zend_new_interned_string(zend_string_init(ZSTR_VAL(s), ZSTR_LEN(s), GC_FLAGS(s) & IS_STR_PERSISTENT));
	}
	else {
		ret = zend_string_dup(s, GC_FLAGS(s) & IS_STR_PERSISTENT);
	}
	if (ret != s) {
		//copying from our own thread can give back the same interned string, which other threads may be reading
		ZSTR_H(ret) = ZSTR_H(s);
	}
	return ret;
}

static int pmmpthread_copy_zval_ex(const pmmpthread_ident_t* owner, zval* dest, zval* source, const pmmpthread_copy_ref_t* refs) {
	if (Z_TYPE_P(source) == IS_INDIRECT)
		return pmmpthread_copy_zval_ex(owner, dest, Z_INDIRECT_P(source), refs);
	if (Z_TYPE_P(source) == IS_REFERENCE) {
		pmmpthread_copy_ref_t ref = {Z_REF_P(source), refs};

		for (; refs != NULL; refs = refs->outer) {
			if (refs->ref == ref.ref) {
				return FAILURE;
			}
		}
		return pmmpthread_copy_zval_ex(owner, dest, &Z_REF_P(source)->val, &ref);
	}

	int result = FAILURE;
	switch (Z_TYPE_P(source)) {
	case IS_NULL:
	case IS_TRUE:
	case IS_FALSE:
	case IS_LONG:
	case IS_DOUBLE:
		ZVAL_DUP(dest, source);
		result = SUCCESS;
		break;

	case IS_STRING:
		ZVAL_STR(dest, pmmpthread_copy_string(Z_STR_P(source)));
		result = SUCCESS;
		break;

	case IS_ARRAY:
		if (Z_ARRVAL_P(source) == &zend_empty_array) {
			ZVAL_EMPTY_ARRAY(dest);
		} else {
			ZVAL_ARR(dest, pmmpthread_copy_hash(owner, Z_ARRVAL_P(source), refs));
		}
		result = SUCCESS;
		break;

	case IS_OBJECT:
		if (instanceof_function(Z_OBJCE_P(source), pmmpthread_ce_thread_safe)) {
			if (pmmpthread_object_connect(PMMPTHREAD_FETCH_FROM(Z_OBJ_P(source)), dest)) {
				result = SUCCESS;
			}
		}
		else if (instanceof_function(Z_OBJCE_P(source), zend_ce_closure)) {
			//no exceptions here - we're probably in a class copy context
			result = pmmpthread_copy_closure(owner, (zend_closure*) Z_OBJ_P(source), 1, dest);
		}
		else if ((Z_OBJCE_P(source)->ce_flags & ZEND_ACC_ENUM) != 0) {
			result = pmmpthread_resolve_enum_reference(
				pmmpthread_prepare_single_class(owner, Z_OBJCE_P(source)),
				Z_OBJCE_P(source)->name,
				Z_STR_P(zend_enum_fetch_case_name(Z_OBJ_P(source))),
				dest
			);
		}
		break;

	case IS_CONSTANT_AST:
		ZVAL_AST(dest, pmmpthread_copy_ast(owner, GC_AST(Z_AST_P(source))));
		result = SUCCESS;
		break;
	default:
		result = FAILURE;
	}
	return result;
}

int pmmpthread_copy_zval(const pmmpthread_ident_t* owner, zval* dest, zval* source) {
	return pmmpthread_copy_zval_ex(owner, dest, source, NULL);
}

static HashTable* pmmpthread_copy_hash(const pmmpthread_ident_t* owner, HashTable* source, const pmmpthread_copy_ref_t* refs) {
	zval newzval;

	zend_ulong h;
	zend_string* key;
	zval* val;

#ifdef HAVE_VALGRIND
	//without opcache, the owner's GC may be rewriting this word to track the array as a possible root, but the flags
	//we need never change
	DRD_IGNORE_VAR(GC_TYPE_INFO(source));
#endif
	zend_bool persistent = (GC_FLAGS(source) & IS_ARRAY_PERSISTENT) != 0;

	//file_cache_only keeps immutable arrays in request memory, so they can't be shared
	HashTable* ht = (HashTable*)pemalloc(sizeof(HashTable), persistent);
	zend_hash_init(ht, source->nNumUsed, NULL, source->pDestructor, persistent);

	ZEND_HASH_FOREACH_KEY_VAL(source, h, key, val) {
		if (pmmpthread_copy_zval_ex(owner, &newzval, val, refs) == FAILURE) {
			continue;
		}

		if (key) {
			//the table takes its own reference to the key
			zend_string* copied = pmmpthread_copy_string(key);
			zend_hash_update(ht, copied, &newzval);
			zend_string_release(copied);
		}
		else {
			zend_hash_index_update(ht, h, &newzval);
		}
	} ZEND_HASH_FOREACH_END();

	return ht;
}

static inline size_t zend_ast_list_size(uint32_t children) {
	//this is an exact copy of zend_ast_list_size() in zend_ast.c, which we can't use because it's static :(
	return sizeof(zend_ast_list) - sizeof(zend_ast*) + sizeof(zend_ast*) * children;
}

static size_t zend_ast_tree_size(zend_ast* ast) {
	//this is an exact copy of zend_ast_tree_size() in zend_ast.c, which we can't use because it's static :(
	size_t size;

	if (ast->kind == ZEND_AST_ZVAL || ast->kind == ZEND_AST_CONSTANT) {
		size = sizeof(zend_ast_zval);
	}
	else if (zend_ast_is_list(ast)) {
		uint32_t i;
		zend_ast_list* list = zend_ast_get_list(ast);

		size = zend_ast_list_size(list->children);
		for (i = 0; i < list->children; i++) {
			if (list->child[i]) {
				size += zend_ast_tree_size(list->child[i]);
			}
		}
	}
	else {
		uint32_t i, children = zend_ast_get_num_children(ast);

		size = zend_ast_size(children);
		for (i = 0; i < children; i++) {
			if (ast->child[i]) {
				size += zend_ast_tree_size(ast->child[i]);
			}
		}
	}
	return size;
}

static void* pmmpthread_copy_ast_tree(const pmmpthread_ident_t* owner, zend_ast* ast, void* buf)
{
	//this code is adapted from zend_ast_tree_copy() in zend_ast.c
	//sadly we have to duplicate all of this even though we only need to change a couple of lines

	if (ast->kind == ZEND_AST_ZVAL) {
		zend_ast_zval* new = (zend_ast_zval*)buf;
		new->kind = ZEND_AST_ZVAL;
		new->attr = ast->attr;
		pmmpthread_copy_zval(owner, &new->val, zend_ast_get_zval(ast)); //changed
		buf = (void*)((char*)buf + sizeof(zend_ast_zval));
	}
	else if (ast->kind == ZEND_AST_CONSTANT) {
		zend_ast_zval* new = (zend_ast_zval*)buf;
		new->kind = ZEND_AST_CONSTANT;
		new->attr = ast->attr;
		ZVAL_STR(&new->val, pmmpthread_copy_string(zend_ast_get_constant_name(ast))); //changed
		buf = (void*)((char*)buf + sizeof(zend_ast_zval));
	}
	else if (zend_ast_is_list(ast)) {
		zend_ast_list* list = zend_ast_get_list(ast);
		zend_ast_list* new = (zend_ast_list*)buf;
		uint32_t i;
		new->kind = list->kind;
		new->attr = list->attr;
		new->children = list->children;
		buf = (void*)((char*)buf + zend_ast_list_size(list->children));
		for (i = 0; i < list->children; i++) {
			if (list->child[i]) {
				new->child[i] = (zend_ast*)buf;
				buf = pmmpthread_copy_ast_tree(owner, list->child[i], buf); //changed
			}
			else {
				new->child[i] = NULL;
			}
		}
	}
	else {
		uint32_t i, children = zend_ast_get_num_children(ast);
		zend_ast* new = (zend_ast*)buf;
		new->kind = ast->kind;
		new->attr = ast->attr;
		buf = (void*)((char*)buf + zend_ast_size(children));
		for (i = 0; i < children; i++) {
			if (ast->child[i]) {
				new->child[i] = (zend_ast*)buf;
				buf = pmmpthread_copy_ast_tree(owner, ast->child[i], buf); //changed
			}
			else {
				new->child[i] = NULL;
			}
		}
	}
	return buf;
}

static zend_ast_ref* pmmpthread_copy_ast(const pmmpthread_ident_t* owner, zend_ast* ast) {
	//this code is adapted from zend_ast_copy() in zend_ast.c
	//sadly we have to duplicate all of this even though we only need to change a couple of lines

	size_t tree_size;
	zend_ast_ref* ref;

	ZEND_ASSERT(ast != NULL);
	tree_size = zend_ast_tree_size(ast) + sizeof(zend_ast_ref);
	ref = emalloc(tree_size);
	pmmpthread_copy_ast_tree(owner, ast, GC_AST(ref));
	GC_SET_REFCOUNT(ref, 1);
	GC_TYPE_INFO(ref) = GC_CONSTANT_AST;
	return ref;
}

static void pmmpthread_copy_attribute(const pmmpthread_ident_t* owner, HashTable **new, const zend_attribute *attr, zend_string *filename) {
	uint32_t i;
	zend_attribute *copy = zend_add_attribute(new, pmmpthread_copy_string(attr->name), attr->argc, attr->flags, attr->offset, attr->lineno);

	for (i = 0; i < attr->argc; i++) {
		if (pmmpthread_copy_zval(owner, &copy->args[i].value, &attr->args[i].value) == FAILURE) {
			//TODO: show a more useful error message - if we actually see this we're going to have no idea what code caused it
			zend_error_at_noreturn(
				E_CORE_ERROR,
				filename,
				attr->lineno,
				"pmmpthread encountered a non-copyable attribute argument %s of type %s",
				ZSTR_VAL(attr->name),
				zend_zval_type_name(&attr->args[i].value)
			);
		}
		copy->args[i].name = attr->args[i].name ? pmmpthread_copy_string(attr->args[i].name) : NULL;
	}
}

/* {{{ */
HashTable* pmmpthread_copy_attributes(const pmmpthread_ident_t* owner, HashTable *old, zend_string *filename) {
	if (!old) {
		return NULL;
	}

	zval *v;

	//zend_add_attribute() will allocate this for us with the correct flags and destructor
	HashTable *new = NULL;

	ZEND_HASH_FOREACH_VAL(old, v) {
		pmmpthread_copy_attribute(owner, &new, Z_PTR_P(v), filename);
	} ZEND_HASH_FOREACH_END();

	return new;
} /* }}} */

/* {{{ */
static HashTable* pmmpthread_copy_statics(const pmmpthread_ident_t* owner, HashTable *old) {
	HashTable *statics = NULL;

	if (old) {
		Bucket* b = old->arData;
		Bucket* end = old->arData + old->nNumUsed;

		ALLOC_HASHTABLE(statics);
		zend_hash_init(statics,
			zend_hash_num_elements(old),
			NULL, ZVAL_PTR_DTOR, 0);

		while (b != end) {
			if (b->key == NULL) {
				b++;
				continue;
			}
			zend_string* name = pmmpthread_copy_string(b->key);
			zval* next = &b->val;
			zval copy;
			while (Z_TYPE_P(next) == IS_REFERENCE)
				next = &Z_REF_P(next)->val;

			if (pmmpthread_copy_zval(owner, &copy, next) == SUCCESS) {
				zend_hash_add(statics, name, &copy);
			} else {
				zend_hash_add_empty_element(statics, name);
			}
			zend_string_release(name);
			b++;
		}
	}

	return statics;
} /* }}} */

/* {{{ */
static zend_string** pmmpthread_copy_variables(zend_string **old, int end) {
	zend_string **variables = safe_emalloc(end, sizeof(zend_string*), 0);
	int it = 0;

	while (it < end) {
		variables[it] =
			pmmpthread_copy_string(old[it]);
		it++;
	}

	return variables;
} /* }}} */

/* {{{ */
static zend_try_catch_element* pmmpthread_copy_try(zend_try_catch_element *old, int end) {
	zend_try_catch_element *try_catch = safe_emalloc(end, sizeof(zend_try_catch_element), 0);

	memcpy(
		try_catch,
		old,
		sizeof(zend_try_catch_element) * end);

	return try_catch;
} /* }}} */

/* {{{ */
static zend_live_range* pmmpthread_copy_live(zend_live_range *old, int end) {
	zend_live_range *range = safe_emalloc(end, sizeof(zend_live_range), 0);

	memcpy(
		range,
		old,
		sizeof(zend_live_range) * end);

	return range;
} /* }}} */

/* {{{ */
static zval* pmmpthread_copy_literals(const pmmpthread_ident_t* owner, zval *old, int last, void *memory, zend_string *func_name, zend_string *filename, uint32_t lineno) {
	zval *literals = (zval*) memory;
	zval *literal = literals,
		 *end = literals + last;
	zval *old_literal = old;

	memcpy(memory, old, sizeof(zval) * last);
	while (literal < end) {
		if (Z_TYPE_P(old_literal) == IS_UNDEF) {
			/*
			 * Literals may have unused holes in 8.4 due to compiler optimizations
			 * See https://github.com/php/php-src/commit/1e7aac315ef1 (zend_compile_rope_finalize)
			 */
			ZVAL_UNDEF(literal);
		} else if (pmmpthread_copy_zval(owner, literal, old_literal) == FAILURE) {
			zend_error_at_noreturn(
				E_CORE_ERROR,
				filename,
				lineno,
				"pmmpthread encountered a non-copyable literal of type %s in function %s",
				zend_zval_type_name(old_literal),
				ZSTR_VAL(func_name)
			);
		}
		old_literal++;
		literal++;
	}

	return literals;
} /* }}} */

/* {{{ */
static zend_op* pmmpthread_copy_opcodes(zend_op_array *op_array, zval *literals, void *memory) {
	zend_op *copy = memory;
	memcpy(copy, op_array->opcodes, sizeof(zend_op) * op_array->last);

	/* The following code comes from ext/opcache/zend_persist.c */
	zend_op *opline = copy;
	zend_op *end	= copy + op_array->last;

	for (; opline < end; opline++) {
#if ZEND_USE_ABS_CONST_ADDR
			if (opline->op1_type == IS_CONST) {
				opline->op1.zv = (zval*)((char*)opline->op1.zv + ((char*)op_array->literals - (char*)literals));
				if (opline->opcode == ZEND_SEND_VAL
				 || opline->opcode == ZEND_SEND_VAL_EX
				 || opline->opcode == ZEND_QM_ASSIGN) {
					/* Update handlers to eliminate REFCOUNTED check */
					zend_vm_set_opcode_handler_ex(opline, 1 << Z_TYPE_P(opline->op1.zv), 0, 0);
				}
			}
			if (opline->op2_type == IS_CONST) {
				opline->op2.zv = (zval*)((char*)opline->op2.zv + ((char*)op_array->literals - (char*)literals));
			}
#else
			if (opline->op1_type == IS_CONST) {
				opline->op1.constant =
					(char*)(op_array->literals +
						((zval*)((char*)(op_array->opcodes + (opline - copy)) +
						(int32_t)opline->op1.constant) - literals)) -
					(char*)opline;
				if (opline->opcode == ZEND_SEND_VAL
				 || opline->opcode == ZEND_SEND_VAL_EX
				 || opline->opcode == ZEND_QM_ASSIGN) {
					zend_vm_set_opcode_handler_ex(opline, 0, 0, 0);
				}
			}
			if (opline->op2_type == IS_CONST) {
				opline->op2.constant =
					(char*)(op_array->literals +
						((zval*)((char*)(op_array->opcodes + (opline - copy)) +
						(int32_t)opline->op2.constant) - literals)) -
					(char*)opline;
			}
#endif
#if ZEND_USE_ABS_JMP_ADDR
		if (op_array->fn_flags & ZEND_ACC_DONE_PASS_TWO) {
			/* fix jumps to point to new array */
			switch (opline->opcode) {
				case ZEND_JMP:
				case ZEND_FAST_CALL:
					opline->op1.jmp_addr = &copy[opline->op1.jmp_addr - op_array->opcodes];
					break;
				case ZEND_JMPZ:
				case ZEND_JMPNZ:
				case ZEND_JMPZ_EX:
				case ZEND_JMPNZ_EX:
				case ZEND_JMP_SET:
				case ZEND_COALESCE:
				case ZEND_FE_RESET_R:
				case ZEND_FE_RESET_RW:
				case ZEND_ASSERT_CHECK:
				case ZEND_JMP_NULL:
				case ZEND_BIND_INIT_STATIC_OR_JMP:
				case ZEND_JMP_FRAMELESS:
					opline->op2.jmp_addr = &copy[opline->op2.jmp_addr - op_array->opcodes];
					break;
				case ZEND_CATCH:
					if (!(opline->extended_value & ZEND_LAST_CATCH)) {
						opline->op2.jmp_addr = &copy[opline->op2.jmp_addr - op_array->opcodes];
					}
					break;
				case ZEND_FE_FETCH_R:
				case ZEND_FE_FETCH_RW:
				case ZEND_SWITCH_LONG:
				case ZEND_SWITCH_STRING:
				case ZEND_MATCH:
					/* relative extended_value don't have to be changed */
					break;
			}
		}
#endif
	}

	return copy;
} /* }}} */

/* {{{ */
void pmmpthread_copy_zend_type(const zend_type *old_type, zend_type *new_type) {
	memcpy(new_type, old_type, sizeof(zend_type));

	//This code is based on zend_persist_type() in ext/opcache/zend_persist.c
	if (ZEND_TYPE_HAS_LIST(*old_type)) {
		const zend_type_list *old_list = ZEND_TYPE_LIST(*old_type);
		zend_type_list *new_list;
		if (ZEND_TYPE_USES_ARENA(*old_type)) {
			new_list = zend_arena_alloc(&CG(arena), ZEND_TYPE_LIST_SIZE(old_list->num_types));
		} else {
			new_list = emalloc(ZEND_TYPE_LIST_SIZE(old_list->num_types));
		}
		memcpy(new_list, old_list, ZEND_TYPE_LIST_SIZE(old_list->num_types));
		ZEND_TYPE_SET_PTR(*new_type, new_list);
	}

	zend_type *single_type;
	ZEND_TYPE_FOREACH(*new_type, single_type) {
		if (ZEND_TYPE_HAS_LIST(*single_type)) {
			pmmpthread_copy_zend_type(single_type, single_type);
		} else if (ZEND_TYPE_HAS_NAME(*single_type)) {
			ZEND_TYPE_SET_PTR(*single_type, pmmpthread_copy_string(ZEND_TYPE_NAME(*single_type)));
		}
	} ZEND_TYPE_FOREACH_END();
} /* }}} */

/* {{{ */
static zend_arg_info* pmmpthread_copy_arginfo(zend_op_array *op_array, zend_arg_info *old, uint32_t end) {
	zend_arg_info *info;
	uint32_t it = 0;

	if (op_array->fn_flags & ZEND_ACC_HAS_RETURN_TYPE) {
		old--;
		end++;
	}

	if (op_array->fn_flags & ZEND_ACC_VARIADIC) {
		end++;
	}

	info = safe_emalloc
		(end, sizeof(zend_arg_info), 0);
	memcpy(info, old, sizeof(zend_arg_info) * end);

	while (it < end) {
		if (info[it].name)
			info[it].name = pmmpthread_copy_string(old[it].name);

		pmmpthread_copy_zend_type(&old[it].type, &info[it].type);
		it++;
	}

	if (op_array->fn_flags & ZEND_ACC_HAS_RETURN_TYPE) {
		info++;
	}

	return info;
} /* }}} */

/* {{{ */
static zend_op_array** pmmpthread_copy_dynamic_func_defs(const pmmpthread_ident_t* owner, const zend_op_array** old, uint32_t num_dynamic_func_defs) {
	zend_op_array** new = (zend_op_array**) emalloc(num_dynamic_func_defs * sizeof(zend_op_array*));

	for (int i = 0; i < num_dynamic_func_defs; i++) {
		//assume this is OK?
		new[i] = (zend_op_array*) pmmpthread_copy_function(owner, (const zend_function*) old[i]);
	}

	return new;
} /* }}} */

/* {{{ without opcache, the owner sets these on the function itself when it first runs it, and we reset them anyway */
static void pmmpthread_copy_op_array_struct(zend_op_array* copy, const zend_op_array* original) {
	size_t first = MIN(XtOffsetOf(zend_op_array, ZEND_MAP_PTR(run_time_cache)), XtOffsetOf(zend_op_array, ZEND_MAP_PTR(static_variables_ptr)));
	size_t second = MAX(XtOffsetOf(zend_op_array, ZEND_MAP_PTR(run_time_cache)), XtOffsetOf(zend_op_array, ZEND_MAP_PTR(static_variables_ptr)));

	memcpy(copy, original, first);
	memcpy((char*) copy + first + sizeof(void*), (const char*) original + first + sizeof(void*), second - first - sizeof(void*));
	memcpy((char*) copy + second + sizeof(void*), (const char*) original + second + sizeof(void*), sizeof(zend_op_array) - second - sizeof(void*));
	ZEND_MAP_PTR_INIT(copy->run_time_cache, NULL);
	ZEND_MAP_PTR_INIT(copy->static_variables_ptr, NULL);
} /* }}} */

/* {{{ */
static inline zend_function* pmmpthread_copy_user_function(const pmmpthread_ident_t* owner, const zend_function *function, zend_bool copy_static_variables) {
	zend_function  *copy;
	zend_op_array  *op_array;
	zend_string   **variables, *filename_copy;
	zval           *literals;
	zend_arg_info  *arg_info;

	copy = (zend_function*)
		zend_arena_alloc(&CG(arena), sizeof(zend_op_array));
	pmmpthread_copy_op_array_struct(&copy->op_array, &function->op_array);

	op_array = &copy->op_array;
	variables = op_array->vars;
	literals = op_array->literals;
	arg_info = op_array->arg_info;

	op_array->function_name = pmmpthread_copy_string(op_array->function_name);
	/* we don't care about prototypes */
	op_array->prototype = NULL;
	if (function->op_array.refcount) { //refcount will be NULL if opcodes are allocated on SHM
		op_array->refcount = emalloc(sizeof(uint32_t));
		(*op_array->refcount) = 1;
	}

	/*
	 * we never want to share the same runtime cache
	 * since we're producing function definitions here, runtime cache should never be allocated on the heap
	 * we may be producing this definition from a closure's copy of the original definition, which might have used a heap-allocated cache
	 * heap runtime caches are only used by closures' copies of function definitions, not the definition itself
	 */
	op_array->fn_flags &= ~ZEND_ACC_HEAP_RT_CACHE;
	ZEND_MAP_PTR_INIT(op_array->run_time_cache, NULL);

	if (op_array->doc_comment) {
		op_array->doc_comment = pmmpthread_copy_string(op_array->doc_comment);
	}

	if (!(filename_copy = zend_hash_str_find_ptr(&PMMPTHREAD_ZG(filenames), ZSTR_VAL(op_array->filename), ZSTR_LEN(op_array->filename)))) {
		filename_copy = pmmpthread_copy_string(op_array->filename);
		zend_hash_add_ptr(&PMMPTHREAD_ZG(filenames), filename_copy, filename_copy);
		zend_string_release(filename_copy);
	}
	//php/php-src@7620ea15807a84e76cb1cb2f9d5234ea787aae2e - filenames are no longer always interned
	//opcache might intern them, but in the absence of opcache this won't be the case
	//if this string is interned, the following will be a no-op
	zend_string_addref(filename_copy);

	op_array->filename = filename_copy;

	if (op_array->refcount) {
		//NULL refcount means this op_array's parts are allocated on SHM, don't mess with it
		//sometimes opcache caches part of an op_array without marking it as immutable
		//in these cases we can (and should) use the opcache version directly without copying it
		void *opcodes_memory;
		void *literals_memory = NULL;
#if !ZEND_USE_ABS_CONST_ADDR
		if(op_array->fn_flags & ZEND_ACC_DONE_PASS_TWO){
			opcodes_memory = emalloc(ZEND_MM_ALIGNED_SIZE_EX(sizeof (zend_op) * op_array->last, 16) + sizeof (zval) * op_array->last_literal);
			if (op_array->literals) {
				literals_memory = ((char*) opcodes_memory) + ZEND_MM_ALIGNED_SIZE_EX(sizeof (zend_op) * op_array->last, 16);
			}
		} else {
#endif
			opcodes_memory = safe_emalloc(op_array->last, sizeof(zend_op), 0);
			if(op_array->literals) {
				literals_memory = safe_emalloc(op_array->last_literal, sizeof(zval), 0);
			}
#if !ZEND_USE_ABS_CONST_ADDR
		}
#endif

		if (op_array->literals) op_array->literals = pmmpthread_copy_literals (owner, literals, op_array->last_literal, literals_memory, op_array->function_name, op_array->filename, op_array->line_start);

		op_array->opcodes = pmmpthread_copy_opcodes(op_array, literals, opcodes_memory);

		if (op_array->arg_info) 	op_array->arg_info = pmmpthread_copy_arginfo(op_array, arg_info, op_array->num_args);
		if (op_array->live_range)		op_array->live_range = pmmpthread_copy_live(op_array->live_range, op_array->last_live_range);
		if (op_array->try_catch_array)  op_array->try_catch_array = pmmpthread_copy_try(op_array->try_catch_array, op_array->last_try_catch);
		if (op_array->vars) 		op_array->vars = pmmpthread_copy_variables(variables, op_array->last_var);
		if (op_array->attributes) op_array->attributes = pmmpthread_copy_attributes(owner, op_array->attributes, op_array->filename);

		if (op_array->num_dynamic_func_defs) op_array->dynamic_func_defs = pmmpthread_copy_dynamic_func_defs(owner, (const zend_op_array**) op_array->dynamic_func_defs, op_array->num_dynamic_func_defs);
	}

	if (copy_static_variables && op_array->static_variables) {
		//when opcache owns the op_array, share its template like the rest of it: destroy_op_array() wouldn't free a copy
		if (op_array->refcount)
		{
			op_array->static_variables = pmmpthread_copy_statics(owner, op_array->static_variables);
		}
	} else {
		op_array->static_variables = NULL;
	}
	ZEND_MAP_PTR_INIT(op_array->static_variables_ptr, NULL);

	return copy;
} /* }}} */

/* {{{ */
static inline zend_function* pmmpthread_copy_internal_function(const zend_function *function) {
	zend_function *copy = zend_arena_alloc(&CG(arena), sizeof(zend_internal_function));
	memcpy(copy, function, sizeof(zend_internal_function));
	copy->common.fn_flags |= ZEND_ACC_ARENA_ALLOCATED;
	return copy;
} /* }}} */

static inline void pmmpthread_add_function_ref(zend_function* function) {
	if (function) {
		if (function->type == ZEND_USER_FUNCTION && function->op_array.refcount) {
			(*function->op_array.refcount)++;
		}
		zend_string_addref(function->op_array.function_name);
	}
}

/* {{{ */
static zend_function* pmmpthread_copy_function_ex(const pmmpthread_ident_t* owner, const zend_function* function, zend_bool copy_static_variables) {
	zend_function *copy;

	if (function->common.fn_flags & ZEND_ACC_IMMUTABLE) {
		ZEND_ASSERT(function->type == ZEND_USER_FUNCTION);
		return function;
	}

	if (!(function->op_array.fn_flags & ZEND_ACC_CLOSURE)) {
		copy = zend_hash_index_find_ptr(&PMMPTHREAD_ZG(resolve), PMMPTHREAD_PTR_KEY(function));
	} else {
		ZEND_ASSERT(function->type == ZEND_USER_FUNCTION);
		copy = zend_hash_index_find_ptr(&PMMPTHREAD_ZG(closure_base_op_arrays), PMMPTHREAD_PTR_KEY(function->op_array.opcodes));
	}

	if (copy) {
		pmmpthread_add_function_ref(copy);
		return copy;
	}

	if (function->type == ZEND_USER_FUNCTION) {
		copy = pmmpthread_copy_user_function(owner, function, copy_static_variables);
	} else {
		copy = pmmpthread_copy_internal_function(function);
	}

	if (function->op_array.fn_flags & ZEND_ACC_CLOSURE) {
		//closure objects copy their base zend_function, but don't copy the opcodes
		//this means we can use the opcodes to identify the base op_array a closure should use for zend_create_closure()
		//instead of creating a bunch of useless copies
		zend_hash_index_add_ptr(&PMMPTHREAD_ZG(closure_base_op_arrays), PMMPTHREAD_PTR_KEY(function->op_array.opcodes), copy);

		//this may be the only place the definition is referenced from - make sure it doesn't get destroyed
		pmmpthread_add_function_ref(copy);

		pmmpthread_prepare_function_dependencies(owner, copy);
	} else {
		zend_hash_index_update_ptr(&PMMPTHREAD_ZG(resolve), PMMPTHREAD_PTR_KEY(function), copy);
	}

	return copy;
} /* }}} */

/* {{{ */
zend_function* pmmpthread_copy_function(const pmmpthread_ident_t* owner, const zend_function* function) {
	return pmmpthread_copy_function_ex(owner, function, 1);
} /* }}} */

/* {{{ */
zend_result pmmpthread_copy_closure(const pmmpthread_ident_t* owner, zend_closure* closure_obj, zend_bool silent, zval *pzval) {
	char* name;
	size_t name_len;
	zend_string* zname;
	zend_function* func_def = NULL;
	zval this_zv;

	if (IS_THREADSAFE_CLASS_INSTANCE(&closure_obj->this_ptr)) {
		if (!pmmpthread_object_connect(PMMPTHREAD_FETCH_FROM(Z_OBJ(closure_obj->this_ptr)), &this_zv)) {
			if (!silent) {
				zend_throw_exception_ex(
					pmmpthread_ce_connection_exception, 0,
					"Closure $this references a thread-safe object from another thread which no longer exists");
			}
			return FAILURE;
		}
	} else {
		ZVAL_UNDEF(&this_zv);
	}

	if (closure_obj->func.common.fn_flags & ZEND_ACC_FAKE_CLOSURE) {
		//fake closures behave as a pointer to another function, and share the original function's static variables
		//they may also point to other, real closures, but we can't do much about that case.
		zend_class_entry* origin_class = NULL;

		if (closure_obj->called_scope != NULL) {
			origin_class = closure_obj->called_scope;
		} else if (closure_obj->func.common.scope != NULL) {
			origin_class = closure_obj->func.common.scope;
		}

		//function tables are keyed by lowercase name, and the name itself belongs to another thread
		zend_string* name = closure_obj->func.common.function_name;

		if (origin_class != NULL) {
			zend_class_entry* local_class = pmmpthread_prepare_single_class(owner, origin_class);
			func_def = (zend_function*)zend_hash_str_find_ptr_lc(&local_class->function_table, ZSTR_VAL(name), ZSTR_LEN(name));

			if (func_def == NULL) {
				//this could happen if a different version of the class was autoloaded onto this thread
				if (!silent) {
					zend_throw_exception_ex(
						pmmpthread_ce_connection_exception,
						0,
						"First-class callable references an unknown class method %s::%s()",
						ZSTR_VAL(local_class->name),
						ZSTR_VAL(name)
					);
				}
				zval_ptr_dtor(&this_zv);
				return FAILURE;
			}
		} else {
			func_def = (zend_function*)zend_hash_str_find_ptr_lc(EG(function_table), ZSTR_VAL(name), ZSTR_LEN(name));

			if (func_def == NULL) {
				//the referenced function isn't available in the local EG(function_table)
				//we can't add this closure to EG(function_table) because it might have fake static variables (uses) and we
				//can't tell them apart from real static variables, so we don't know which to remove
				if (!silent) {
					zend_throw_exception_ex(
						pmmpthread_ce_connection_exception,
						0,
						"First-class callable references an unknown function %s()",
						ZSTR_VAL(name)
					);
				}
				zval_ptr_dtor(&this_zv);
				return FAILURE;
			}
		}

		zend_class_entry* scope = pmmpthread_prepare_single_class(owner, closure_obj->func.common.scope);
		zend_class_entry* called_scope = closure_obj->called_scope == closure_obj->func.common.scope
			? scope
			: pmmpthread_prepare_single_class(owner, closure_obj->called_scope);
		zend_create_fake_closure(
			pzval,
			func_def,
			scope,
			called_scope,
			&this_zv
		);
	} else {
		HashTable* static_variables = NULL;
		if (closure_obj->func.type == ZEND_USER_FUNCTION){
			//copy the original closure's use()d variables without modifying it
			//these have to be copied before the closure is created, to maintain the original behaviour
#if PHP_VERSION_ID >= 80500
			//since 8.5 a closure only owns its bound table; static_variables is the definition's template, freed with the shared op_array
			HashTable* bound = ZEND_MAP_PTR_GET(closure_obj->func.op_array.static_variables_ptr);
#else
			HashTable* bound = closure_obj->func.op_array.static_variables;
#endif
			if (bound != NULL) {
				static_variables = pmmpthread_copy_statics(owner, bound);
			}
		}

		//we don't know where the definition for this closure is, so create a definition from this copy of it
		//before 8.5 the closure's static_variables are its bound variables, so they mustn't go into the definition
		func_def = pmmpthread_copy_function_ex(owner, &closure_obj->func, PHP_VERSION_ID >= 80500);

		zend_class_entry* scope = pmmpthread_prepare_single_class(owner, closure_obj->func.common.scope);
		zend_class_entry* called_scope = closure_obj->called_scope == closure_obj->func.common.scope
			? scope
			: pmmpthread_prepare_single_class(owner, closure_obj->called_scope);
		zend_create_closure(
			pzval,
			func_def,
			scope,
			called_scope,
			&this_zv
		);
		if (static_variables != NULL) {
			zend_closure* new_closure = (zend_closure*)Z_OBJ_P(pzval);
			ZEND_ASSERT(new_closure->func.type == ZEND_USER_FUNCTION);
			if (ZEND_MAP_PTR_GET(new_closure->func.op_array.static_variables_ptr) != NULL) {
				//the closure may have static_variables allocated from its original creation by zend_compile.c
				zend_array_release(ZEND_MAP_PTR_GET(new_closure->func.op_array.static_variables_ptr));
			}
#if PHP_VERSION_ID < 80500
			new_closure->func.op_array.static_variables = static_variables;
#endif
			ZEND_MAP_PTR_INIT(
				new_closure->func.op_array.static_variables_ptr,
				static_variables
			);
		}

		//pmmpthread_copy_function() adds a ref to any cached function returned - make sure we don't leak the original definition
		destroy_zend_function(func_def);
	}

	zval_ptr_dtor(&this_zv);

	return SUCCESS;
} /* }}} */

/* {{{ TODO: not sure this really belongs in this unit */
zend_result pmmpthread_resolve_enum_reference(zend_class_entry* enum_ce, zend_string* class_name, zend_string* case_name, zval* pzval) {
	zend_result result = FAILURE;

	if (enum_ce && enum_ce->ce_flags & ZEND_ACC_ENUM && zend_hash_exists(CE_CONSTANTS_TABLE(enum_ce), case_name)) {
		zend_object* enum_member = zend_enum_get_case(enum_ce, case_name);
		ZEND_ASSERT(enum_member);

		ZVAL_OBJ_COPY(pzval, enum_member);
		result = SUCCESS;
	} else {
		//this might happen if the class failed to load on this thread, or if a different version of the class
		//was loaded than on the origin thread
		zend_throw_error(
			NULL,
			"pmmpthread failed to restore enum case %s::%s because either it or the class does not exist",
			enum_ce ? ZSTR_VAL(enum_ce->name) : (class_name ? ZSTR_VAL(class_name) : "<unknown>"),
			ZSTR_VAL(case_name)
		);
	}

	return result;
} /* }}} */
