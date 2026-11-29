#include "mir.h"
#include "basic_types.h"
#include "bldebug.h"
#include "builder.h"
#include "common.h"
#include "mir_printer.h"
#include "stb_ds.h"
#include "table.h"
#include "threading.h"
#include <stdarg.h>

#ifdef _MSC_VER
#pragma warning(disable : 6001)
#endif

#define RESOLVE_TYPE_FN_NAME cstr(".type")
#define RESOLVE_EXPR_FN_NAME cstr(".expr")
#define INIT_VALUE_FN_NAME   cstr(".init")
#define IMPL_FN_NAME         cstr(".impl")
#define IMPL_VARGS_TMP_ARR   cstr(".vargs.arr")
#define IMPL_VARGS_TMP       cstr(".vargs")
#define IMPL_ANY_TMP         cstr(".any")
#define IMPL_ANY_EXPR_TMP    cstr(".any.expr")
#define IMPL_COMPOUND_TMP    cstr(".compound")
#define IMPL_RTTI_ENTRY      cstr(".rtti")
#define IMPL_TESTCASES_TMP   cstr(".testcases")
#define IMPL_ARG_DEFAULT     cstr(".arg.default")
#define IMPL_CALL_LOC        cstr(".call.loc")
#define IMPL_RET_TMP         cstr(".ret")
#define IMPL_TMP             cstr(".tmp")
#define IMPL_TOSLICE_TMP     cstr(".toslice")

#define PASS \
	(struct result) { \
		.state = ANALYZE_PASSED \
	}

#define SKIP \
	(struct result) { \
		.state = ANALYZE_SKIP \
	}

#define FAIL \
	(struct result) { \
		.state = ANALYZE_FAILED \
	}

#define POSTPONE \
	(struct result) { \
		.state = ANALYZE_POSTPONE \
	}

#define WAIT(N) \
	(struct result) { \
		.state = ANALYZE_WAIT, .waiting_for = (N) \
	}

#define GEN_INSTR_SIZEOF
#include "mir.def"
#undef GEN_INSTR_SIZEOF

// Sets is_naked flag to 'v' if '_instr' is valid compound expression.
#define set_compound_naked(_instr, v) \
	if ((_instr) && (_instr)->kind == MIR_INSTR_COMPOUND) { \
		((struct mir_instr_compound *)(_instr))->is_naked = v; \
	} \
	(void)0

#define INVALID_COMPOUND_TYPE_INFER_MESSAGE "Unknown compound expression type. In case the compound expression is untyped, the type must" \
	                                        " be possible to infer from usage. Otherwise explicit type must be used 'Type.{ ... }'."

#define INVALID_ENUM_TYPE_INFER_MESSAGE "Unknown enum expression type. Unable to infer enum type from the usage."

typedef sarr_t(LLVMTypeRef, 8) llvm_types_t;

static u64 next_inst_unique_id(void) {
	static batomic_s64 _instr_id_counter = 1;
	return (u64)batomic_fetch_add_s64(&_instr_id_counter, 1);
}

// Instance in run method is zero initialized, no need to set default values explicitly.
struct context {
	struct virtual_machine *vm;
	struct assembly        *assembly;
	struct mir             *mir;     // Shortcut for assembly->mir
	struct mir_analyze     *analyze; // Shortcut for assembly->mir->analyze
	bool                    debug_mode;
	struct builtin_types   *builtin_types; // Shortcut for assembly->builtin_types
	struct string_cache   **string_cache;

	struct mir_arenas         *mir_arenas;
	struct scope_thread_local *scope_thread_local;
	struct arena              *small_array_arena;

	// Ast -> MIR generation
	struct mir_codegen *codegen;

	struct {
		struct mir_instr_call *call;
		mir_types_t           *queue;
		s32                    index;
		bool                   is_active;
	} instantiate;
};

enum result_state {
	// Analyze pass failed.
	ANALYZE_FAILED = 0,

	// Analyze pass passed.
	ANALYZE_PASSED = 1,

	// Analyze pass cannot be done because some of sub-parts has not been
	// analyzed yet and probably needs to be executed during analyze pass. In
	// such case we push analyzed instruction at the end of analyze queue.
	ANALYZE_POSTPONE = 2,

	// In this case struct result will contain hash of desired symbol which be satisfied later,
	// instruction is pushed into waiting table.
	ANALYZE_WAIT = 3,

	// In some rare cases we have to skip analyze of the instruction (namely in case of untyped
	// compound) to resolve type fisrt. This state passes analyze stage to the next instruction.
	ANALYZE_SKIP = 4,
};

struct result {
	enum result_state state;
	hash_t            waiting_for;
};

enum stage_state {
	ANALYZE_STAGE_BREAK,
	ANALYZE_STAGE_CONTINUE,
	ANALYZE_STAGE_FAILED,
};

typedef enum stage_state (*analyze_stage_fn_t)(struct context *, struct mir_instr *, struct mir_instr **, struct mir_type *, bool);

// Arena destructor for functions.
static void fn_dtor(struct mir_fn *fn) {
	bmagic_assert(fn);
	if (fn->dyncall_ext && fn->dyncall_ext->extern_callback_handle) dcbFreeCallback(fn->dyncall_ext->extern_callback_handle);
	arrfree(fn->variables);
	tbl_free(fn->phi_block_mapping);
	sarrfree(&fn->defer_stack);
}

static void fn_poly_dtor(struct mir_fn_recipe *recipe) {
	bmagic_assert(recipe);
	tbl_free(recipe->entries);
}

// FW decls
void mir_writer_run(struct assembly *assembly);

static void            report_poly(struct mir_instr *instr);
static void            report_invalid_call_argument_count(struct context *ctx, struct ast *node, usize expected, usize got);
static void            testing_add_test_case(struct context *ctx, struct mir_fn *fn);
static struct mir_var *testing_gen_meta(struct context *ctx);

// Execute all registered test cases in current assembly.
static str_t get_intrinsic(const str_t name);
// Register incomplete scope entry for symbol.
static struct scope_entry *register_symbol(struct context *ctx, struct ast *node, struct id *id, struct scope *scope, bool is_builtin);

// Lookup builtin by builtin kind in global scope. Return NULL even if builtin is valid symbol in
// case when it's not been analyzed yet or is incomplete struct type. In such case caller must
// postpone analyze process. This is an error in any post-analyze processing (every type must be
// complete when analyze pass id completed!).
static struct mir_type *lookup_builtin_type(struct context *ctx, enum builtin_id_kind kind);
static struct mir_fn   *lookup_builtin_fn(struct context *ctx, enum builtin_id_kind kind);

// @HACK: Better way to do this will be enable compiler to have default preload file; we need to
//  make lexing, parsing, MIR generation and analyze of this file first and then process rest of the
//  source base. Then it will be guaranteed that all desired builtins are ready to use.

// Try to complete cached RTTI related types, return NULL if all types are resolved or return ID for
// first missing type.
static struct id *lookup_builtins_rtti(struct context *ctx);
static struct id *lookup_builtins_any(struct context *ctx);
static struct id *lookup_builtins_test_cases(struct context *ctx);
static struct id *lookup_builtins_code_loc(struct context *ctx);
static struct id *lookup_builtins_error(struct context *ctx);

// Lookup member in composite structure type. Searching also in base types. When 'out_base_type' is
// set to base member type if entry was found in parent.
static struct scope_entry *lookup_composit_member(struct context *ctx, struct mir_type *type, struct id *rid, struct mir_type **out_base_type);

static struct mir_codegen *duplicate_codegen(struct context *ctx, struct mir_codegen *orig);
static struct mir_codegen *swap_current_codegen(struct context *ctx, struct mir_codegen *codegen);

// Create new type. The 'user_id' is optional.
static struct mir_type *create_type(struct context *ctx, enum mir_type_kind kind, struct id *user_id);
static struct mir_type *create_type_type(struct context *ctx);
static struct mir_type *create_type_named_scope(struct context *ctx);
static struct mir_type *create_type_null(struct context *ctx, struct mir_type *base_type);
static struct mir_type *create_type_void(struct context *ctx);
static struct mir_type *create_type_bool(struct context *ctx);
static struct mir_type *create_type_poly(struct context *ctx, struct id *user_id, bool is_master);
static struct mir_type *create_type_int(struct context *ctx, struct id *user_id, s32 bitcount, bool is_signed);
static struct mir_type *create_type_real(struct context *ctx, struct id *user_id, s32 bitcount);
static struct mir_type *create_type_ptr(struct context *ctx, struct mir_type *src_type);
static struct mir_type *create_type_placeholder(struct context *ctx);
static struct mir_type *create_type_inferred(struct context *ctx);

typedef struct
{
	struct id       *id;
	struct mir_type *ret_type;
	mir_args_t      *args;
	bool             is_vargs;
	bool             has_default_args;
	bool             is_polymorph;
} create_type_fn_args_t;

static struct mir_type *create_type_fn(struct context *ctx, create_type_fn_args_t *args);

static struct mir_type *create_type_fn_group(struct context *ctx, struct id *user_id, mir_types_t *variants);
static struct mir_type *create_type_array(struct context *ctx, struct id *user_id, struct mir_type *elem_type, s64 len);

typedef struct
{
	enum mir_type_kind kind;
	struct id         *user_id;
	struct id         *id;
	struct scope      *scope;
	hash_t             scope_layer;
	mir_members_t     *members;
	struct mir_type   *base_type;
	bool               is_union;
	bool               is_packed;
	bool               is_multi_value;
	bool               is_string_literal;
} create_type_struct_args_t;

static struct mir_type *_create_type_struct(struct context *ctx, create_type_struct_args_t *args);
#define create_type_struct(ctx, ...) _create_type_struct((ctx), &(create_type_struct_args_t){__VA_ARGS__})

// Create incomplete struct type placeholder to be filled later.
static struct mir_type *create_type_struct_incomplete(struct context *ctx, struct id *user_id, bool has_base);

typedef struct
{
	struct mir_instr *fwd_decl;
	struct scope     *scope;
	hash_t            scope_layer;
	mir_members_t    *members;
	struct mir_type  *base_type;
	bool              is_packed;
	bool              is_union;
	bool              is_multi_value;
} complete_type_struct_args_t;

// Make incomplete type struct declaration complete. This function sets all desired information
// about struct to the forward declaration type.
static struct mir_type *complete_type_struct(struct context *ctx, complete_type_struct_args_t *args);

typedef struct
{
	struct id       *user_id;
	struct scope    *scope;
	hash_t           scope_layer;
	struct mir_type *base_type;
	mir_variants_t  *variants;
	const bool       is_flags;
} create_type_enum_args_t;

static struct mir_type *_create_type_enum(struct context *ctx, create_type_enum_args_t *args);
#define create_type_enum(ctx, ...) _create_type_enum((ctx), &(create_type_enum_args_t){__VA_ARGS__})

static struct mir_type *create_type_slice(struct context *ctx, enum mir_type_kind kind, struct id *user_id, struct mir_type *elem_ptr_type, bool is_string_literal);
static struct mir_type *create_type_struct_dynarr(struct context *ctx, enum mir_type_kind kind, struct id *user_id, struct mir_type *elem_ptr_type);

static void type_init_llvm_int(struct context *ctx, struct mir_type *type);
static void type_init_llvm_real(struct context *ctx, struct mir_type *type);
static void type_init_llvm_ptr(struct context *ctx, struct mir_type *type);
static void type_init_llvm_null(struct context *ctx, struct mir_type *type);
static void type_init_llvm_void(struct context *ctx, struct mir_type *type);
static void type_init_llvm_bool(struct context *ctx, struct mir_type *type);
static void type_init_llvm_fn(struct context *ctx, struct mir_type *type);
static void type_init_llvm_array(struct context *ctx, struct mir_type *type);
static void type_init_llvm_struct(struct context *ctx, struct mir_type *type);
static void type_init_llvm_enum(struct context *ctx, struct mir_type *type);
static void type_init_llvm_dummy(struct context *ctx, struct mir_type *type);

typedef struct
{
	struct ast          *decl_node;
	struct scope        *scope;
	struct id           *id;
	struct mir_type     *alloc_type;
	enum builtin_id_kind builtin_id;
	bool                 is_mutable;
	bool                 is_global;
	bool                 is_comptime;
	bool                 is_struct_typedef;
	bool                 is_arg_temporary;
	enum ast_flags       flags;
	s32                  arg_index;
} create_var_args_t;

static struct mir_var *create_var(struct context *ctx, create_var_args_t *args);

typedef struct
{
	struct ast      *decl_node; // optional
	str_t            name;
	struct mir_type *alloc_type;
	bool             is_mutable;
	bool             is_global;
	bool             is_global_inline_init;
	bool             is_comptime;
	bool             is_return_temporary;
} create_var_impl_args_t;

static struct mir_var *create_var_impl(struct context *ctx, create_var_impl_args_t *args);

typedef struct
{
	struct ast                *decl_node;
	struct id                 *id;
	str_t                      linkage_name;
	enum ast_flags             flags;
	struct mir_instr_fn_proto *prototype;
	bool                       is_global;
	enum builtin_id_kind       builtin_id;
} create_fn_args_t;

static struct mir_fn *_create_fn(struct context *ctx, create_fn_args_t *args);
#define create_fn(ctx, ...) _create_fn((ctx), &(create_fn_args_t){__VA_ARGS__})
static struct mir_fn_group  *create_fn_group(struct context *ctx, struct ast *decl_node, mir_fns_t *variants);
static struct mir_fn_recipe *create_fn_recipe(struct context *ctx, struct ast *ast_lit_fn, enum mir_fn_recipe_flavor flavor);

static struct mir_member *create_member(struct context *ctx, struct ast *node, struct id *id, s64 index, struct mir_type *type);

typedef struct
{
	struct ast            *node;
	struct id             *id;
	struct mir_type       *type;
	struct mir_instr      *value;
	struct scope_entry    *entry;
	struct mir_instr_call *generation_call;
	u32                    index;
	const enum ast_flags   flags;
	bool                   is_inside_declaration;
	bool                   is_inside_recipe;
} create_arg_args_t;

static struct mir_arg *_create_arg(struct context *ctx, create_arg_args_t *args);
#define create_arg(ctx, ...) _create_arg((ctx), &(create_arg_args_t){__VA_ARGS__})

static struct mir_variant *create_variant(struct context *ctx, struct id *id, struct mir_type *value_type, const u64 value);
// Create block without owner function.
static struct mir_instr_block *create_block(struct context *ctx, struct ast *node, const str_t name);
// Create and append block into function specified.
static struct mir_instr_block *append_block(struct context *ctx, struct ast *node, struct mir_fn *fn, const str_t name, const bool is_unreachable);
// Append already created block into function. Block cannot be already member of other function.
static struct mir_instr_block *append_global_block(struct context *ctx, const str_t name);
static struct mir_instr_block *set_block_insertion_cursor(struct mir_instr_block *block);

// instructions
static void             *create_instr(struct context *ctx, enum mir_instr_kind kind, struct ast *node);
static struct mir_instr *create_instr_const_type(struct context *ctx, struct ast *node, struct mir_type *type);
static struct mir_instr *create_instr_const_int(struct context *ctx, struct ast *node, struct mir_type *type, u64 val, bool is_volatile_type);
static struct mir_instr *create_instr_const_ptr(struct context *ctx, struct ast *node, struct mir_type *type, vm_stack_ptr_t ptr);
static struct mir_instr *create_instr_const_float(struct context *ctx, struct ast *node, float val);
static struct mir_instr *create_instr_const_double(struct context *ctx, struct ast *node, double val);
static struct mir_instr *create_instr_const_bool(struct context *ctx, struct ast *node, bool val);
static struct mir_instr *create_instr_const_placeholder(struct context *ctx, struct ast *node);
static struct mir_instr *create_instr_addrof(struct context *ctx, struct ast *node, struct mir_instr *src);
static struct mir_instr *create_instr_vargs_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values);
static struct mir_instr *create_instr_decl_direct_ref(struct context *ctx, struct ast *node, struct mir_instr *ref);
static struct mir_instr *create_instr_call_loc(struct context *ctx, struct ast *node, struct ast *call_node);
static struct mir_instr *create_instr_compound(struct context *ctx, struct ast *node, struct mir_instr *type, mir_instrs_t *values, bool is_multiple_return_value);
static struct mir_instr *create_instr_compound_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values);
static struct mir_instr *create_default_value_for_type(struct context *ctx, struct mir_type *type);
static struct mir_instr *create_instr_elem_ptr(struct context *ctx, struct ast *node, struct mir_instr *arr_ptr, struct mir_instr *index);

typedef struct
{
	struct ast          *node;
	struct mir_instr    *target_ptr;
	struct scope_entry  *scope_entry;
	struct ast          *ident;
	u32                  index;
	enum builtin_id_kind builtin_id;
} create_instr_member_ptr_args_t, append_instr_member_ptr_args_t;
static struct mir_instr *_create_instr_member_ptr(struct context *ctx, create_instr_member_ptr_args_t *args);
#define create_instr_member_ptr(ctx, ...) _create_instr_member_ptr((ctx), &(create_instr_member_ptr_args_t){__VA_ARGS__})

static struct mir_instr *create_instr_phi(struct context *ctx, struct ast *node);

typedef struct
{
	struct ast       *node;
	struct mir_instr *callee;
	mir_instrs_t     *args;
	const bool        is_comptime;
	const bool        is_inside_recipe;
} create_instr_call_args_t, append_instr_call_args_t;
static struct mir_instr *_create_instr_call(struct context *ctx, create_instr_call_args_t *args);
#define create_instr_call(ctx, ...) _create_instr_call((ctx), &(create_instr_call_args_t){__VA_ARGS__})

static struct mir_instr *create_instr_defer_insert(struct context *ctx, struct ast *node, struct scope *break_parent_scope);

static struct mir_instr *insert_instr_load(struct context *ctx, struct mir_instr *src);
static struct mir_instr *insert_instr_cast(struct context *ctx, struct mir_instr *src, struct mir_type *to_type);
static struct mir_instr *insert_instr_addrof(struct context *ctx, struct mir_instr *src);
static struct mir_instr *insert_instr_toany(struct context *ctx, struct mir_instr *expr);
static enum mir_cast_op  get_cast_op(struct mir_type *from, struct mir_type *to);
static void              append_current_block(struct context *ctx, struct mir_instr *instr);
static struct mir_instr *append_instr_designator(struct context *ctx, struct ast *node, struct ast *ident, struct mir_instr *value);
static struct mir_instr *append_instr_arg(struct context *ctx, struct ast *node, unsigned i);
static struct mir_instr *append_instr_using(struct context *ctx, struct ast *node, struct scope *owner_scope, struct mir_instr *scope_expr);
static struct mir_instr *append_instr_unroll(struct context *ctx, struct ast *node, struct mir_instr *src, u32 index, bool force_tmp);
static struct mir_instr *append_instr_set_initializer(struct context *ctx, struct ast *node, struct mir_instr *dest, struct mir_instr *src);
static struct mir_instr *append_instr_compound(struct context *ctx, struct ast *node, struct mir_instr *type, mir_instrs_t *values, bool is_multiple_return_value);
static struct mir_instr *append_instr_compound_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values);
static struct mir_instr *append_instr_cast(struct context *ctx, struct ast *node, struct mir_instr *type, struct mir_instr *next);
static struct mir_instr *append_instr_sizeof(struct context *ctx, struct ast *node, mir_instrs_t *args);
static struct mir_instr *append_instr_alignof(struct context *ctx, struct ast *node, mir_instrs_t *args);
static struct mir_instr *append_instr_typeof(struct context *ctx, struct ast *node, mir_instrs_t *args);
static struct mir_instr *append_instr_type_info(struct context *ctx, struct ast *node, mir_instrs_t *args);
static struct mir_instr *append_instr_msg(struct context *ctx, struct ast *node, mir_instrs_t *args, enum mir_user_msg_kind kind);
static struct mir_instr *append_instr_test_cases(struct context *ctx, struct ast *node);
static struct mir_instr *append_instr_elem_ptr(struct context *ctx, struct ast *node, struct mir_instr *arr_ptr, struct mir_instr *index);
static struct mir_instr *append_instr_phi(struct context *ctx, struct ast *node);
static struct mir_instr *_append_instr_member_ptr(struct context *ctx, append_instr_member_ptr_args_t *args);
#define append_instr_member_ptr(ctx, ...) _append_instr_member_ptr((ctx), &(append_instr_member_ptr_args_t){__VA_ARGS__})

static struct mir_instr *append_instr_cond_br(struct context *ctx, struct ast *node, struct mir_instr *cond, struct mir_instr_block *then_block, struct mir_instr_block *else_block, const bool is_static);
static struct mir_instr *append_instr_br(struct context *ctx, struct ast *node, struct mir_instr_block *then_block);
static struct mir_instr *append_instr_switch(struct context *ctx, struct ast *node, struct mir_instr *value, struct mir_instr_block *default_block, bool user_defined_default, mir_switch_cases_t *cases);
static struct mir_instr *append_instr_load(struct context *ctx, struct ast *node, struct mir_instr *src, const bool is_deref);
static struct mir_instr *append_instr_type_fn(struct context *ctx, struct ast *node, struct mir_instr *ret_type, mir_instrs_t *args, const bool is_polymorph, const bool is_inside_declaration);
static struct mir_instr *append_instr_type_fn_group(struct context *ctx, struct ast *node, struct id *id, mir_instrs_t *variants);

typedef struct {
	struct ast       *node;
	struct mir_instr *fwd_decl; // Optional
	struct scope     *scope;
	hash_t            scope_layer;
	mir_instrs_t     *members;
	bool              is_packed;
	bool              is_union;
	bool              is_multi_value;
} append_instr_type_struct_args_t;
static struct mir_instr *_append_instr_type_struct(struct context *ctx, append_instr_type_struct_args_t *args);
#define append_instr_type_struct(ctx, ...) _append_instr_type_struct((ctx), &(append_instr_type_struct_args_t){__VA_ARGS__})

typedef struct {
	struct ast       *node;
	struct id        *id;
	struct scope     *scope;
	hash_t            scope_layer;
	mir_instrs_t     *variants;
	struct mir_instr *base_type;
	bool              is_flags;
} append_instr_type_enum_args_t;
static struct mir_instr *_append_instr_type_enum(struct context *ctx, append_instr_type_enum_args_t *args);
#define append_instr_type_enum(ctx, ...) _append_instr_type_enum((ctx), &(append_instr_type_enum_args_t){__VA_ARGS__})

static struct mir_instr *append_instr_type_ptr(struct context *ctx, struct ast *node, struct mir_instr *type);
static struct mir_instr *append_instr_type_poly(struct context *ctx, struct ast *node, struct id *T_id);
static struct mir_instr *append_instr_type_array(struct context *ctx, struct ast *node, struct id *id, struct mir_instr *elem_type, struct mir_instr *len);
static struct mir_instr *append_instr_type_slice(struct context *ctx, struct ast *node, struct mir_instr *elem_type);
static struct mir_instr *append_instr_type_dynarr(struct context *ctx, struct ast *node, struct mir_instr *elem_type);
static struct mir_instr *append_instr_type_vargs(struct context *ctx, struct ast *node, struct mir_instr *elem_type);
static struct mir_instr *append_instr_fn_proto(struct context *ctx, struct ast *node, struct mir_instr *type, struct mir_instr *user_type, bool schedule_analyze);
static struct mir_instr *append_instr_fn_group(struct context *ctx, struct ast *node, mir_instrs_t *variants);

typedef struct {
	struct ast   *node;
	struct unit  *parent_unit;
	struct id    *rid;
	struct scope *scope;
	hash_t        scope_layer;
} append_instr_decl_ref_args_t;
static struct mir_instr *_append_instr_decl_ref(struct context *ctx, append_instr_decl_ref_args_t *args);
#define append_instr_decl_ref(ctx, ...) _append_instr_decl_ref((ctx), &(append_instr_decl_ref_args_t){__VA_ARGS__})

static struct mir_instr *append_instr_decl_direct_ref(struct context *ctx, struct ast *node, struct mir_instr *ref);
static struct mir_instr *_append_instr_call(struct context *ctx, append_instr_call_args_t *args);
#define append_instr_call(ctx, ...) _append_instr_call((ctx), &(append_instr_call_args_t){__VA_ARGS__})

typedef struct
{
	struct ast          *node; // Optional
	struct id           *id;
	struct scope        *scope;
	struct mir_instr    *type; // Optional
	struct mir_instr    *init;
	bool                 is_mutable;
	bool                 is_struct_typedef;
	enum ast_flags       flags;
	enum builtin_id_kind builtin_id;

	bool is_arg_temporary;
	s32  arg_index;
} append_instr_decl_var_args_t;

static struct mir_instr *_append_instr_decl_var(struct context *ctx, append_instr_decl_var_args_t *args);
#define append_instr_decl_var(ctx, ...) _append_instr_decl_var((ctx), &(append_instr_decl_var_args_t){__VA_ARGS__})

typedef struct
{
	struct ast       *node; // Optional
	str_t             name;
	struct mir_instr *type; // Optional
	struct mir_instr *init; // Optional
	bool              is_mutable;
	bool              is_global;
	bool              is_global_inline_init;
	bool              is_comptime;
	bool              is_return_temporary;
} create_instr_decl_var_impl_args_t, append_instr_decl_var_impl_args_t;

static struct mir_instr *_create_instr_decl_var_impl(struct context *ctx, create_instr_decl_var_impl_args_t *args);
#define create_instr_decl_var_impl(ctx, ...) _create_instr_decl_var_impl((ctx), &(create_instr_decl_var_impl_args_t){__VA_ARGS__})

static struct mir_instr *_append_instr_decl_var_impl(struct context *ctx, append_instr_decl_var_impl_args_t *args);
#define append_instr_decl_var_impl(ctx, ...) _append_instr_decl_var_impl((ctx), &(append_instr_decl_var_impl_args_t){__VA_ARGS__})

typedef struct
{
	struct ast       *node;
	struct id        *id;
	struct mir_instr *type;
	struct mir_instr *tag;
} append_instr_decl_member_args_t;

static struct mir_instr *append_instr_decl_member(struct context *ctx, append_instr_decl_member_args_t *args);
static struct mir_instr *append_instr_decl_member_impl(struct context *ctx, append_instr_decl_member_args_t *args);

typedef struct
{
	struct ast            *node;
	struct id             *id;
	struct mir_instr      *type;
	struct mir_instr      *value;
	u32                    index;
	const enum ast_flags   flags;
	struct scope_entry    *entry;
	struct mir_instr_call *generation_call;
	bool                   is_inside_declaration;
	bool                   is_inside_recipe;
} append_instr_decl_arg_args_t;

static struct mir_instr *append_instr_decl_arg(struct context *ctx, append_instr_decl_arg_args_t *args);

static struct mir_instr *append_instr_decl_variant(struct context *ctx, struct ast *node, struct mir_instr *value, struct mir_instr *base_type, struct mir_variant *prev_variant, const bool is_flags);
static struct mir_instr *append_instr_const_type(struct context *ctx, struct ast *node, struct mir_type *type);
static struct mir_instr *append_instr_const_scope(struct context *ctx, struct ast *node, struct scope *scope);
static struct mir_instr *append_instr_const_int(struct context *ctx, struct ast *node, struct mir_type *type, u64 val, bool is_volatile_type);
static struct mir_instr *append_instr_const_float(struct context *ctx, struct ast *node, float val);
static struct mir_instr *append_instr_const_double(struct context *ctx, struct ast *node, double val);
static struct mir_instr *append_instr_const_bool(struct context *ctx, struct ast *node, bool val);
static struct mir_instr *append_instr_const_string(struct context *ctx, struct ast *node, str_t str);
static struct mir_instr *append_instr_const_char(struct context *ctx, struct ast *node, char c);
static struct mir_instr *append_instr_const_null(struct context *ctx, struct ast *node);
static struct mir_instr *append_instr_const_void(struct context *ctx, struct ast *node);
static struct mir_instr *append_instr_ret(struct context *ctx, struct ast *node, struct mir_instr *value, bool expected_comptime);
static struct mir_instr *append_instr_store(struct context *ctx, struct ast *node, struct mir_instr *src, struct mir_instr *dest);
static struct mir_instr *append_instr_binop(struct context *ctx, struct ast *node, struct mir_instr *lhs, struct mir_instr *rhs, enum binop_kind op);
static struct mir_instr *append_instr_unop(struct context *ctx, struct ast *node, struct mir_instr *instr, enum unop_kind op);
static struct mir_instr *append_instr_unreachable(struct context *ctx, struct ast *node);
static struct mir_instr *append_instr_debugbreak(struct context *ctx, struct ast *node);
static struct mir_instr *append_instr_addrof(struct context *ctx, struct ast *node, struct mir_instr *src);
static struct mir_instr *append_instr_cond_insert(struct context *ctx, struct ast *node, struct mir_instr *cond, struct ast *then_block, struct ast *else_block);
static struct mir_instr *append_instr_defer(struct context *ctx, struct ast *node, struct ast *code);
static struct mir_instr *append_instr_defer_insert(struct context *ctx, struct ast *node, struct scope *break_parent_scope);

// This will erase whole instruction tree of instruction with ref_count == 0. When force is set
// ref_count is ignored.
static void              erase_instr_tree(struct mir_instr *instr, bool keep_root, bool force);
static struct mir_instr *append_instr_call_loc(struct context *ctx, struct ast *node);

// struct ast
static struct mir_instr_block *ast_initializer_block_begin(struct context *ctx, struct mir_instr_block **out_init_block);
static void                    ast_initializer_block_end(struct context *ctx, struct mir_instr_block *prev_block);
static struct mir_instr       *ast_create_type_resolver_call(struct context *ctx, struct ast *ast_type);
static struct mir_instr       *ast_create_expr_resolver_call(struct context *ctx, str_t fn_name, struct mir_type *fn_type, struct ast *ast_expr);
static struct mir_instr       *ast(struct context *ctx, struct ast *node);
static void                    ast_ublock(struct context *ctx, struct ast *ublock);
static void                    ast_unreachable(struct context *ctx, struct ast *unr);
static void                    ast_debugbreak(struct context *ctx, struct ast *debug_break);
static void                    ast_block(struct context *ctx, struct ast *block);
static struct mir_instr       *ast_stmt_if(struct context *ctx, struct ast *stmt_if);
static void                    ast_stmt_return(struct context *ctx, struct ast *ret);
static struct mir_instr       *ast_stmt_defer(struct context *ctx, struct ast *defer);
static void                    ast_stmt_loop(struct context *ctx, struct ast *loop);
static void                    ast_stmt_break(struct context *ctx, struct ast *br);
static void                    ast_stmt_continue(struct context *ctx, struct ast *cont);
static void                    ast_stmt_switch(struct context *ctx, struct ast *stmt_switch);
static void                    ast_stmt_using(struct context *ctx, struct ast *using);
static void                    ast_stmt_assign(struct context *ctx, struct ast *assign);
static struct mir_instr       *ast_decl_entity(struct context *ctx, struct ast *entity);
static struct mir_instr       *ast_decl_arg(struct context *ctx, struct ast *arg);
static struct mir_instr       *ast_decl_member(struct context *ctx, struct ast *arg);
static struct mir_instr       *ast_decl_variant(struct context *ctx, struct ast *variant, struct mir_instr *base_type, struct mir_variant *prev_variant, bool is_flags);
static struct mir_instr       *ast_ref(struct context *ctx, struct ast *ref);
static struct mir_instr       *ast_type_struct(struct context *ctx, struct ast *type_struct);
static struct mir_instr       *ast_type_fn(struct context *ctx, struct ast *type_fn);
static struct mir_instr       *ast_type_fn_group(struct context *ctx, struct ast *group);
static struct mir_instr       *ast_type_arr(struct context *ctx, struct ast *type_arr, s64 override_len);
static struct mir_instr       *ast_type_slice(struct context *ctx, struct ast *type_slice);
static struct mir_instr       *ast_type_dynarr(struct context *ctx, struct ast *type_dynarr);
static struct mir_instr       *ast_type_ptr(struct context *ctx, struct ast *type_ptr);
static struct mir_instr       *ast_type_vargs(struct context *ctx, struct ast *type_vargs);
static struct mir_instr       *ast_type_enum(struct context *ctx, struct ast *type_enum);
static struct mir_instr       *ast_type_poly(struct context *ctx, struct ast *type_poly);
static struct mir_instr       *ast_expr_addrof(struct context *ctx, struct ast *addrof);
static struct mir_instr       *ast_expr_cast(struct context *ctx, struct ast *cast);
static struct mir_instr       *ast_expr_test_cases(struct context *ctx, struct ast *test_cases);
static struct mir_instr       *ast_expr_type(struct context *ctx, struct ast *type);
static struct mir_instr       *ast_expr_deref(struct context *ctx, struct ast *deref);
static struct mir_instr       *ast_expr_call(struct context *ctx, struct ast *call);
static struct mir_instr       *ast_expr_catch(struct context *ctx, struct ast *catch);
static struct mir_instr       *ast_expr_err(struct context *ctx, struct ast *err);
static struct mir_instr       *ast_expr_elem(struct context *ctx, struct ast *elem);
static struct mir_instr       *ast_expr_null(struct context *ctx, struct ast *nl);
static struct mir_instr       *ast_expr_import(struct context *ctx, struct ast *import);
static struct mir_instr       *ast_expr_lit_int(struct context *ctx, struct ast *expr);
static struct mir_instr       *ast_expr_lit_float(struct context *ctx, struct ast *expr);
static struct mir_instr       *ast_expr_lit_double(struct context *ctx, struct ast *expr);
static struct mir_instr       *ast_expr_lit_bool(struct context *ctx, struct ast *expr);

typedef struct
{
	struct ast          *lit_fn;
	struct ast          *decl_node;
	str_t                explicit_linkage_name; // optional
	bool                 is_global;
	enum ast_flags       flags;
	enum builtin_id_kind builtin_id;
} ast_expr_lit_fn_args_t;

static struct mir_instr *_ast_expr_lit_fn(struct context *ctx, ast_expr_lit_fn_args_t *args);
#define ast_expr_lit_fn(ctx, ...) _ast_expr_lit_fn((ctx), &(ast_expr_lit_fn_args_t){__VA_ARGS__})

static struct mir_instr *ast_expr_lit_fn_group(struct context *ctx, struct ast *group);
static struct mir_instr *ast_expr_lit_string(struct context *ctx, struct ast *lit_string);
static struct mir_instr *ast_expr_lit_char(struct context *ctx, struct ast *expr);
static struct mir_instr *ast_expr_binop(struct context *ctx, struct ast *binop);
static struct mir_instr *ast_expr_unary(struct context *ctx, struct ast *unop);
static struct mir_instr *ast_expr_compound(struct context *ctx, struct ast *cmp);
static struct mir_instr *ast_call_loc(struct context *ctx, struct ast *loc);
static struct mir_instr *ast_tag(struct context *ctx, struct ast *tag);

// analyze
static enum vm_interp_state evaluate(struct context *ctx, struct mir_instr *instr);
static struct result        analyze_var(struct context *ctx, struct mir_var *var, const bool check_usage);
static struct result        analyze_instr(struct context *ctx, struct mir_instr *instr);
static struct result        analyze_check_incomplete_struct_inheritance_hierarchy(struct mir_instr *instr);
static struct result        analyze_propagate_volatile_type(struct context *ctx, struct mir_instr *root_instr, struct mir_type *type);
static struct result        analyze_propagate_inferred_type(struct context *ctx, struct mir_instr *instr, struct mir_type *type);

#define analyze_slot(ctx, conf, input, slot_type)                     _analyze_slot((ctx), (conf), NULL, (input), (slot_type), false)
#define analyze_slot_with_parent(ctx, conf, parent, input, slot_type) _analyze_slot((ctx), (conf), (parent), (input), (slot_type), false)
#define analyze_slot_initializer(ctx, conf, input, slot_type)         _analyze_slot((ctx), (conf), NULL, (input), (slot_type), true)

static enum result_state _analyze_slot(struct context *ctx, const analyze_stage_fn_t *conf, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);

static enum stage_state analyze_stage_load(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_toany(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_arrtoslice(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_toslice(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_implicit_cast(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_report_type_mismatch(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_unroll(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_propagate_volatile_type(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_set_null(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_set_auto(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);
static enum stage_state analyze_stage_propagate_inferred_type(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer);

static const analyze_stage_fn_t analyze_slot_conf_dummy[] = {NULL};

static const analyze_stage_fn_t analyze_slot_conf_minimal[] = {
    analyze_stage_unroll,
    NULL,
};

static const analyze_stage_fn_t analyze_slot_conf_basic[] = {
    analyze_stage_propagate_inferred_type,
    analyze_stage_propagate_volatile_type,
    analyze_stage_unroll,
    analyze_stage_load,
    NULL,
};

static const analyze_stage_fn_t analyze_slot_conf_default[] = {
    analyze_stage_propagate_inferred_type,
    analyze_stage_unroll,
    analyze_stage_propagate_volatile_type,
    analyze_stage_set_null,
    analyze_stage_set_auto,
    analyze_stage_arrtoslice,
    analyze_stage_toslice,
    analyze_stage_load,
    analyze_stage_implicit_cast,
    analyze_stage_report_type_mismatch,
    NULL,
};

static const analyze_stage_fn_t analyze_slot_conf_full[] = {
    analyze_stage_propagate_inferred_type,
    analyze_stage_unroll,
    analyze_stage_propagate_volatile_type,
    analyze_stage_set_null,
    analyze_stage_set_auto,
    analyze_stage_toany,
    analyze_stage_arrtoslice,
    analyze_stage_toslice,
    analyze_stage_load,
    analyze_stage_implicit_cast,
    analyze_stage_report_type_mismatch,
    NULL,
};

static const analyze_stage_fn_t analyze_slot_conf_call_arg_prescan[] = {
    analyze_stage_propagate_inferred_type,
    NULL,
};

// This function produce analyze of implicit call to the type resolver function in MIR and set
// out_type when analyze passed without problems. When analyze does not pass postpone is returned
// and out_type stay unchanged.
static struct result analyze_resolve_type(struct context *ctx, struct mir_instr *resolver, struct mir_type **out_type);
static struct result analyze_resolve_bool_expr(struct context *ctx, struct mir_instr *resolver, bool *out_bool);
static struct result analyze_instr_unroll(struct context *ctx, struct mir_instr_unroll *unroll);
static struct result analyze_instr_using(struct context *ctx, struct mir_instr_using *using);
static struct result analyze_instr_compound(struct context *ctx, struct mir_instr_compound *cmp);
static struct result analyze_instr_designator(struct context *ctx, struct mir_instr_designator *d);
static struct result analyze_instr_set_initializer(struct context *ctx, struct mir_instr_set_initializer *si);
static struct result analyze_instr_phi(struct context *ctx, struct mir_instr_phi *phi);
static struct result analyze_instr_toany(struct context *ctx, struct mir_instr_to_any *toany);
static struct result analyze_instr_vargs(struct context *ctx, struct mir_instr_vargs *vargs);
static struct result analyze_instr_elem_ptr(struct context *ctx, struct mir_instr_elem_ptr *elem_ptr);
static struct result analyze_instr_member_ptr(struct context *ctx, struct mir_instr_member_ptr *member_ptr);
static struct result analyze_instr_addrof(struct context *ctx, struct mir_instr_addrof *addrof);
static struct result analyze_instr_block(struct context *ctx, struct mir_instr_block *block);
static void          analyze_instr_block_finalize(struct context *ctx, struct mir_instr_block *block);
static struct result analyze_instr_ret(struct context *ctx, struct mir_instr_ret *ret);
static struct result analyze_instr_arg(struct context *ctx, struct mir_instr_arg *arg);
static struct result analyze_instr_unop(struct context *ctx, struct mir_instr_unop *unop);
static struct result analyze_instr_test_cases(struct context *ctx, struct mir_instr_test_case *tc);
static struct result analyze_instr_unreachable(struct context *ctx, struct mir_instr_unreachable *unr);
static struct result analyze_instr_debugbreak(struct context *ctx, struct mir_instr_debugbreak *debug_break);
static struct result analyze_instr_cond_br(struct context *ctx, struct mir_instr_cond_br *br);
static struct result analyze_instr_br(struct context *ctx, struct mir_instr_br *br);
static struct result analyze_instr_switch(struct context *ctx, struct mir_instr_switch *sw);
static struct result analyze_instr_load(struct context *ctx, struct mir_instr_load *load);
static struct result analyze_instr_store(struct context *ctx, struct mir_instr_store *store);
static struct result analyze_instr_fn_proto(struct context *ctx, struct mir_instr_fn_proto *fn_proto);
static struct result analyze_instr_fn_group(struct context *ctx, struct mir_instr_fn_group *group);
static struct result analyze_instr_type_fn(struct context *ctx, struct mir_instr_type_fn *type_fn);
static struct result analyze_instr_type_fn_group(struct context *ctx, struct mir_instr_type_fn_group *group);
static struct result analyze_instr_type_struct(struct context *ctx, struct mir_instr_type_struct *type_struct);
static struct result analyze_instr_type_slice(struct context *ctx, struct mir_instr_type_slice *type_slice);
static struct result analyze_instr_type_dynarr(struct context *ctx, struct mir_instr_type_dyn_arr *type_dynarr);
static struct result analyze_instr_type_vargs(struct context *ctx, struct mir_instr_type_vargs *type_vargs);
static struct result analyze_instr_type_ptr(struct context *ctx, struct mir_instr_type_ptr *type_ptr);
static struct result analyze_instr_type_array(struct context *ctx, struct mir_instr_type_array *type_arr);
static struct result analyze_instr_type_enum(struct context *ctx, struct mir_instr_type_enum *type_enum);
static struct result analyze_instr_type_poly(struct context *ctx, struct mir_instr_type_poly *type_poly);
static struct result analyze_instr_decl_var(struct context *ctx, struct mir_instr_decl_var *decl);
static struct result analyze_instr_decl_member(struct context *ctx, struct mir_instr_decl_member *decl);
static struct result analyze_instr_decl_variant(struct context *ctx, struct mir_instr_decl_variant *variant_instr);
static struct result analyze_instr_decl_arg(struct context *ctx, struct mir_instr_decl_arg *decl);
static struct result analyze_instr_decl_ref(struct context *ctx, struct mir_instr_decl_ref *ref);
static struct result analyze_instr_decl_direct_ref(struct context *ctx, struct mir_instr_decl_direct_ref *ref);
static struct result analyze_instr_const(struct context *ctx, struct mir_instr_const *cnst);
static struct result analyze_instr_call(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_slot(struct context *ctx, struct mir_instr_call *call, struct mir_arg *fn_arg);
static struct result analyze_instr_cast(struct context *ctx, struct mir_instr_cast *cast, bool analyze_op_only);
static struct result analyze_instr_sizeof(struct context *ctx, struct mir_instr_sizeof *szof);
static struct result analyze_instr_type_info(struct context *ctx, struct mir_instr_type_info *type_info);
static struct result analyze_instr_typeof(struct context *ctx, struct mir_instr_typeof *type_of);
static struct result analyze_instr_alignof(struct context *ctx, struct mir_instr_alignof *alof);
static struct result analyze_instr_binop(struct context *ctx, struct mir_instr_binop *binop);
static struct result analyze_instr_call_loc(struct context *ctx, struct mir_instr_call_loc *loc);
static struct result analyze_instr_msg(struct context *ctx, struct mir_instr_msg *msg);
static struct result analyze_instr_cond_insert(struct context *ctx, struct mir_instr_cond_insert *cond_insert);
static struct result analyze_instr_defer(struct context *ctx, struct mir_instr_defer *defer);
static struct result analyze_instr_defer_insert(struct context *ctx, struct mir_instr_defer_insert *defer_insert);
static void          analyze_report_unresolved(struct context *ctx);
static void          analyze_report_unused(struct context *ctx);
static void          analyze_report_skipped(struct context *ctx);

// =================================================================================================
//  RTTI
// =================================================================================================

static struct mir_var *get_rtti_no_lock(struct assembly *assembly, struct mir_type *type);
static struct mir_var *_rtti_gen(struct context *ctx, struct mir_type *type);
static struct mir_var *rtti_gen(struct context *ctx, struct mir_type *type);
static struct mir_var *rtti_create_and_alloc_var(struct context *ctx, struct mir_type *type);
static void            rtti_satisfy_incomplete(struct context *ctx, struct mir_rtti_incomplete *incomplete);
static struct mir_var *rtti_gen_integer(struct context *ctx, struct mir_type *type);
static struct mir_var *rtti_gen_real(struct context *ctx, struct mir_type *type);
static struct mir_var *rtti_gen_ptr(struct context *ctx, struct mir_type *type, struct mir_var *incomplete);
static struct mir_var *rtti_gen_array(struct context *ctx, struct mir_type *type);
static struct mir_var *rtti_gen_empty(struct context *ctx, struct mir_type *type, struct mir_type *rtti_type);
static struct mir_var *rtti_gen_enum(struct context *ctx, struct mir_type *type);
static void            rtti_gen_enum_variant(struct context *ctx, vm_stack_ptr_t dest, struct mir_variant *variant);
static vm_stack_ptr_t  rtti_gen_enum_variants_array(struct context *ctx, mir_variants_t *variants);
static void            rtti_gen_enum_variants_slice(struct context *ctx, vm_stack_ptr_t dest, mir_variants_t *variants);

static void           rtti_gen_struct_member(struct context *ctx, vm_stack_ptr_t dest, struct mir_member *member);
static vm_stack_ptr_t rtti_gen_struct_members_array(struct context *ctx, mir_members_t *members);
static void           rtti_gen_struct_members_slice(struct context *ctx, vm_stack_ptr_t dest, mir_members_t *members);

static struct mir_var *rtti_gen_struct(struct context *ctx, struct mir_type *type);
static void            rtti_gen_fn_arg(struct context *ctx, vm_stack_ptr_t dest, struct mir_arg *arg);
static vm_stack_ptr_t  rtti_gen_fn_args_array(struct context *ctx, mir_args_t *args);
static vm_stack_ptr_t  rtti_gen_fns_array(struct context *ctx, mir_types_t *fns);
static void            rtti_gen_fn_args_slice(struct context *ctx, vm_stack_ptr_t dest, mir_args_t *args);
static struct mir_var *rtti_gen_fn(struct context *ctx, struct mir_type *type);
static void            rtti_gen_fn_slice(struct context *ctx, vm_stack_ptr_t dest, mir_types_t *fns);
static struct mir_var *rtti_gen_fn_group(struct context *ctx, struct mir_type *type);

// INLINES

#define report_error(code, node, format, ...)       _report(MSG_ERR, ERR_##code, (node), CARET_WORD, (format), ##__VA_ARGS__)
#define report_error_after(code, node, format, ...) _report(MSG_ERR, ERR_##code, (node), CARET_AFTER, (format), ##__VA_ARGS__)
#define report_warning(node, format, ...)           _report(MSG_WARN, 0, (node), CARET_WORD, (format), ##__VA_ARGS__)
#define report_note(node, format, ...)              _report(MSG_ERR_NOTE, 0, (node), CARET_WORD, (format), ##__VA_ARGS__)

static struct mir_var *add_global_variable(struct context *ctx, struct id *id, struct ast *node, bool is_mutable, bool is_builtin, struct mir_instr *initializer);

static inline struct mir_var *add_global_bool(struct context *ctx, struct id *id, struct ast *node, bool is_mutable, bool is_builtin, bool v) {
	return add_global_variable(ctx, id, node, is_mutable, is_builtin, create_instr_const_bool(ctx, NULL, v));
}

static inline struct mir_var *add_global_int(struct context *ctx, struct id *id, struct ast *node, bool is_mutable, bool is_builtin, struct mir_type *type, s32 v) {
	return add_global_variable(ctx, id, node, is_mutable, is_builtin, create_instr_const_int(ctx, NULL, type, v, false));
}

static inline struct mir_var *add_builtin_global_bool(struct context *ctx, struct id *id, bool is_mutable, bool v) {
	return add_global_bool(ctx, id, NULL, is_mutable, true, v);
}

static inline struct mir_var *add_builtin_global_int(struct context *ctx, struct id *id, bool is_mutable, struct mir_type *type, s32 v) {
	return add_global_int(ctx, id, NULL, is_mutable, true, type, v);
}

static inline void analyze_instr_rq(struct context *ctx, struct mir_instr *instr) {
	const struct result r = analyze_instr(ctx, instr);
	bassert(r.state == ANALYZE_PASSED);
	(void)r;
}

static inline void _report(enum builder_msg_type type, s32 code, const struct ast *node, enum builder_cur_pos cursor_position, const char *format, ...) {
	struct location *loc = node ? node->location : NULL;
	va_list          args;
	va_start(args, format);
	builder_vmsg(type, code, loc, cursor_position, format, args);
	va_end(args);
}

static inline struct ast *get_last_instruction_node(struct mir_instr_block *block) {
	if (!block->last_instr) return NULL;
	return block->last_instr->node;
}

static inline bool is_argument_unnamed_or_ignored(const struct mir_arg *arg) {
	bassert(arg);
	if (!arg->id) return true;
	return is_ignored_id(arg->id);
}

static inline void usage_check_push(struct context *ctx, struct scope_entry *entry) {
	if (builder.options->no_usage_check) return;
	bassert(entry);

	if (!entry->id) return;
	if (!entry->node) return;

	switch (entry->kind) {
	case SCOPE_ENTRY_FN:
		if (isflag(entry->as.fn->flags, FLAG_TEST_FN)) return;
		if (isflag(entry->as.fn->flags, FLAG_MAYBE_UNUSED)) return;
		if (entry->as.fn->recipe_ext) return;
		break;
	case SCOPE_ENTRY_VAR:
		if (isflag(entry->as.var->flags, FLAG_MAYBE_UNUSED)) return;
		break;
	default:
		return;
	}

	// No usage checking in general is done only for symbols in function local scope and symbols
	// in global private scope.
	struct scope *scope = entry->parent_scope;
	bassert(scope);
	if (!scope_is_subtree_of_kind(scope, SCOPE_FN) && !scope_is_subtree_of_kind(scope, SCOPE_PRIVATE)) {
		return;
	}
	arrpush(ctx->analyze->usage_check_arr, entry);
}

static inline bool can_type_mutate_comptime_to_const(struct mir_type *type) {
	bassert(type);
	switch (type->kind) {
	case MIR_TYPE_TYPE:
	case MIR_TYPE_INT:
	case MIR_TYPE_REAL:
	case MIR_TYPE_BOOL:
	case MIR_TYPE_ENUM:
	case MIR_TYPE_PLACEHOLDER:
		return true;
	case MIR_TYPE_SLICE:
		return type->data.strct.is_string_literal;

	default:
		break;
	}
	return false;
}

static inline bool can_mutate_comptime_to_const(struct context *ctx, struct mir_instr *instr) {
	bassert(isflag(instr->state, MIR_IS_ANALYZED) && "Non-analyzed instruction.");
	bassert(mir_is_comptime(instr));

	switch (instr->kind) {
	case MIR_INSTR_CONST:
	case MIR_INSTR_BLOCK:
	case MIR_INSTR_FN_PROTO:
	case MIR_INSTR_UNROLL:
		return false;
	case MIR_INSTR_CALL:
	case MIR_INSTR_ARG:
		return true;
	default:
		break;
	}

	return can_type_mutate_comptime_to_const(instr->value.type);
}

// Get struct base type if there is one.
static inline struct mir_type *get_base_type(const struct mir_type *struct_type) {
	if (struct_type->kind != MIR_TYPE_STRUCT) return NULL;
	struct mir_type *base_type = struct_type->data.strct.base_type;
	return base_type;
}

// Get base type scope if there is one.
static inline struct scope *get_base_type_scope(struct mir_type *struct_type) {
	struct mir_type *base_type = get_base_type(struct_type);
	if (!base_type) return NULL;
	if (!mir_is_composite_type(base_type)) return NULL;

	return base_type->data.strct.scope;
}

// Checks whether the input type is vargs type converting to Any (v: ...). This information might be
// useful in case we need to do some pre-scan of values to check its type completeness.
static inline bool is_vargs_converting_to_any(struct context *ctx, struct mir_type *type) {
	bassert(type);
	if (type->kind != MIR_TYPE_VARGS) return false;
	return mir_type_cmp(mir_get_struct_elem_type(type, MIR_SLICE_PTR_INDEX), ctx->builtin_types->t_Any_ptr);
}

// Determinate if type is incomplete struct type.
static inline bool is_incomplete_struct_type(const struct mir_type *type) {
	return mir_is_composite_type(type) && type->data.strct.fwd_state != MIR_TYPE_STRUCT_FWD_COMPLETE;
}

static inline bool is_incomplete_struct_type_with_base(const struct mir_type *type) {
	return mir_is_composite_type(type) && type->data.strct.fwd_state == MIR_TYPE_STRUCT_FWD_INCOMPLETE_WITH_BASE;
}

// Goes over whole struct base type structure and checks whether base types are complete. Includes
// check of the root type too.
static inline struct mir_type *is_incomplete_struct_inheritance_hierarchy(struct mir_type *type) {
	while (type) {
		if (!mir_is_composite_type(type)) return NULL;
		if (type->data.strct.fwd_state == MIR_TYPE_STRUCT_FWD_INCOMPLETE_WITH_BASE) {
			return type;
		}
		type = get_base_type(type);
	}
	return NULL;
}

// Checks whether type is complete type, checks also dependencies. In practice only composite types
// can be incomplete, but in some cases (RTTI generation) we need to check whole dependency type
// tree for completeness.
// @Performance: this function visits all nested types of structs, this can be really expensive
// eventually.
//
// The incomplete_type is optional parameter set in case it's not NULL and the function returns
// TRUE. It points to the first incomplete type found in the tree.
static struct mir_type *is_incomplete_type(struct context *ctx, struct mir_type *type) {
	zone();

	struct visited_entry {
		struct mir_type *hash;
	};

	hash_table(struct visited_entry) visited = NULL;

	mir_types_t *stack = &ctx->analyze->complete_check_type_stack;
	sarrput(stack, type);
	struct mir_type *first_incomplete_type = NULL;
	while (sarrlenu(stack)) {
		struct mir_type *top = sarrpop(stack);
		bassert(top);
		if (top->checked_and_complete) continue;
		if (is_incomplete_struct_type(top)) {
			first_incomplete_type = top;
			goto DONE;
		}
		switch (top->kind) {
		case MIR_TYPE_PTR: {
			sarrput(stack, top->data.ptr.expr);
			break;
		}
		case MIR_TYPE_ARRAY: {
			sarrput(stack, top->data.array.elem_type);
			break;
		}
		case MIR_TYPE_FN: {
			if (top->data.fn.ret_type) sarrput(stack, top->data.fn.ret_type);
			for (usize i = 0; i < sarrlenu(top->data.fn.args); ++i) {
				struct mir_arg *arg = sarrpeek(top->data.fn.args, i);
				sarrput(stack, arg->type);
			}
			break;
		}
		case MIR_TYPE_DYNARR:
		case MIR_TYPE_SLICE:
		case MIR_TYPE_STRING:
		case MIR_TYPE_VARGS:
		case MIR_TYPE_STRUCT: {
			const s32 index = tbl_lookup_index(visited, top);
			if (index != -1) break;
			struct visited_entry entry = (struct visited_entry){.hash = top};
			tbl_insert(visited, entry);
			mir_members_t *members = top->data.strct.members;
			for (usize i = 0; i < sarrlenu(members); ++i) {
				struct mir_member *member = sarrpeek(members, i);
				sarrput(stack, member->type);
			}
			break;
		}
		default:
			continue;
		}
	}
DONE:
	sarrclear(stack);
	tbl_free(visited);
	type->checked_and_complete = !first_incomplete_type;
	return_zone(first_incomplete_type);
}

static inline void lock_type_cache(struct context *ctx) {
	mtx_lock(&ctx->mir->type_cache_lock);
}

static inline void unlock_type_cache(struct context *ctx) {
	mtx_unlock(&ctx->mir->type_cache_lock);
}

static inline struct mir_type *lookup_type(struct context *ctx, hash_t hash, str_t name) {
	zone();
	mtx_lock(&ctx->mir->type_cache_lock);
	struct mir_type *type = NULL;
	const s32        i    = tbl_lookup_index_with_key(ctx->mir->type_cache, hash, name);
	if (i != -1) {
		type = ctx->mir->type_cache[i].type;
	}
	mtx_unlock(&ctx->mir->type_cache_lock);
	return_zone(type);
}

static inline void insert_type_into_cache(struct context *ctx, struct mir_type *type, str_t name) {
	zone();
	mtx_lock(&ctx->mir->type_cache_lock);
	bassert(type);
	bassert(type->id.hash != 0);
	bassert(lookup_type(ctx, type->id.hash, type->id.str) == NULL);

	struct mir_type_cache_entry entry = {
	    .hash = type->id.hash,
	    .key  = type->id.str,
	    .type = type,
	};
	tbl_insert(ctx->mir->type_cache, entry);

	mtx_unlock(&ctx->mir->type_cache_lock);
	return_zone();
}

static inline bool can_impl_convert_to(struct context *ctx, const struct mir_type *from, const struct mir_type *to) {
	bassert(from && to);
	// Anything can be converted to 'Any' type.
	if (to == ctx->builtin_types->t_Any) {
		bassert(ctx->builtin_types->t_Any && "Any type must be resolved first!");
		return true;
	}
	// Otherwise we allow only conversions to slices.
	if (to->kind != MIR_TYPE_SLICE) return false;

	to = mir_deref_type(mir_get_struct_elem_type(to, MIR_SLICE_PTR_INDEX));
	bassert(to);

	// Check if conversion is possible for given data.
	switch (from->kind) {
	case MIR_TYPE_SLICE:
	case MIR_TYPE_STRING:
	case MIR_TYPE_DYNARR: {
		from = mir_deref_type(mir_get_struct_elem_type(from, MIR_SLICE_PTR_INDEX));
		return mir_type_cmp(from, to);
	}

	case MIR_TYPE_ARRAY:
		from = from->data.array.elem_type;
		return mir_type_cmp(from, to);
	default:
		break;
	}

	return false;
}

static inline bool can_impl_cast(const struct mir_type *from, const struct mir_type *to) {
	// Here we allow implicit cast from any pointer type to bool, this breaks quite strict
	// implicit casting rules in this language, but this kind of cast can be handy because we
	// check pointer values for null very often. Until this was enabled, programmer was forced to
	// explicitly type down comparison to null.
	//
	// We should consider later if this implicit casting should not be enabled only in
	// expressions used in if statement because globally enabled implicit cast from pointer to
	// bool could be misleading sometimes. Consider calling of a function, taking as parameter
	// bool, in such case we can pass pointer to such function instead of bool without any
	// explicit information about casting.
	if (from->kind == MIR_TYPE_PTR && to->kind == MIR_TYPE_BOOL) return true;
	// Polymorph type can be casted into any other type because it can be replaced.
	if (from->kind == MIR_TYPE_POLY || to->kind == MIR_TYPE_POLY) return true;
	// Allow any casting for placeholder and to placeholder.
	if (from->kind == MIR_TYPE_PLACEHOLDER || to->kind == MIR_TYPE_PLACEHOLDER) return true;
	// Implicit cast of vargs to slice.
	if (from->kind == MIR_TYPE_VARGS && to->kind == MIR_TYPE_SLICE) {
		from = mir_get_struct_elem_type(from, MIR_SLICE_PTR_INDEX);
		to   = mir_get_struct_elem_type(to, MIR_SLICE_PTR_INDEX);
		return mir_type_cmp(from, to);
	}
	if (from->kind != to->kind) return false;

	// Check base types for structs.
	if (from->kind == MIR_TYPE_PTR) {
		from = mir_deref_type(from);
		to   = mir_deref_type(to);

		// 2025-09-23: Implicit struct pointer cast is alowed for child -> parent direction, we need
		//             complete struct types here to check base structs. Use 'is_incomplete_struct_inheritance_hierarchy'
		//             before calling this function!
		bassert(!is_incomplete_struct_type_with_base(from));

		while (from) {
			if (mir_type_cmp(from, to)) {
				return true;
			} else {
				from = get_base_type(from);
			}
		}

		return false;
	}
	if (from->kind != MIR_TYPE_INT) return false;
	if (from->data.integer.is_signed != to->data.integer.is_signed) return false;
	const s32 fb = from->data.integer.bitcount;
	const s32 tb = to->data.integer.bitcount;
	if (fb > tb) return false;
	return true;
}

static inline struct mir_instr_block *ast_current_block(struct context *ctx) {
	return ctx->codegen->current_block;
}

static inline struct mir_fn *ast_current_fn(struct context *ctx) {
	return ctx->codegen->current_block ? ctx->codegen->current_block->owner_fn : NULL;
}

static inline void terminate_block(struct mir_instr_block *block, struct mir_instr *terminator) {
	bassert(block);
	bassert(terminator);
	bassert(!block->terminal && "Block is already terminated!");
	block->terminal = terminator;
}

static inline bool is_block_terminated(struct mir_instr_block *block) {
	return block->terminal;
}

static inline bool is_current_block_terminated(struct context *ctx) {
	return ast_current_block(ctx)->terminal;
}

static inline bool is_last_instr_in_block(struct mir_instr *instr) {
	return instr->owner_block && instr->owner_block->last_instr == instr;
}

// Mutate instruction to a new kind, keeps the base, but zero init destination kind related part.
static inline void *mutate_instr(struct mir_instr *instr, enum mir_instr_kind kind) {
	bassert(instr);
	bassert(instr->kind != kind && "Attempt to mutate instruction to the same kind.");

#if BL_ASSERT_ENABLE
	bassert(instr->_orig_kind == MIR_INSTR_INVALID);
	instr->_orig_kind = instr->kind;
#endif
	instr->kind        = kind;
	const usize offset = sizeof(struct mir_instr);
	memset((u8 *)instr + offset, 0, SIZEOF_MIR_INSTR - offset);
	return instr;
}

static struct mir_instr *duplicate_instr(struct context *ctx, struct mir_instr *instr) {
	bassert(instr);
	struct mir_instr *tmp = arena_alloc(&ctx->mir_arenas->instr);
	memcpy(tmp, instr, SIZEOF_MIR_INSTR);
	tmp->id = next_inst_unique_id();
#if BL_ASSERT_ENABLE
	tmp->_orig_id = instr->id;
#endif

	bmagic_set(tmp);
	return tmp;
}

static inline struct mir_instr *unref_instr(struct mir_instr *instr) {
	if (!instr) return NULL;
	if (instr->ref_count == MIR_NO_REF_COUNTING) return instr;
	bassert(instr->ref_count > 0 && "Attempt to unref already unreferenced instruction.");
	--instr->ref_count;
	return instr;
}

static inline struct mir_instr *ref_instr(struct mir_instr *instr) {
	if (!instr) return NULL;
	if (instr->ref_count == MIR_NO_REF_COUNTING) return instr;
	++instr->ref_count;
	return instr;
}

static inline void erase_instr(struct mir_instr *instr) {
	if (!instr) return;
	if (instr->owner_block) {
		struct mir_instr_block *block = instr->owner_block;
		if (block->entry_instr == instr) block->entry_instr = instr->next;
		if (block->last_instr == instr) block->last_instr = instr->prev;
		if (block->terminal == instr) block->terminal = NULL;
	}
	if (instr->prev) instr->prev->next = instr->next;
	if (instr->next) instr->next->prev = instr->prev;

	instr->state = MIR_IS_ERASED;
}

static inline void erase_block(struct mir_instr *instr) {
	instrs_t queue = SARR_ZERO;
	sarrput(&queue, instr);
	while (sarrlenu(&queue)) {
		struct mir_instr *block = sarrpop(&queue);
		bassert(block);
		bassert(block->kind == MIR_INSTR_BLOCK && "Use erase_instr instead.");
		bassert(block->ref_count == 0 && "Cannot erase referenced block!");
		erase_instr(block);
		struct mir_instr *terminal = ((struct mir_instr_block *)block)->terminal;
		if (!terminal) continue;
		switch (terminal->kind) {
		case MIR_INSTR_BR: {
			struct mir_instr_br *br = (struct mir_instr_br *)terminal;
			if (unref_instr(&br->then_block->base)->ref_count == 0) {
				sarrput(&queue, &br->then_block->base);
			}
			break;
		}
		case MIR_INSTR_COND_BR: {
			struct mir_instr_cond_br *br = (struct mir_instr_cond_br *)terminal;
			if (unref_instr(&br->then_block->base)->ref_count == 0) {
				sarrput(&queue, &br->then_block->base);
			}
			if (unref_instr(&br->else_block->base)->ref_count == 0) {
				sarrput(&queue, &br->else_block->base);
			}
			break;
		}
		case MIR_INSTR_SWITCH: {
			struct mir_instr_switch *sw = (struct mir_instr_switch *)terminal;
			bassert(sw->cases);
			for (usize i = 0; i < sarrlenu(sw->cases); ++i) {
				struct mir_switch_case *c = &sarrpeek(sw->cases, i);
				if (unref_instr(&c->block->base)->ref_count == 0) {
					sarrput(&queue, &c->block->base);
				}
			}
			break;
		}
		default:
			bassert(false && "Unhandled terminal instruction!");
			break;
		}
	}
	sarrfree(&queue);
}

static inline void insert_instr_after(struct mir_instr *after, struct mir_instr *instr) {
	bassert(after && instr);

	struct mir_instr_block *block = after->owner_block;

	instr->next = after->next;
	instr->prev = after;
	if (after->next) after->next->prev = instr;
	after->next = instr;

	instr->owner_block = block;
	if (block->last_instr == after) instr->owner_block->last_instr = instr;
}

static inline void insert_instr_before(struct mir_instr *before, struct mir_instr *instr) {
	bassert(before && instr);

	bassert(before->state != MIR_IS_ERASED && "Attempt to insert instruction before erased one!");
	struct mir_instr_block *block = before->owner_block;

	instr->next = before;
	instr->prev = before->prev;
	if (before->prev) before->prev->next = instr;
	before->prev = instr;

	instr->owner_block = block;
	if (block->entry_instr == before) instr->owner_block->entry_instr = instr;
}

static inline void push_into_gscope(struct context *ctx, struct mir_instr *instr) {
	bassert(instr);
	spl_lock(&ctx->mir->global_instrs_lock);
	arrput(ctx->mir->global_instrs, instr);
	spl_unlock(&ctx->mir->global_instrs_lock);
}

static inline void add_phi_income(struct mir_instr_phi *phi, struct mir_instr *value, struct mir_instr_block *block) {
	bassert(value && block);
	const s32 index = phi->num;
	bassert(index < (s32)static_arrlenu(phi->incoming_values));

	bassert(phi->incoming_values[index] == NULL);
	bassert(phi->incoming_blocks[index] == NULL);
	phi->incoming_values[index] = ref_instr(value);
	phi->incoming_blocks[index] = (struct mir_instr_block *)ref_instr(&block->base);
	++phi->num;
}

// =================================================================================================
// Analyze stack manipulation tools
// =================================================================================================

// Get current analyze stack.
#define analyze_current(ctx) ((ctx)->analyze->stack[(ctx)->analyze->si])
// Swap analyze stacks and return previous index.
#define analyze_swap(ctx)          ((ctx)->analyze->si ^= 1, (ctx)->analyze->si ^ 1)
#define analyze_pending_count(ctx) (arrlenu((ctx)->analyze->stack[0]) + arrlenu((ctx)->analyze->stack[1]))

static int         push_count = 0;
static inline void analyze_schedule(struct context *ctx, struct mir_instr *instr) {
	bassert(instr);
	mtx_lock(&ctx->analyze->stack_lock);
	++push_count;
	arrput(analyze_current(ctx), instr);
	mtx_unlock(&ctx->analyze->stack_lock);
}

static inline void analyze_notify_provided(struct context *ctx, hash_t hash) {
	bcheck_main_thread();
	const s32 index = tbl_lookup_index(ctx->analyze->waiting, hash);
	if (index == -1) return; // No one is waiting for this...

	instrs_t *wq = &ctx->analyze->waiting[index].value;
	bassert(wq);

	for (usize i = 0; i < sarrlenu(wq); ++i) {
		analyze_schedule(ctx, sarrpeek(wq, i));
	}

	// Also clear element content!
	sarrfree(wq);
	tbl_erase(ctx->analyze->waiting, hash);
}
// =================================================================================================

#define unique_name(C, P) _unique_name(C, (P).ptr, (P).len)
static inline str_t _unique_name(struct context *ctx, char *prefix_ptr, s32 prefix_len) {
	zone();
	static u64  ui  = 0;
	const str_t tmp = make_str(prefix_ptr, prefix_len);
	return_zone(scprint(ctx->string_cache, "{str}.{u64}", tmp, ui++));
}

static inline bool is_builtin(struct ast *ident, enum builtin_id_kind kind) {
	if (!ident) return false;
	return ident->data.ident.id.hash == builtin_ids[kind].hash;
}

static enum builtin_id_kind get_builtin_kind(struct ast *ident) {
	if (!ident) return false;
	bassert(ident->kind == AST_IDENT);
	// @PERFORMANCE: Eventually use hash table.
	for (u32 i = 0; i < static_arrlenu(builtin_ids); ++i) {
		if (builtin_ids[i].hash == ident->data.ident.id.hash) {
			return i;
		}
	}
	return BUILTIN_ID_NONE;
}

static inline void set_current_block(struct context *ctx, struct mir_instr_block *block) {
	if (block && block->owner_fn) set_block_insertion_cursor(block);
	ctx->codegen->current_block = block;
}

struct mir_insertion_context {
	struct mir_instr_block *start_block;
	struct mir_instr       *terminator;
	struct mir_instr       *continue_instr;
	struct mir_codegen     *prev_codegen;

	u64 insertion_boundary_id;
};

static inline void insertion_begin(struct context *ctx, struct mir_insertion_context *ictx, struct mir_instr *after_instr, struct mir_codegen *codegen) {
	bassert(codegen);

	struct mir_instr_block *block = after_instr->owner_block;
	bassert(block);

	// Swap generation context to pretend we're in original context.
	ictx->prev_codegen          = swap_current_codegen(ctx, codegen);
	ictx->start_block           = block;
	ictx->terminator            = block->terminal;
	ictx->insertion_boundary_id = next_inst_unique_id();
	// Erase previous terminator so newly added instruction does not land in .unreachable block.
	erase_instr(ictx->terminator);

	ictx->continue_instr = after_instr->next;

	// Reset start block for append of new instructions. Note this might be in the middle.
	// Thus we need to store original terminator, and continue instruction, these will be added back
	// after insertion is done.
	block->terminal   = NULL;
	block->last_instr = after_instr;

	// @Note 2026-02-02: We have to use block in which insertion instruction live, because it might get changed due to
	//                   previous insetions.
	set_current_block(ctx, block);
	set_block_insertion_cursor(block);
}

static inline void insertion_end(struct context *ctx, struct mir_insertion_context *ictx) {
	while (ictx->continue_instr) {
		// @Node 2026-01-26: Defer insert instruction might land in .unreachable block, this will produce false-positive
		//                   warnings even if there is no actual unreachable code following this instruction. Thus we
		//                   skip it here in case the current block is terminated -> unreachable block will be created on
		//                   `append_current_block` call.
		if (ictx->continue_instr->kind == MIR_INSTR_DEFER_INSERT && is_block_terminated(ictx->continue_instr->owner_block)) {
			ictx->continue_instr = ictx->continue_instr->next;
			erase_instr(ictx->continue_instr);
			continue;
		}
		append_current_block(ctx, ictx->continue_instr);
		ictx->continue_instr = ictx->continue_instr->next;
	}

	struct mir_instr_block *end_block = ast_current_block(ctx);
	if (!is_block_terminated(end_block) && ictx->terminator) {
		append_current_block(ctx, ictx->terminator);
		terminate_block(end_block, ictx->terminator);
	}

	// @Note 2026-01-27: This mapping is needed due to phi instruction, since we can insert any arbitrary code,
	//                   we might end up with different block structure after insertion. Thus any phi instruction
	//                   after insertion must adjust income blocks.
	if (ictx->start_block != end_block) {
		struct mir_fn *fn    = ictx->start_block->owner_fn;
		const s32      index = tbl_lookup_index(fn->phi_block_mapping, ictx->start_block);
		if (index == -1) {
			struct block_entry entry = {
			    .hash                  = ictx->start_block,
			    .value                 = end_block,
			    .insertion_boundary_id = ictx->insertion_boundary_id,
			};
			tbl_insert(fn->phi_block_mapping, entry);
		} else {
			fn->phi_block_mapping[index].value                 = end_block;
			fn->phi_block_mapping[index].insertion_boundary_id = ictx->insertion_boundary_id;
		}
	}

	swap_current_codegen(ctx, ictx->prev_codegen);
}

static inline void error_types(struct context *ctx, struct mir_type *from, struct mir_type *to, struct ast *node, const char *msg) {
	bassert(from && to);
	if (!msg) msg = "No implicit cast for type given: '%s' and required: '%s'.";
	str_buf_t tmp_from = mir_type2str(from, /* prefer_name */ true);
	str_buf_t tmp_to   = mir_type2str(to, /* prefer_name */ true);
	report_error(INVALID_TYPE, node, msg, str_buf_to_c(tmp_from), str_buf_to_c(tmp_to));
	put_tmp_str(tmp_from);
	put_tmp_str(tmp_to);
}

static inline void commit_fn(struct context *ctx, struct mir_fn *fn) {
	struct id *id = fn->id;
	bassert(id);
	struct scope_entry *entry = fn->scope_entry;
	bmagic_assert(entry);
	bassert(entry->kind == SCOPE_ENTRY_INCOMPLETE);
	entry->kind  = SCOPE_ENTRY_FN;
	entry->as.fn = fn;
	analyze_notify_provided(ctx, id->hash);
	usage_check_push(ctx, entry);
}

static inline void commit_variant(struct context UNUSED(*ctx), struct mir_variant *variant) {
	struct scope_entry *entry = variant->entry;
	bmagic_assert(entry);
	bassert(entry->kind == SCOPE_ENTRY_INCOMPLETE);
	entry->kind       = SCOPE_ENTRY_VARIANT;
	entry->as.variant = variant;
}

static inline void commit_member(struct context UNUSED(*ctx), struct mir_member *member) {
	struct scope_entry *entry = member->entry;
	bmagic_assert(entry);

	// Do not commit void entries
	if (entry->kind == SCOPE_ENTRY_UNNAMED) return;
	bassert(entry->kind == SCOPE_ENTRY_INCOMPLETE);

	entry->kind      = SCOPE_ENTRY_MEMBER;
	entry->as.member = member;
}

static inline void commit_var(struct context *ctx, struct mir_var *var, const bool check_usage) {
	struct id          *id    = var->id;
	struct scope_entry *entry = var->entry;
	bassert(id);
	bmagic_assert(entry);

	// Do not commit void entries
	if (entry->kind == SCOPE_ENTRY_UNNAMED) return;

	entry->kind   = SCOPE_ENTRY_VAR;
	entry->as.var = var;
	if (isflag(var->iflags, MIR_VAR_GLOBAL) || var->value.is_comptime) analyze_notify_provided(ctx, id->hash);
	if (check_usage) usage_check_push(ctx, entry);
}

// Provide builtin type. Register & commit.
static inline void provide_builtin_type(struct context *ctx, struct mir_type *type) {
	struct scope_entry *entry = register_symbol(ctx, NULL, type->user_id, ctx->assembly->gscope, true);

	if (!entry) return;
	bassert(entry->kind != SCOPE_ENTRY_UNNAMED);
	entry->kind    = SCOPE_ENTRY_TYPE;
	entry->as.type = type;
}

static inline void provide_builtin_member(struct context *ctx, struct scope *scope, struct mir_member *member, bool commit) {
	struct scope_entry *entry = register_symbol(ctx, NULL, member->id, scope, true);
	if (!entry) return;

	bassert(entry->kind != SCOPE_ENTRY_UNNAMED);
	member->entry = entry;

	if (!commit) return;
	commit_member(ctx, member);
}

static inline void provide_builtin_variant(struct context *ctx, struct scope *scope, struct mir_variant *variant) {
	struct scope_entry *entry = register_symbol(ctx, NULL, variant->id, scope, true);
	if (!entry) return;
	bassert(entry->kind != SCOPE_ENTRY_UNNAMED);
	entry->kind       = SCOPE_ENTRY_VARIANT;
	entry->as.variant = variant;
	variant->entry    = entry;
}

static inline bool is_load_needed(const struct mir_instr *instr) {
	if (!instr) return false;
	if (!mir_is_pointer_type(instr->value.type)) return false;

	switch (instr->kind) {
	case MIR_INSTR_ARG:
	case MIR_INSTR_UNOP:
	case MIR_INSTR_CONST:
	case MIR_INSTR_BINOP:
	case MIR_INSTR_CALL:
	case MIR_INSTR_ADDROF:
	case MIR_INSTR_TYPE_ARRAY:
	case MIR_INSTR_TYPE_FN:
	case MIR_INSTR_TYPE_FN_GROUP:
	case MIR_INSTR_TYPE_PTR:
	case MIR_INSTR_TYPE_STRUCT:
	case MIR_INSTR_TYPE_DYNARR:
	case MIR_INSTR_CAST:
	case MIR_INSTR_DECL_MEMBER:
	case MIR_INSTR_TYPE_INFO:
	case MIR_INSTR_CALL_LOC:
	case MIR_INSTR_COMPOUND:
	case MIR_INSTR_SIZEOF:
	case MIR_INSTR_DESIGNATOR:
	case MIR_INSTR_PHI:
		return false;

	case MIR_INSTR_LOAD: {
		// @HACK: this solves problem with user-level dereference of pointer to pointer
		// values. We get s32 vs *s32 type mismatch without this.
		//
		// Ex.: j : *s32 = @(cast(**s32) i_ptr_ptr);
		//
		// But I'm not 100% sure that this didn't break something else...
		//
		struct mir_instr_load *load = (struct mir_instr_load *)instr;
		return load->is_deref && is_load_needed(load->src);
	}

	default:
		break;
	}

	return true;
}

static inline bool is_to_any_needed(struct context *ctx, struct mir_instr *src, struct mir_type *dest_type) {
	if (!dest_type || !src) return false;
	struct mir_type *any_type = lookup_builtin_type(ctx, BUILTIN_ID_ANY);
	bassert(any_type);

	if (dest_type != any_type) return false;

	struct mir_type *src_type = src->value.type;
	if (is_load_needed(src)) {
		if (mir_deref_type(src_type) == any_type) return false;
	}

	return src_type != any_type;
}

struct mir_type *create_type(struct context *ctx, enum mir_type_kind kind, struct id *user_id) {
	struct mir_type *type = arena_alloc(&ctx->mir_arenas->type);
	bmagic_set(type);
	type->kind    = kind;
	type->user_id = user_id;
	return type;
}

struct mir_codegen *duplicate_codegen(struct context *ctx, struct mir_codegen *orig) {
	struct mir_codegen *codegen = arena_alloc(&ctx->mir_arenas->codegen);
	if (!orig) return codegen;
	memcpy(codegen, orig, sizeof(*codegen));
	return codegen;
}

struct mir_codegen *swap_current_codegen(struct context *ctx, struct mir_codegen *codegen) {
	bassert(codegen);
	struct mir_codegen *tmp = ctx->codegen;
	ctx->codegen            = codegen;
	return tmp;
}

struct scope_entry *register_symbol(struct context *ctx, struct ast *node, struct id *id, struct scope *scope, bool is_builtin) {
	zone();
	bassert(id && "Missing symbol ID.");
	bassert(scope && "Missing entry scope.");
	// Do not register explicitly unused symbol!!!
	if (is_ignored_id(id)) {
		bassert(!is_builtin);
		return_zone(ctx->analyze->unnamed_entry);
	}

	scope_lock(scope);
	const hash_t scope_layer = ctx->codegen->current_scope_layer;

	scope_lookup_args_t lookup_args = {
	    .layer = scope_layer,
	    .id    = id,
	};

	struct scope_entry *collision = NULL;
	scope_lookup(ctx->assembly, scope, &lookup_args, &collision, 1);

	if (collision && scope->kind == SCOPE_PRIVATE) {
		const bool collision_in_same_unit = (node ? node->location->unit : NULL) == (collision->node ? collision->node->location->unit : NULL);
		if (!collision_in_same_unit) collision = NULL;
	}

	if (collision) {
		scope_unlock(scope);

		char *err_msg = (collision->is_builtin || is_builtin)
		                    ? "Symbol name reserved by compiler '" STR_FMT "'."
		                    : "Duplicate symbol '" STR_FMT "' found.";
		report_error(DUPLICATE_SYMBOL, node, err_msg, STR_ARG(id->str));
		if (collision->node) {
			report_note(collision->node, "Previous declaration found here.");
		}
		return_zone(NULL);
	}

	// no collision
	struct scope_entry *entry = scope_create_entry(ctx->scope_thread_local, .id = id, .node = node, .is_builtin = is_builtin);
	scope_insert(scope, scope_layer, entry);

	scope_unlock(scope);
	return_zone(entry);
}

struct mir_type *lookup_builtin_type(struct context *ctx, enum builtin_id_kind kind) {
	bcheck_main_thread();

	struct id    *id    = &builtin_ids[kind];
	struct scope *scope = ctx->assembly->gscope;

	struct scope_entry *found = NULL;
	scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
	                                       .id      = id,
	                                       .in_tree = true,
	                                   },
	             &found,
	             1);

	if (!found) babort("Missing compiler internal symbol '" STR_FMT "'", STR_ARG(id->str));
	if (found->kind == SCOPE_ENTRY_INCOMPLETE) return NULL;

	if (!found->is_builtin) {
		report_warning(found->node, "Builtins used by compiler must have '#compiler' flag!");
	}

	bassert(found->kind == SCOPE_ENTRY_VAR);
	struct mir_var *var = found->as.var;
	bassert(var && var->value.is_comptime && var->value.type->kind == MIR_TYPE_TYPE);
	struct mir_type *var_type = MIR_CEV_READ_AS(struct mir_type *, &var->value);
	bmagic_assert(var_type);

	// Wait when internal is not complete!
	if (is_incomplete_struct_type(var_type)) {
		return NULL;
	}

	return var_type;
}

struct mir_fn *lookup_builtin_fn(struct context *ctx, enum builtin_id_kind kind) {
	bcheck_main_thread();

	struct id    *id    = &builtin_ids[kind];
	struct scope *scope = ctx->assembly->gscope;

	struct scope_entry *found = NULL;
	scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
	                                       .id      = id,
	                                       .in_tree = true,
	                                   },
	             &found,
	             1);

	if (!found) babort("Missing compiler internal symbol '" STR_FMT "'", STR_ARG(id->str));
	if (found->kind == SCOPE_ENTRY_INCOMPLETE) return NULL;

	if (!found->is_builtin) {
		report_warning(found->node, "Builtins used by compiler must have '#compiler' flag!");
	}

	bassert(found->kind == SCOPE_ENTRY_FN);
	ref_instr(found->as.fn->prototype);
	return found->as.fn;
}

struct id *lookup_builtins_rtti(struct context *ctx) {
#define LOOKUP_TYPE(N, K) \
	if (!bt->t_Type##N) { \
		bt->t_Type##N = lookup_builtin_type(ctx, BUILTIN_ID_TYPE_##K); \
		if (!bt->t_Type##N) { \
			return &builtin_ids[BUILTIN_ID_TYPE_##K]; \
		} \
	} \
	(void)0
	if (ctx->builtin_types->is_rtti_ready) return NULL;
	struct builtin_types *bt = ctx->builtin_types;

	LOOKUP_TYPE(Kind, KIND);
	LOOKUP_TYPE(Info, INFO);
	LOOKUP_TYPE(InfoInt, INFO_INT);
	LOOKUP_TYPE(InfoReal, INFO_REAL);
	LOOKUP_TYPE(InfoPtr, INFO_PTR);
	LOOKUP_TYPE(InfoEnum, INFO_ENUM);
	LOOKUP_TYPE(InfoEnumVariant, INFO_ENUM_VARIANT);
	LOOKUP_TYPE(InfoArray, INFO_ARRAY);
	LOOKUP_TYPE(InfoStruct, INFO_STRUCT);
	LOOKUP_TYPE(InfoStructMember, INFO_STRUCT_MEMBER);
	LOOKUP_TYPE(InfoFn, INFO_FN);
	LOOKUP_TYPE(InfoFnArg, INFO_FN_ARG);
	LOOKUP_TYPE(InfoType, INFO_TYPE);
	LOOKUP_TYPE(InfoVoid, INFO_VOID);
	LOOKUP_TYPE(InfoBool, INFO_BOOL);
	LOOKUP_TYPE(InfoNull, INFO_NULL);
	LOOKUP_TYPE(InfoString, INFO_STRING);
	LOOKUP_TYPE(InfoStructMember, INFO_STRUCT_MEMBER);
	LOOKUP_TYPE(InfoEnumVariant, INFO_ENUM_VARIANT);
	LOOKUP_TYPE(InfoFnArg, INFO_FN_ARG);
	LOOKUP_TYPE(InfoFnGroup, INFO_FN_GROUP);

	bt->t_TypeInfo_ptr   = create_type_ptr(ctx, bt->t_TypeInfo);
	bt->t_TypeInfoFn_ptr = create_type_ptr(ctx, bt->t_TypeInfoFn);

	bt->t_TypeInfo_slice              = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, bt->t_TypeInfo_ptr, false);
	bt->t_TypeInfoStructMembers_slice = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, create_type_ptr(ctx, bt->t_TypeInfoStructMember), false);
	bt->t_TypeInfoEnumVariants_slice  = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, create_type_ptr(ctx, bt->t_TypeInfoEnumVariant), false);
	bt->t_TypeInfoFnArgs_slice        = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, create_type_ptr(ctx, bt->t_TypeInfoFnArg), false);
	bt->t_TypeInfoFn_ptr_slice        = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, create_type_ptr(ctx, bt->t_TypeInfoFn_ptr), false);

	bt->is_rtti_ready = true;
	return NULL;
#undef LOOKUP_TYPE
}

struct id *lookup_builtins_any(struct context *ctx) {
	if (ctx->builtin_types->is_any_ready) return NULL;
	ctx->builtin_types->t_Any = lookup_builtin_type(ctx, BUILTIN_ID_ANY);
	if (!ctx->builtin_types->t_Any) {
		return &builtin_ids[BUILTIN_ID_ANY];
	}
	ctx->builtin_types->t_Any_ptr    = create_type_ptr(ctx, ctx->builtin_types->t_Any);
	ctx->builtin_types->is_any_ready = true;
	return NULL;
}

struct id *lookup_builtins_error(struct context *ctx) {
	if (ctx->builtin_types->is_error_ready) return NULL;
	ctx->builtin_types->t__Error = lookup_builtin_type(ctx, BUILTIN_ID_ERROR);
	if (!ctx->builtin_types->t__Error) {
		return &builtin_ids[BUILTIN_ID_ERROR];
	}
	ctx->builtin_types->t__Error_ptr = create_type_ptr(ctx, ctx->builtin_types->t__Error);
	ctx->builtin_types->is_any_ready = true;
	return NULL;
}

struct id *lookup_builtins_test_cases(struct context *ctx) {
	if (ctx->builtin_types->is_test_cases_ready) return NULL;
	ctx->builtin_types->t_TestCase = lookup_builtin_type(ctx, BUILTIN_ID_TYPE_TEST_CASES);
	if (!ctx->builtin_types->t_TestCase) {
		return &builtin_ids[BUILTIN_ID_TYPE_TEST_CASES];
	}
	ctx->builtin_types->t_TestCases_slice = create_type_slice(ctx, MIR_TYPE_SLICE, NULL, create_type_ptr(ctx, ctx->builtin_types->t_TestCase), false);
	return NULL;
}

struct id *lookup_builtins_code_loc(struct context *ctx) {
	if (ctx->builtin_types->t_CodeLocation) return NULL;
	ctx->builtin_types->t_CodeLocation = lookup_builtin_type(ctx, BUILTIN_ID_TYPE_CALL_LOCATION);
	if (!ctx->builtin_types->t_CodeLocation) {
		return &builtin_ids[BUILTIN_ID_TYPE_CALL_LOCATION];
	}
	ctx->builtin_types->t_CodeLocation_ptr = create_type_ptr(ctx, ctx->builtin_types->t_CodeLocation);
	return NULL;
}

struct scope_entry *lookup_composit_member(struct context *ctx, struct mir_type *type, struct id *rid, struct mir_type **out_base_type) {
	bcheck_main_thread();

	bassert(type);
	bassert(mir_is_composite_type(type) && "Expected composite type!");

	struct scope       *scope = type->data.strct.scope;
	struct scope_entry *found = NULL;

	while (true) {
		const hash_t scope_layer = type->data.strct.scope_layer;

		scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
		                                       .layer = scope_layer,
		                                       .id    = rid,
		                                   },
		             &found,
		             1);
		if (found) break;
		scope = get_base_type_scope(type);
		type  = get_base_type(type);
		if (!scope) break;
	}
	if (out_base_type) *out_base_type = type;
	return found;
}

struct mir_var *add_global_variable(struct context *ctx, struct id *id, struct ast *node, bool is_mutable, bool is_builtin, struct mir_instr *initializer) {
	bassert(initializer);
	struct scope     *scope    = ctx->assembly->gscope;
	struct mir_instr *decl_var = append_instr_decl_var(ctx,
	                                                   .id         = id,
	                                                   .scope      = scope,
	                                                   .is_mutable = is_mutable,
	                                                   .builtin_id = BUILTIN_ID_NONE,
	                                                   .node       = node);

	struct mir_instr_block *prev_block = ast_initializer_block_begin(ctx, NULL);
	{
		append_current_block(ctx, initializer);
		append_instr_set_initializer(ctx, NULL, decl_var, initializer);
	}
	ast_initializer_block_end(ctx, prev_block);

	struct mir_var *var = ((struct mir_instr_decl_var *)decl_var)->var;
	var->entry          = register_symbol(ctx, node, id, scope, is_builtin);
	return var;
}

struct mir_type *create_type_type(struct context *ctx) {
	struct id       *user_id = &builtin_ids[BUILTIN_ID_TYPE_TYPE];
	struct mir_type *tmp     = create_type(ctx, MIR_TYPE_TYPE, user_id);
	tmp->id                  = *user_id;
	tmp->can_use_cache       = true;
	type_init_llvm_dummy(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_named_scope(struct context *ctx) {
	struct id       *user_id = &builtin_ids[BUILTIN_ID_TYPE_NAMED_SCOPE];
	struct mir_type *tmp     = create_type(ctx, MIR_TYPE_NAMED_SCOPE, user_id);
	tmp->id                  = *user_id;
	tmp->can_use_cache       = true;
	type_init_llvm_dummy(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_void(struct context *ctx) {
	struct id       *user_id = &builtin_ids[BUILTIN_ID_TYPE_VOID];
	struct mir_type *tmp     = create_type(ctx, MIR_TYPE_VOID, user_id);
	tmp->id                  = *user_id;
	tmp->can_use_cache       = true;

	type_init_llvm_void(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_bool(struct context *ctx) {
	struct id       *user_id = &builtin_ids[BUILTIN_ID_TYPE_BOOL];
	struct mir_type *tmp     = create_type(ctx, MIR_TYPE_BOOL, user_id);
	tmp->id                  = *user_id;
	tmp->can_use_cache       = true;

	type_init_llvm_bool(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_int(struct context *ctx, struct id *user_id, s32 bitcount, bool is_signed) {
	bassert(user_id);
	bassert(user_id->hash);
	bassert(bitcount > 0);

	struct mir_type *tmp        = create_type(ctx, MIR_TYPE_INT, user_id);
	tmp->data.integer.bitcount  = bitcount;
	tmp->data.integer.is_signed = is_signed;
	tmp->id                     = *user_id;
	tmp->can_use_cache          = true;

	type_init_llvm_int(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_real(struct context *ctx, struct id *user_id, s32 bitcount) {
	bassert(user_id);
	bassert(bitcount > 0);
	struct mir_type *tmp    = create_type(ctx, MIR_TYPE_REAL, user_id);
	tmp->data.real.bitcount = bitcount;
	tmp->id                 = *user_id;
	tmp->can_use_cache      = true;

	type_init_llvm_real(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_null(struct context *ctx, struct mir_type *base_type) {
	bassert(base_type);
	// @Cleanup: this caching really doesn't work.
	const bool       is_cached = base_type->can_use_cache;
	struct mir_type *tmp;

	str_buf_t name = get_tmp_str();
	str_buf_append(&name, cstr("n."));
	str_buf_append(&name, base_type->id.str);

	hash_t hash = strhash(name);
	if (is_cached) {
		lock_type_cache(ctx);
		tmp = lookup_type(ctx, hash, str_buf_view(name));
		if (tmp) {
			bassert(tmp->kind == MIR_TYPE_NULL);
			unlock_type_cache(ctx);
			goto DONE;
		}
	}

	tmp                      = create_type(ctx, MIR_TYPE_NULL, &builtin_ids[BUILTIN_ID_NULL]);
	tmp->id.str              = scdup2(ctx->string_cache, name);
	tmp->id.hash             = hash;
	tmp->data.null.base_type = base_type;
	tmp->can_use_cache       = base_type->can_use_cache;

	type_init_llvm_null(ctx, tmp);

	if (is_cached) {
		insert_type_into_cache(ctx, tmp, str_buf_view(name));
		unlock_type_cache(ctx);
	}

DONE:
	put_tmp_str(name);
	return tmp;
}

struct mir_type *create_type_ptr(struct context *ctx, struct mir_type *src_type) {
	bassert(src_type && "Invalid src type for pointer type.");
	const bool       is_cached = src_type->can_use_cache;
	struct mir_type *tmp;

	str_buf_t name = get_tmp_str();
	str_buf_append(&name, cstr("p."));
	str_buf_append(&name, src_type->id.str);

	hash_t hash = strhash(name);
	if (is_cached) {
		lock_type_cache(ctx);
		tmp = lookup_type(ctx, hash, str_buf_view(name));
		if (tmp) {
			bassert(tmp->kind == MIR_TYPE_PTR);
			unlock_type_cache(ctx);
			goto DONE;
		}
	}

	tmp                = create_type(ctx, MIR_TYPE_PTR, NULL);
	tmp->id.str        = scdup2(ctx->string_cache, name);
	tmp->id.hash       = hash;
	tmp->data.ptr.expr = src_type;
	tmp->can_use_cache = src_type->can_use_cache;

	type_init_llvm_ptr(ctx, tmp);
	if (is_cached) {
		insert_type_into_cache(ctx, tmp, str_buf_view(name));
		unlock_type_cache(ctx);
	}

DONE:
	put_tmp_str(name);
	return tmp;
}

// Note that the poly type keeps the user name for identification and debugging.
struct mir_type *create_type_poly(struct context *ctx, struct id *user_id, bool is_master) {
	bassert(user_id);

	str_buf_t name = get_tmp_str();
	str_buf_append_fmt(&name, "?{s}.{str}", is_master ? "M" : "S", user_id->str);

	hash_t hash = strhash(name);

	lock_type_cache(ctx);
	struct mir_type *tmp = lookup_type(ctx, hash, str_buf_view(name));
	if (tmp) {
		bassert(tmp->kind == MIR_TYPE_POLY);
		goto DONE;
	}

	tmp          = create_type(ctx, MIR_TYPE_POLY, user_id);
	tmp->id.str  = scdup2(ctx->string_cache, name);
	tmp->id.hash = hash;

	// We need to distinguish polymorph types as masters and slaves + we have unique user name for
	// error reports, this information is fully in the hash, so we can cache them.
	tmp->can_use_cache = true;

	tmp->data.poly.is_master = is_master;

	type_init_llvm_dummy(ctx, tmp);
	insert_type_into_cache(ctx, tmp, str_buf_view(name));
DONE:
	unlock_type_cache(ctx);
	put_tmp_str(name);
	return tmp;
}

struct mir_type *create_type_placeholder(struct context *ctx) {
	// We call this only once and then reuse the type, no need to use cache here.

	str_t  name = cstr("@");
	hash_t hash = strhash(name);

	struct mir_type *tmp = create_type(ctx, MIR_TYPE_PLACEHOLDER, &builtin_ids[BUILTIN_ID_TYPE_PLACEHOLDER]);
	tmp->id.str          = scdup2(ctx->string_cache, name);
	tmp->id.hash         = hash;

	type_init_llvm_dummy(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_inferred(struct context *ctx) {
	// We call this only once and then reuse the type, no need to use cache here.

	str_t  name = cstr("$");
	hash_t hash = strhash(name);

	struct mir_type *tmp = create_type(ctx, MIR_TYPE_INFERRED, &builtin_ids[BUILTIN_ID_TYPE_INFERRED]);
	tmp->id.str          = scdup2(ctx->string_cache, name);
	tmp->id.hash         = hash;

	type_init_llvm_dummy(ctx, tmp);
	return tmp;
}

struct mir_type *create_type_fn(struct context *ctx, create_type_fn_args_t *args) {
	struct mir_type *ret_type = args->ret_type ? args->ret_type : ctx->builtin_types->t_void;

	// @Incomplete 2026-11-10: Caching
	//
	// After changes done in this commit, the type info generation is direclty connected to the type caching mechanism,
	// since function types have caching disabled in all cases we cannot match them like `ptr_to_fn_info == typeinfo(*fn(s32))`.
	// Every function gets it's own type and new type info record in case it's generated.
	//
	// We might consider some caching here, but keep in mind what actually type info contains! It's not just about matching
	// the type signature, it stores also member names...
	//
	// fn (x: s32) vs fn (y: s32) cannot produce the same type information!!!
	//
	// I fact those are not the same type from type info pov, but might be from type system pov? IDK

	str_buf_t name = get_tmp_str();
	str_buf_append(&name, cstr("f.("));
	for (usize i = 0; i < sarrlenu(args->args); ++i) {
		struct mir_arg *arg = sarrpeek(args->args, i);
		str_buf_append(&name, arg->type->id.str);
		if (i != sarrlenu(args->args) - 1) {
			str_buf_append(&name, cstr(","));
		}
	}
	str_buf_append(&name, cstr(")"));
	const hash_t argument_hash = strhash(name);

	str_buf_append(&name, ret_type->id.str);
	const hash_t hash = strhash(name);

	struct mir_type *tmp          = create_type(ctx, MIR_TYPE_FN, args->id);
	tmp->id.str                   = scdup2(ctx->string_cache, name);
	tmp->id.hash                  = hash;
	tmp->data.fn.args             = args->args;
	tmp->data.fn.ret_type         = ret_type;
	tmp->data.fn.builtin_id       = BUILTIN_ID_NONE;
	tmp->data.fn.is_vargs         = args->is_vargs;
	tmp->data.fn.has_default_args = args->has_default_args;
	tmp->data.fn.is_polymorph     = args->is_polymorph;
	tmp->data.fn.argument_hash    = argument_hash;

	type_init_llvm_fn(ctx, tmp);
	put_tmp_str(name);
	return tmp;
}

struct mir_type *create_type_fn_group(struct context *ctx, struct id *user_id, mir_types_t *variants) {
	bassert(sarrlenu(variants));

	str_buf_t name = get_tmp_str();
	str_buf_append(&name, cstr("f.{"));
	// Note we use function hashses directly to have smaller strings processed...
	for (usize i = 0; i < sarrlenu(variants); ++i) {
		struct mir_type *variant = sarrpeek(variants, i);
		str_buf_append_fmt(&name, "{u32}", variant->id.hash);
		if (i != sarrlenu(variants) - 1) {
			str_buf_append(&name, cstr(","));
		}
	}
	str_buf_append(&name, cstr("}"));

	// No caching here...

	struct mir_type *tmp        = create_type(ctx, MIR_TYPE_FN_GROUP, user_id);
	tmp->id.hash                = strhash(name);
	tmp->id.str                 = scdup2(ctx->string_cache, name);
	tmp->data.fn_group.variants = variants;

	type_init_llvm_dummy(ctx, tmp);

	put_tmp_str(name);
	return tmp;
}

struct mir_type *create_type_array(struct context *ctx, struct id *user_id, struct mir_type *elem_type, s64 len) {
	bassert(elem_type);

	struct mir_type *result;

	const bool can_use_cache = elem_type->can_use_cache;

	str_buf_t name = get_tmp_str();

	const str_t elem_type_name = elem_type->id.str;
	str_buf_append_fmt(&name, "{u64}.{str}", (unsigned long long)len, elem_type_name);

	const hash_t hash = strhash(name);

	if (can_use_cache) {
		lock_type_cache(ctx);
		result = lookup_type(ctx, hash, str_buf_view(name));
		if (result) {
			bassert(result->kind == MIR_TYPE_ARRAY);
			unlock_type_cache(ctx);
			goto DONE;
		}
	}

	result                       = create_type(ctx, MIR_TYPE_ARRAY, user_id);
	result->id.hash              = hash;
	result->id.str               = scdup2(ctx->string_cache, name);
	result->data.array.elem_type = elem_type;
	result->data.array.len       = len;

	type_init_llvm_array(ctx, result);

	if (can_use_cache) {
		insert_type_into_cache(ctx, result, str_buf_view(name));
		result->can_use_cache = true;
		unlock_type_cache(ctx);
	}

DONE:
	put_tmp_str(name);
	return result;
}

static void generate_struct_signature(str_buf_t *name, create_type_struct_args_t *args) {
	static batomic_s64 serial = 0;
	if (args->user_id) {
		const str_t user_name = args->user_id->str;
		const s64   s         = batomic_fetch_add_s64(&serial, 1);
		str_buf_append_fmt(name, "{s}.{s64}.{str}", args->is_union ? "u" : "s", s, user_name);
		return;
	}
	// Implicit struct type...
	str_buf_append(name, args->is_union ? cstr("u.{") : cstr("s.{"));
	for (usize i = 0; i < sarrlenu(args->members); ++i) {
		struct mir_member *member = sarrpeek(args->members, i);
		str_buf_append(name, member->type->id.str);
		if (i != sarrlenu(args->members) - 1) str_buf_append(name, cstr(","));
	}
	str_buf_append(name, cstr("}"));
}

struct mir_type *create_type_struct_incomplete(struct context *ctx, struct id *user_id, bool has_base) {
	bassert(user_id);
	str_buf_t name = get_tmp_str();
	generate_struct_signature(&name,
	                          &(create_type_struct_args_t){
	                              .user_id = user_id,
	                          });

	const hash_t     hash   = strhash(name);
	struct mir_type *result = lookup_type(ctx, hash, str_buf_view(name)); // Locked implicitly.
	if (result) {
		goto DONE;
	}

	result = create_type(ctx, MIR_TYPE_STRUCT, user_id);

	result->id.hash              = hash;
	result->id.str               = scdup2(ctx->string_cache, name);
	result->can_use_cache        = true; // The user_id is required so we can use cache every time? See comments in create_type_struct.
	result->data.strct.fwd_state = has_base ? MIR_TYPE_STRUCT_FWD_INCOMPLETE_WITH_BASE : MIR_TYPE_STRUCT_FWD_INCOMPLETE;

	type_init_llvm_struct(ctx, result);

DONE:
	put_tmp_str(name);
	return result;
}

struct mir_type *_create_type_struct(struct context *ctx, create_type_struct_args_t *args) {
	struct id        id;
	struct mir_type *result;

	str_buf_t name = get_tmp_str();

	// 2025-02-15: Struct type caching:
	//             We do not use cache for anonymous structs here because even if we might end up with more
	//             of them having the same layout, they might have different metadata (tags) which are not
	//             exposed into signature. On the other hand user named structs are defined once and then
	//             referenced every time, so there is no need to cache them and lookup them (they are created
	//             just once).
	//
	//             Note that we still have to decide if result->can_use_cache is set or not, consider pointer
	//             to structs; in order to cache repeating p.foo the pointee type must have caching allowed!
	bool can_use_cache = false;

	if (!args->id) {
		generate_struct_signature(&name, args);
		can_use_cache = args->user_id; // Allow for user named structs.
		id.hash       = strhash(name);
		id.str        = scdup2(ctx->string_cache, name);

	} else {
		// 2025-02-15: In case we already have ID, this function was probably called from create_type_slice
		//             or similar function where ID was precomputed; so we don't need to generate it again here.
		id = *args->id;
	}

	result = create_type(ctx, args->kind, args->user_id);

	result->id            = id;
	result->can_use_cache = can_use_cache;

	result->data.strct.members           = args->members;
	result->data.strct.scope             = args->scope;
	result->data.strct.scope_layer       = args->scope_layer;
	result->data.strct.is_packed         = args->is_packed;
	result->data.strct.is_union          = args->is_union;
	result->data.strct.is_multi_value    = args->is_multi_value;
	result->data.strct.base_type         = args->base_type;
	result->data.strct.is_string_literal = args->is_string_literal;

	type_init_llvm_struct(ctx, result);

	put_tmp_str(name);
	return result;
}

static struct mir_type *complete_type_struct(struct context *ctx, complete_type_struct_args_t *args) {
	bcheck_main_thread();

	bassert(args->fwd_decl && "Invalid fwd_decl pointer!");
	bassert(args->fwd_decl->value.type->kind == MIR_TYPE_TYPE && "Forward struct declaration does not point to type definition!");

	struct mir_type *incomplete_type = MIR_CEV_READ_AS(struct mir_type *, &args->fwd_decl->value);
	bmagic_assert(incomplete_type);
	bassert(incomplete_type->kind == MIR_TYPE_STRUCT && "Incomplete type is not struct type!");
	bassert(incomplete_type->data.strct.fwd_state != MIR_TYPE_STRUCT_FWD_COMPLETE && "Incomplete struct type is not marked as incomplete!");

	incomplete_type->data.strct.members        = args->members;
	incomplete_type->data.strct.scope          = args->scope;
	incomplete_type->data.strct.scope_layer    = args->scope_layer;
	incomplete_type->data.strct.base_type      = args->base_type;
	incomplete_type->data.strct.is_packed      = args->is_packed;
	incomplete_type->data.strct.is_union       = args->is_union;
	incomplete_type->data.strct.is_multi_value = args->is_multi_value;
	incomplete_type->data.strct.fwd_state      = MIR_TYPE_STRUCT_FWD_COMPLETE;

#if TRACY_ENABLE
	{
		str_buf_t type_name = mir_type2str(incomplete_type, true);
		BL_TRACY_MESSAGE("COMPLETE_TYPE", "%s", type_name.ptr);
		put_tmp_str(type_name);
	}
#endif
	type_init_llvm_struct(ctx, incomplete_type);
	return incomplete_type;
}

struct mir_type *create_type_slice(struct context *ctx, enum mir_type_kind kind, struct id *user_id, struct mir_type *elem_ptr_type, bool is_string_literal) {
	bassert(mir_is_pointer_type(elem_ptr_type));

	struct mir_type *result;
	struct mir_type *len_type = ctx->builtin_types->t_s64;

	str_buf_t name          = get_tmp_str();
	bool      can_use_cache = elem_ptr_type->can_use_cache;

	switch (kind) {
	case MIR_TYPE_SLICE:
	case MIR_TYPE_VARGS: {
		const str_t prefix    = kind == MIR_TYPE_SLICE ? cstr("sl") : cstr("sv");
		const str_t len_name  = len_type->id.str;
		const str_t elem_name = elem_ptr_type->id.str;

		str_buf_append_fmt(&name, "{str}.{{{str},{str}}}", prefix, len_name, elem_name);
		break;
	}

	default:
		babort("Unexpected type kind.");
	}

	bassert(name.len);
	const hash_t hash = strhash(name);

	if (can_use_cache) {
		lock_type_cache(ctx);
		result = lookup_type(ctx, hash, str_buf_view(name));
		if (result) {
			bassert(result->kind == kind);
			unlock_type_cache(ctx);
			goto DONE;
		}
	}

	mir_members_t *members = arena_alloc(ctx->small_array_arena);
	// Slice layout struct { s64, *T }
	struct scope *body_scope = scope_create(ctx->scope_thread_local, SCOPE_TYPE_STRUCT, ctx->assembly->gscope, NULL);

	struct mir_member *tmp;
	tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_LEN], 0, len_type);

	sarrput(members, tmp);
	provide_builtin_member(ctx, body_scope, tmp, true);

	tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_PTR], 1, elem_ptr_type);

	struct id id;
	id.hash = hash;
	id.str  = scdup2(ctx->string_cache, name);

	sarrput(members, tmp);
	provide_builtin_member(ctx, body_scope, tmp, true);

	result = create_type_struct(ctx,
	                            .kind              = kind,
	                            .user_id           = user_id,
	                            .id                = &id,
	                            .scope             = body_scope,
	                            .scope_layer       = SCOPE_DEFAULT_LAYER,
	                            .members           = members,
	                            .is_string_literal = is_string_literal);

	if (can_use_cache) {
		insert_type_into_cache(ctx, result, str_buf_view(name));
		result->can_use_cache = true;
		unlock_type_cache(ctx);
	}

DONE:
	put_tmp_str(name);
	return result;
}

struct mir_type *create_type_struct_dynarr(struct context *ctx, enum mir_type_kind kind, struct id *user_id, struct mir_type *elem_ptr_type) {
	bassert(mir_is_pointer_type(elem_ptr_type));

	struct mir_type *result;

	struct mir_type *len_type       = ctx->builtin_types->t_s64;
	struct mir_type *allocated_type = ctx->builtin_types->t_usize;
	struct mir_type *allocator_type = ctx->builtin_types->t_u8_ptr;

	bool      can_use_cache = elem_ptr_type->can_use_cache;
	str_buf_t name          = get_tmp_str();

	switch (kind) {
	case MIR_TYPE_STRING:
		// 2025-02-15: String is just dynamic array with special semantics.
		can_use_cache = false;
		str_buf_append(&name, user_id->str);
		break;
	case MIR_TYPE_DYNARR:
		str_buf_append_fmt(&name, "da.{{{str},{str},{str},{str}}}", len_type->id.str, elem_ptr_type->id.str, allocated_type->id.str, allocator_type->id.str);
		break;
	default:
		babort("Unexpected type kind.");
	}

	const hash_t hash = strhash(name);
	if (can_use_cache) {
		lock_type_cache(ctx);
		result = lookup_type(ctx, hash, str_buf_view(name));
		if (result) {
			bassert(result->kind == kind);
			unlock_type_cache(ctx);
			goto DONE;
		}
	}

	mir_members_t *members = arena_alloc(ctx->small_array_arena);
	// Dynamic array layout struct { s64, *T, usize, allocator }
	struct scope *body_scope = scope_create(ctx->scope_thread_local, SCOPE_TYPE_STRUCT, ctx->assembly->gscope, NULL);

	struct mir_member *tmp;
	{ // .len
		tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_LEN], 0, len_type);

		sarrput(members, tmp);
		provide_builtin_member(ctx, body_scope, tmp, true);
	}

	{ // .ptr
		tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_PTR], 1, elem_ptr_type);

		sarrput(members, tmp);
		provide_builtin_member(ctx, body_scope, tmp, true);
	}

	{ // .allocated
		tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_ALLOCATED_ELEMS], 2, allocated_type);

		sarrput(members, tmp);
		provide_builtin_member(ctx, body_scope, tmp, true);
	}

	{ // .allocator
		tmp = create_member(ctx, NULL, &builtin_ids[BUILTIN_ID_ARR_ALLOCATOR], 3, allocator_type);

		sarrput(members, tmp);
		provide_builtin_member(ctx, body_scope, tmp, true);
	}

	struct id id;
	id.hash = hash;
	id.str  = scdup2(ctx->string_cache, name);

	result = create_type_struct(ctx,
	                            .kind        = kind,
	                            .user_id     = user_id,
	                            .id          = &id,
	                            .scope       = body_scope,
	                            .scope_layer = SCOPE_DEFAULT_LAYER,
	                            .members     = members);

	if (can_use_cache) {
		insert_type_into_cache(ctx, result, str_buf_view(name));
		result->can_use_cache = true;
		unlock_type_cache(ctx);
	}

DONE:
	put_tmp_str(name);
	return result;
}

static struct mir_type *_create_type_enum(struct context *ctx, create_type_enum_args_t *args) {
	bassert(args->base_type);
	bassert(args->base_type->can_use_cache);

	str_buf_t name = get_tmp_str();

	static u64 serial = 0;
	if (args->user_id) {
		const str_t user_name = args->user_id->str;
		str_buf_append_fmt(&name, "e{u64}.{str}", serial++, user_name);
	} else {
		str_buf_append_fmt(&name, "e{u64}", serial++);
	}

	const hash_t hash = strhash(name);

	lock_type_cache(ctx);
	struct mir_type *result = lookup_type(ctx, hash, str_buf_view(name));
	if (result) {
		bassert(result->kind == MIR_TYPE_ENUM);
		goto DONE;
	}

	result                       = create_type(ctx, MIR_TYPE_ENUM, args->user_id);
	result->id.hash              = hash;
	result->id.str               = scdup2(ctx->string_cache, name);
	result->data.enm.scope       = args->scope;
	result->data.enm.scope_layer = args->scope_layer;
	result->data.enm.base_type   = args->base_type;
	result->data.enm.variants    = args->variants;
	result->data.enm.is_flags    = args->is_flags;
	result->can_use_cache        = true;

	type_init_llvm_enum(ctx, result);

	// @Performance: Set all variant's type to the type of already created enum type. See the
	// analyze_instr_variant for more info.
	for (usize i = 0; i < sarrlenu(args->variants); ++i) {
		struct mir_variant *variant = sarrpeek(args->variants, i);
		variant->value_type         = result;
	}

	insert_type_into_cache(ctx, result, str_buf_view(name));

DONE:
	unlock_type_cache(ctx);
	put_tmp_str(name);
	return result;
}

void type_init_llvm_int(struct context *ctx, struct mir_type *type) {
	llvm_lock_context(ctx->assembly->llvm.ctx);
	type->llvm_type        = llvm_int_type_in_context(ctx->assembly->llvm.ctx, type->data.integer.bitcount);
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

void type_init_llvm_real(struct context *ctx, struct mir_type *type) {
	llvm_lock_context(ctx->assembly->llvm.ctx);
	if (type->data.real.bitcount == 32)
		type->llvm_type = llvm_float_type_in_context(ctx->assembly->llvm.ctx);
	else if (type->data.real.bitcount == 64)
		type->llvm_type = llvm_double_type_in_context(ctx->assembly->llvm.ctx);
	else
		babort("invalid floating point type");

	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

void type_init_llvm_ptr(struct context *ctx, struct mir_type *type) {
	struct mir_type *tmp = mir_deref_type(type);
	bassert(tmp);
	bassert(tmp->llvm_type);
	type->llvm_type        = LLVMPointerType(tmp->llvm_type, 0);
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
}

void type_init_llvm_void(struct context *ctx, struct mir_type *type) {
	llvm_lock_context(ctx->assembly->llvm.ctx);
	type->alignment        = 0;
	type->size_bits        = 0;
	type->store_size_bytes = 0;
	type->llvm_type        = llvm_void_type_in_context(ctx->assembly->llvm.ctx);
	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

void type_init_llvm_dummy(struct context *ctx, struct mir_type *type) {
	struct mir_type *dummy = ctx->builtin_types->t_dummy_ptr;
	bassert(dummy);
	type->llvm_type        = dummy->llvm_type;
	type->size_bits        = dummy->size_bits;
	type->store_size_bytes = dummy->store_size_bytes;
	type->alignment        = dummy->alignment;
}

void type_init_llvm_null(struct context UNUSED(*ctx), struct mir_type *type) {
	struct mir_type *tmp = type->data.null.base_type;
	bassert(tmp);
	bassert(tmp->llvm_type);
	type->llvm_type        = tmp->llvm_type;
	type->alignment        = tmp->alignment;
	type->size_bits        = tmp->size_bits;
	type->store_size_bytes = tmp->store_size_bytes;
}

void type_init_llvm_bool(struct context *ctx, struct mir_type *type) {
	llvm_lock_context(ctx->assembly->llvm.ctx);
	type->llvm_type        = llvm_int_type_in_context(ctx->assembly->llvm.ctx, 1);
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

static inline usize struct_split_fit(struct context *ctx, struct mir_type *struct_type, u32 bound, u32 *start) {
	s64 so     = vm_get_struct_elem_offset(ctx->assembly, struct_type, *start);
	u32 offset = 0;
	u32 size   = 0;
	u32 total  = 0;
	for (; *start < sarrlenu(struct_type->data.strct.members); ++(*start)) {
		offset = (u32)vm_get_struct_elem_offset(ctx->assembly, struct_type, *start) - (u32)so;
		size   = (u32)mir_get_struct_elem_type(struct_type, *start)->store_size_bytes;
		if (offset + size > bound) return bound;
		total = offset + size;
	}

	return total > 1 ? next_pow_2((u32)total) : total;
}

void type_init_llvm_fn(struct context *ctx, struct mir_type *type) {
	struct mir_type *ret_type = type->data.fn.ret_type;

	LLVMTypeRef llvm_ret  = NULL;
	mir_args_t *args      = type->data.fn.args;
	const bool  has_ret   = ret_type;
	bool        has_byval = false;

	bassert(ret_type);
	llvm_lock_context(ctx->assembly->llvm.ctx);

	llvm_types_t llvm_args = SARR_ZERO;
	if (has_ret) {
		if (ctx->assembly->target->reg_split && mir_is_composite_type(ret_type) && ret_type->store_size_bytes >= 16) {
			type->data.fn.has_sret = true;
			sarrput(&llvm_args, LLVMPointerType(ret_type->llvm_type, 0));
			llvm_ret = llvm_void_type_in_context(ctx->assembly->llvm.ctx);
		} else {
			llvm_ret = ret_type->llvm_type;
		}
	} else {
		llvm_ret = llvm_void_type_in_context(ctx->assembly->llvm.ctx);
	}

	bassert(llvm_ret);

	for (usize i = 0; i < sarrlenu(args); ++i) {
		struct mir_arg *arg = sarrpeek(args, i);
		// Skip generation of LLVM argument when it's supposed to be passed into the function in
		// compile time.
		if (isflag(arg->flags, FLAG_COMPTIME)) continue;
		arg->llvm_index = (u32)sarrlenu(&llvm_args);

		// Composite types.
		if (ctx->assembly->target->reg_split && mir_is_composite_type(arg->type)) {
			llvm_context_ref_t llvm_cnt = ctx->assembly->llvm.ctx;

			u32   start = 0;
			usize low   = 0;
			usize high  = 0;

			has_byval = true;

			low = struct_split_fit(ctx, arg->type, sizeof(usize), &start);

			if (start < sarrlenu(arg->type->data.strct.members)) high = struct_split_fit(ctx, arg->type, sizeof(usize), &start);

			if (start < sarrlenu(arg->type->data.strct.members)) {
				arg->llvm_easgm = LLVM_EASGM_BYVAL;

				bassert(arg->type->llvm_type);
				sarrput(&llvm_args, LLVMPointerType(arg->type->llvm_type, 0));
			} else {
				switch (low) {
				case 1:
					arg->llvm_easgm = LLVM_EASGM_8;
					sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 8));
					break;
				case 2:
					arg->llvm_easgm = LLVM_EASGM_16;
					sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 16));
					break;
				case 4:
					arg->llvm_easgm = LLVM_EASGM_32;
					sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 32));
					break;
				case 8: {
					switch (high) {
					case 0:
						arg->llvm_easgm = LLVM_EASGM_64;
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						break;
					case 1:
						arg->llvm_easgm = LLVM_EASGM_64_8;
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 8));
						break;
					case 2:
						arg->llvm_easgm = LLVM_EASGM_64_16;
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 16));
						break;
					case 4:
						arg->llvm_easgm = LLVM_EASGM_64_32;
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 32));
						break;
					case 8:
						arg->llvm_easgm = LLVM_EASGM_64_64;
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						sarrput(&llvm_args, llvm_int_type_in_context(llvm_cnt, 64));
						break;
					default:
						bassert(false);
						break;
					}
					break;
				}
				default:
					bassert(false);
					break;
				}
			}
		} else {
			bassert(arg->type->llvm_type);
			sarrput(&llvm_args, arg->type->llvm_type);
		}
	}

	type->llvm_type         = LLVMFunctionType(llvm_ret, sarrdata(&llvm_args), (unsigned)sarrlenu(&llvm_args), false);
	type->alignment         = __alignof(struct mir_fn *);
	type->size_bits         = sizeof(struct mir_fn *) * 8;
	type->store_size_bytes  = sizeof(struct mir_fn *);
	type->data.fn.has_byval = has_byval;
	sarrfree(&llvm_args);

	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

void type_init_llvm_array(struct context *ctx, struct mir_type *type) {
	LLVMTypeRef llvm_elem_type = type->data.array.elem_type->llvm_type;
	bassert(llvm_elem_type);
	const unsigned int len = (const unsigned int)type->data.array.len;

	type->llvm_type        = LLVMArrayType(llvm_elem_type, len);
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
}

void type_init_llvm_struct(struct context *ctx, struct mir_type *type) {
	llvm_lock_context(ctx->assembly->llvm.ctx);

	if (type->data.strct.fwd_state != MIR_TYPE_STRUCT_FWD_COMPLETE) {
		bassert(type->user_id && "Missing user id for incomplete struct type.");
		type->llvm_type = llvm_struct_create_named(ctx->assembly->llvm.ctx, type->user_id->str);
		llvm_unlock_context(ctx->assembly->llvm.ctx);
		return;
	}

	mir_members_t *members = type->data.strct.members;
	bassert(members);

	const bool is_packed = type->data.strct.is_packed;
	const bool is_union  = type->data.strct.is_union;
	bassert(sarrlen(members) > 0);

	llvm_types_t llvm_members = SARR_ZERO;

	// When structure is union we have to find biggest member and use only found one since LLVM
	// has no explicit union representation. We select biggest one. We have to consider better
	// selection later due to correct union alignment.
	struct mir_member *union_member = NULL;

	for (usize i = 0; i < sarrlenu(members); ++i) {
		struct mir_member *member = sarrpeek(members, i);
		bassert(member->type->llvm_type);
		if (is_union) {
			if (!union_member) {
				union_member = member;
				continue;
			}
			if (member->type->store_size_bytes > union_member->type->store_size_bytes) union_member = member;
		} else {
			sarrput(&llvm_members, member->type->llvm_type);
		}
	}

	if (union_member) sarrput(&llvm_members, union_member->type->llvm_type);

	// named structure type
	if (type->user_id) {
		if (type->llvm_type == NULL) {
			// Create new named type only if it's not already created (by incomplete
			// type declaration).
			type->llvm_type = llvm_struct_create_named(ctx->assembly->llvm.ctx, type->user_id->str);
		}

		LLVMStructSetBody(type->llvm_type, sarrdata(&llvm_members), (unsigned)sarrlenu(&llvm_members), is_packed);
	} else {
		type->llvm_type = llvm_struct_type_in_context(ctx->assembly->llvm.ctx, sarrdata(&llvm_members), sarrlenu(&llvm_members), is_packed);
	}
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
	sarrfree(&llvm_members);

	for (usize i = 0; i < sarrlenu(members); ++i) {
		struct mir_member *member = sarrpeek(members, i);
		// set offsets for members
		// Note: Union members has 0 offset.
		member->offset_bytes = (s32)vm_get_struct_elem_offset(ctx->assembly, type, (u32)i);
	}

	llvm_unlock_context(ctx->assembly->llvm.ctx);
}

void type_init_llvm_enum(struct context *ctx, struct mir_type *type) {
	struct mir_type *base_type = type->data.enm.base_type;
	bassert(base_type->kind == MIR_TYPE_INT);
	LLVMTypeRef llvm_base_type = base_type->llvm_type;
	bassert(llvm_base_type);

	type->llvm_type        = llvm_base_type;
	type->size_bits        = LLVMSizeOfTypeInBits(ctx->assembly->llvm.TD, type->llvm_type);
	type->store_size_bytes = LLVMStoreSizeOfType(ctx->assembly->llvm.TD, type->llvm_type);
	type->alignment        = (s8)LLVMABIAlignmentOfType(ctx->assembly->llvm.TD, type->llvm_type);
}

static inline void push_var(struct context *ctx, struct mir_var *var) {
	bassert(var);
	if (isflag(var->iflags, MIR_VAR_GLOBAL)) return;
	struct mir_fn *fn = ast_current_fn(ctx);
	if (!fn) babort_issue(164);
	arrput(fn->variables, var);
}

struct mir_var *create_var(struct context *ctx, create_var_args_t *args) {
	bassert(args->id);
	struct mir_var *tmp    = arena_alloc(&ctx->mir_arenas->var);
	tmp->value.type        = args->alloc_type;
	tmp->value.is_comptime = args->is_comptime;
	tmp->id                = args->id;
	tmp->decl_scope        = args->scope;
	tmp->decl_node         = args->decl_node;

	setflagif(tmp->iflags, MIR_VAR_MUTABLE, args->is_mutable);
	setflagif(tmp->iflags, MIR_VAR_GLOBAL, args->is_global);
	setflagif(tmp->iflags, MIR_VAR_STRUCT_TYPEDEF, args->is_struct_typedef);
	setflag(tmp->iflags, MIR_VAR_EMIT_LLVM);

	if (args->is_arg_temporary) {
		setflag(tmp->iflags, MIR_VAR_ARG_TMP);
		tmp->arg_index = args->arg_index;
	} else {
		tmp->arg_index = -1;
	}

	tmp->linkage_name = args->id->str;
	tmp->flags        = args->flags;
	tmp->builtin_id   = args->builtin_id;
	push_var(ctx, tmp);
	return tmp;
}

static struct mir_var *create_var_impl(struct context *ctx, create_var_impl_args_t *args) {
	bassert(args->name.len);
	struct mir_var *tmp    = arena_alloc(&ctx->mir_arenas->var);
	tmp->value.type        = args->alloc_type;
	tmp->value.is_comptime = args->is_comptime;
	tmp->linkage_name      = args->name;
	tmp->decl_node         = args->decl_node;
	tmp->ref_count         = 1;

	setflagif(tmp->iflags, MIR_VAR_MUTABLE, args->is_mutable);
	setflagif(tmp->iflags, MIR_VAR_RET_TMP, args->is_return_temporary);
	setflagif(tmp->iflags, MIR_VAR_GLOBAL, args->is_global || args->is_global_inline_init);
	setflagif(tmp->iflags, MIR_VAR_GLOBAL_INLINE_INIT, args->is_global_inline_init);
	setflag(tmp->iflags, MIR_VAR_IMPLICIT);
	setflag(tmp->iflags, MIR_VAR_EMIT_LLVM);

	push_var(ctx, tmp);
	return tmp;
}

struct mir_fn *_create_fn(struct context *ctx, create_fn_args_t *args) {
	bassert(args->prototype);

	struct mir_fn *tmp = arena_alloc(&ctx->mir_arenas->fn);
	bmagic_set(tmp);
	tmp->linkage_name = args->linkage_name;
	tmp->id           = args->id;
	tmp->flags        = args->flags;
	tmp->decl_node    = args->decl_node;
	tmp->prototype    = &args->prototype->base;
	tmp->is_global    = args->is_global;
	tmp->builtin_id   = args->builtin_id;

	return tmp;
}

struct mir_fn_group *create_fn_group(struct context *ctx, struct ast *decl_node, mir_fns_t *variants) {
	bassert(decl_node);
	bassert(variants);
	struct mir_fn_group *tmp = arena_alloc(&ctx->mir_arenas->fn_group);
	bmagic_set(tmp);
	tmp->decl_node = decl_node;
	tmp->variants  = variants;

	return tmp;
}

struct mir_fn_recipe *create_fn_recipe(struct context *ctx, struct ast *ast_lit_fn, enum mir_fn_recipe_flavor flavor) {
	bassert(ast_lit_fn && ast_lit_fn->kind == AST_EXPR_LIT_FN);
	bassert(flavor != 0);
	struct mir_fn_recipe *tmp = arena_alloc(&ctx->mir_arenas->fn_recipe);
	bmagic_set(tmp);
	tmp->ast_lit_fn = ast_lit_fn;
	tmp->flavor     = flavor;
	return tmp;
}

struct mir_member *create_member(struct context *ctx, struct ast *node, struct id *id, s64 index, struct mir_type *type) {
	struct mir_member *tmp = arena_alloc(&ctx->mir_arenas->member);
	bmagic_set(tmp);
	tmp->decl_node = node;
	tmp->id        = id;
	tmp->index     = index;
	tmp->type      = type;
	return tmp;
}

struct mir_arg *_create_arg(struct context *ctx, create_arg_args_t *args) {
	struct mir_arg *tmp = arena_alloc(&ctx->mir_arenas->arg);
	bmagic_set(tmp);
	tmp->decl_node             = args->node;
	tmp->id                    = args->id;
	tmp->type                  = args->type;
	tmp->default_value         = args->value;
	tmp->index                 = args->index;
	tmp->entry                 = args->entry;
	tmp->generation_call       = args->generation_call;
	tmp->flags                 = args->flags;
	tmp->is_inside_recipe      = args->is_inside_recipe;
	tmp->is_inside_declaration = args->is_inside_declaration;

	return tmp;
}

struct mir_variant *create_variant(struct context *ctx, struct id *id, struct mir_type *value_type, const u64 value) {
	struct mir_variant *tmp = arena_alloc(&ctx->mir_arenas->variant);
	tmp->id                 = id;
	tmp->value_type         = value_type;
	tmp->value              = value;
	return tmp;
}

static inline void report_unreachable_block(struct context *ctx, struct mir_instr_block *block) {
	bassert(block->is_unreachable);
	bassert(block->entry_instr);
	if (!block->entry_instr->node) return;

	struct mir_fn *fn = block->owner_fn;
	if (!fn) return;

	// Report unreachable code if there is one only once inside function body.
	const str_t debug_replacement = fn->instance_ext ? fn->instance_ext->debug_replacement_types : str_empty;
	const str_t fn_readable_name  = mir_get_fn_readable_name(fn);
	if (debug_replacement.len) {
		builder_msg(MSG_WARN,
		            0,
		            block->entry_instr->node->location,
		            CARET_NONE,
		            "Unreachable code detected in the function '" STR_FMT "' with polymorph replacement: " STR_FMT "",
		            STR_ARG(fn_readable_name),
		            STR_ARG(debug_replacement));
	} else {
		builder_msg(
		    MSG_WARN,
		    0,
		    block->entry_instr->node->location,
		    CARET_NONE,
		    "Unreachable code detected in the function '" STR_FMT "'.",
		    STR_ARG(fn_readable_name));
	}
}

// instructions
void append_current_block(struct context *ctx, struct mir_instr *instr) {
	bassert(instr);
	struct mir_instr_block *block = ast_current_block(ctx);
	bassert(block);

	bool report_unreachable = false;
	if (is_block_terminated(block)) {
		block = append_block(ctx, NULL, block->owner_fn, cstr(".unreachable"), true);
		set_current_block(ctx, block);
		append_instr_unreachable(ctx, instr->node);
		report_unreachable = true;
	}

	// @Note 2026-01-26: We allow reinsertion of erased instructions, this is kinda handy in cases
	//                   where we need to remove the instruction just temporarily and then append it back.
	bassert(instr->state == MIR_IS_PENDING || instr->state == MIR_IS_ERASED);
	instr->state = MIR_IS_PENDING;

	instr->owner_block = block;
	instr->prev        = block->last_instr;
	if (!block->entry_instr) block->entry_instr = instr;
	if (instr->prev) instr->prev->next = instr;
	block->last_instr = instr;

	if (report_unreachable) report_unreachable_block(ctx, block);
}

struct mir_instr *insert_instr_cast(struct context *ctx, struct mir_instr *src, struct mir_type *to_type) {
	struct mir_instr_cast *tmp = create_instr(ctx, MIR_INSTR_CAST, src->node);
	tmp->base.value.type       = to_type;
	tmp->base.is_implicit      = true;
	tmp->expr                  = src;
	tmp->op                    = MIR_CAST_INVALID;
	ref_instr(&tmp->base);

	insert_instr_after(src, &tmp->base);
	return &tmp->base;
}

struct mir_instr *insert_instr_addrof(struct context *ctx, struct mir_instr *src) {
	struct mir_instr *tmp = create_instr_addrof(ctx, src->node, src);
	tmp->is_implicit      = true;
	insert_instr_after(src, tmp);
	return tmp;
}

struct mir_instr *insert_instr_toany(struct context *ctx, struct mir_instr *expr) {
	bassert(ctx->builtin_types->is_any_ready && "All 'Any' related types must be ready before this!");

	struct mir_instr_to_any *tmp = create_instr(ctx, MIR_INSTR_TOANY, expr->node);
	tmp->base.value.type         = ctx->builtin_types->t_Any_ptr;
	tmp->base.is_implicit        = true;
	tmp->expr                    = expr;
	ref_instr(&tmp->base);

	insert_instr_after(expr, &tmp->base);
	return &tmp->base;
}

struct mir_instr *insert_instr_load(struct context *ctx, struct mir_instr *src) {
	bassert(src);
	bassert(src->value.type);
	bassert(src->value.type->kind == MIR_TYPE_PTR);
	struct mir_instr_load *tmp = create_instr(ctx, MIR_INSTR_LOAD, src->node);
	tmp->base.is_implicit      = true;
	tmp->src                   = src;

	ref_instr(&tmp->base);
	insert_instr_after(src, &tmp->base);

	return &tmp->base;
}

enum mir_cast_op get_cast_op(struct mir_type *from, struct mir_type *to) {
	bassert(from);
	bassert(to);
	const usize fsize = from->store_size_bytes;
	const usize tsize = to->store_size_bytes;

	if (mir_type_cmp(from, to)) return MIR_CAST_NONE;

	// Allow casting of anything to polymorph type. Polymorph types should exist only in
	// polymorph function argument list and should not produce any executable code directly;
	// such casting is allowed only due to analyze of valid concepts like default argument
	// values set for deduced polymorph slave-typed arguments.
	if (to->kind == MIR_TYPE_POLY) return MIR_CAST_NONE;
	if (to->kind == MIR_TYPE_PLACEHOLDER) return MIR_CAST_NONE;
	if (from->kind == MIR_TYPE_PLACEHOLDER) return MIR_CAST_NONE;
#ifndef _MSC_VER
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif

	switch (from->kind) {
	case MIR_TYPE_ENUM:
		// from enum
		from = from->data.enm.base_type;
	case MIR_TYPE_INT: {
		// from integer
		switch (to->kind) {
		case MIR_TYPE_ENUM:
			to = to->data.enm.base_type;
		case MIR_TYPE_INT: {
			// to integer
			const bool is_to_signed = to->data.integer.is_signed;
			if (fsize < tsize) {
				return is_to_signed ? MIR_CAST_SEXT : MIR_CAST_ZEXT;
			} else {
				return MIR_CAST_TRUNC;
			}
		}

		case MIR_TYPE_REAL: {
			const bool is_from_signed = from->data.integer.is_signed;
			return is_from_signed ? MIR_CAST_SITOFP : MIR_CAST_UITOFP;
		}

		case MIR_TYPE_PTR: {
			// to ptr
			return MIR_CAST_INTTOPTR;
		}

		default:
			return MIR_CAST_INVALID;
		}
	}

	case MIR_TYPE_PTR: {
		// from pointer
		switch (to->kind) {
		case MIR_TYPE_PTR: {
			// to pointer
			return MIR_CAST_BITCAST;
		}

		case MIR_TYPE_INT: {
			// to int
			return MIR_CAST_PTRTOINT;
		}

		case MIR_TYPE_BOOL: {
			// to bool
			return MIR_CAST_PTRTOBOOL;
		}

		default:
			return MIR_CAST_INVALID;
		}
	}

	case MIR_TYPE_REAL: {
		// from real
		switch (to->kind) {
		case MIR_TYPE_INT: {
			// to integer
			const bool is_to_signed = to->data.integer.is_signed;
			return is_to_signed ? MIR_CAST_FPTOSI : MIR_CAST_FPTOUI;
		}

		case MIR_TYPE_REAL: {
			// to integer
			if (fsize < tsize) {
				return MIR_CAST_FPEXT;
			} else {
				return MIR_CAST_FPTRUNC;
			}
		}

		default:
			return MIR_CAST_INVALID;
		}
	}

	case MIR_TYPE_VARGS: {
		return to->kind == MIR_TYPE_SLICE ? MIR_CAST_NONE : MIR_CAST_INVALID;
	}

	default:
		return MIR_CAST_INVALID;
	}

#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
}

void *create_instr(struct context *ctx, enum mir_instr_kind kind, struct ast *node) {
	struct mir_instr *tmp = arena_alloc(&ctx->mir_arenas->instr);
	tmp->value.data       = (vm_stack_ptr_t)&tmp->value._tmp;
	tmp->kind             = kind;
	tmp->node             = node;
	tmp->id               = next_inst_unique_id();
	bmagic_set(tmp);
	return tmp;
}

struct mir_instr *create_instr_compound(struct context *ctx, struct ast *node, struct mir_instr *type, mir_instrs_t *values, bool is_multiple_return_value) {
	for (usize i = 0; i < sarrlenu(values); ++i) {
		ref_instr(sarrpeek(values, i));
	}
	struct mir_instr_compound *tmp = create_instr(ctx, MIR_INSTR_COMPOUND, node);
	tmp->base.value.addr_mode      = MIR_VAM_RVALUE;
	tmp->type                      = ref_instr(type);
	tmp->values                    = values;
	tmp->is_naked                  = true;
	tmp->is_multiple_return_value  = is_multiple_return_value;
	return &tmp->base;
}

struct mir_instr *create_instr_compound_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values) {
	struct mir_instr *tmp = create_instr_compound(ctx, node, NULL, values, false);
	tmp->value.type       = type;
	tmp->is_implicit      = true;
	return tmp;
}

struct mir_instr *create_instr_elem_ptr(struct context *ctx, struct ast *node, struct mir_instr *arr_ptr, struct mir_instr *index) {
	bassert(arr_ptr && index);
	struct mir_instr_elem_ptr *tmp = create_instr(ctx, MIR_INSTR_ELEM_PTR, node);
	tmp->arr_ptr                   = ref_instr(arr_ptr);
	tmp->index                     = ref_instr(index);
	return &tmp->base;
}

struct mir_instr *_create_instr_member_ptr(struct context *ctx, create_instr_member_ptr_args_t *args) {

	struct mir_instr_member_ptr *tmp = create_instr(ctx, MIR_INSTR_MEMBER_PTR, args->node);
	tmp->target_ptr                  = ref_instr(args->target_ptr);
	tmp->scope_entry                 = args->scope_entry;

	if (args->ident) {
		tmp->id_kind  = MIR_INSTR_MEMBER_ID_IDENT;
		tmp->id.ident = args->ident;
		assert(args->index == 0);
		assert(args->builtin_id == BUILTIN_ID_NONE);
	} else if (args->builtin_id != BUILTIN_ID_NONE) {
		tmp->id_kind       = MIR_INSTR_MEMBER_ID_BUILTIN;
		tmp->id.builtin_id = args->builtin_id;
		assert(args->index == 0);
		assert(!args->ident);
	} else {
		tmp->id_kind  = MIR_INSTR_MEMBER_ID_INDEX;
		tmp->id.index = args->index;
		assert(args->builtin_id == BUILTIN_ID_NONE);
		assert(!args->ident);
	}

	return &tmp->base;
}

struct mir_instr *create_instr_addrof(struct context *ctx, struct ast *node, struct mir_instr *src) {
	struct mir_instr_addrof *tmp = create_instr(ctx, MIR_INSTR_ADDROF, node);
	tmp->src                     = ref_instr(src);
	return &tmp->base;
}

struct mir_instr *create_instr_decl_direct_ref(struct context *ctx, struct ast *node, struct mir_instr *ref) {
	bassert(ref);
	struct mir_instr_decl_direct_ref *tmp = create_instr(ctx, MIR_INSTR_DECL_DIRECT_REF, node);
	tmp->ref                              = ref_instr(ref);
	return &tmp->base;
}

struct mir_instr *create_instr_const_int(struct context *ctx, struct ast *node, struct mir_type *type, u64 val, bool is_volatile_type) {
	bassert(!is_volatile_type || type->kind == MIR_TYPE_INT);
	struct mir_instr_const *tmp      = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->base.value.type             = type;
	tmp->base.value.addr_mode        = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime      = true;
	tmp->base.value.is_type_volatile = is_volatile_type;
	MIR_CEV_WRITE_AS(u64, &tmp->base.value, val);
	return &tmp->base;
}

struct mir_instr *create_instr_const_type(struct context *ctx, struct ast *node, struct mir_type *type) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.type        = ctx->builtin_types->t_type;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	tmp->value.is_comptime = true;
	MIR_CEV_WRITE_AS(struct mir_type *, &tmp->value, type);
	return tmp;
}

struct mir_instr *create_instr_const_float(struct context *ctx, struct ast *node, float val) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = ctx->builtin_types->t_f32;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	MIR_CEV_WRITE_AS(float, &tmp->value, val);
	return tmp;
}

struct mir_instr *create_instr_const_double(struct context *ctx, struct ast *node, double val) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = ctx->builtin_types->t_f64;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	MIR_CEV_WRITE_AS(double, &tmp->value, val);
	return tmp;
}

struct mir_instr *create_instr_const_bool(struct context *ctx, struct ast *node, bool val) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.type        = ctx->builtin_types->t_bool;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	tmp->value.is_comptime = true;
	MIR_CEV_WRITE_AS(bool, &tmp->value, val);
	return tmp;
}

struct mir_instr *create_instr_const_placeholder(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.type        = ctx->builtin_types->t_placeholer;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	tmp->value.is_comptime = true;
	return tmp;
}

struct mir_instr *create_instr_const_ptr(struct context *ctx, struct ast *node, struct mir_type *type, vm_stack_ptr_t ptr) {
	bassert(mir_is_pointer_type(type) && "Expected pointer type!");
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = type;
	tmp->value.addr_mode   = MIR_VAM_LVALUE_CONST;
	MIR_CEV_WRITE_AS(vm_stack_ptr_t, &tmp->value, ptr);
	return tmp;
}

struct mir_instr *create_instr_call_loc(struct context *ctx, struct ast *node, struct ast *call_node) {
	struct mir_instr_call_loc *tmp = create_instr(ctx, MIR_INSTR_CALL_LOC, node);
	tmp->base.value.addr_mode      = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime    = true;
	tmp->call_node                 = call_node;
	return &tmp->base;
}

struct mir_instr_block *create_block(struct context *ctx, struct ast *node, const str_t name) {
	bassert(name.len);
	struct mir_instr_block *tmp = create_instr(ctx, MIR_INSTR_BLOCK, node);
	tmp->base.value.type        = ctx->builtin_types->t_void;
	tmp->name                   = name;
	tmp->owner_fn               = NULL;
	return tmp;
}

struct mir_instr_block *append_block(struct context *ctx, struct ast *node, struct mir_fn *fn, const str_t name, const bool is_unreachable) {
	bassert(fn);

	struct mir_instr_block *block = create_block(ctx, node, name);
	block->owner_fn               = fn;
	block->is_unreachable         = is_unreachable;

	if (!fn->insertion_cursor_block) {
		bassert(!fn->entry_block && "Function entry block already set!");
		fn->entry_block = block;
		// first block is referenced every time!!!
		ref_instr(&fn->entry_block->base);
		goto DONE;
	}

	block->base.prev = &fn->insertion_cursor_block->base;
	block->base.next = fn->insertion_cursor_block->base.next;
	if (fn->insertion_cursor_block->base.next) {
		fn->insertion_cursor_block->base.next->prev = &block->base;
	}
	fn->insertion_cursor_block->base.next = &block->base;

DONE:
	fn->insertion_cursor_block = block;
	return block;
}

// Sets global block cursor so any new blocks are created after 'block'.
struct mir_instr_block *set_block_insertion_cursor(struct mir_instr_block *block) {
	bassert(block);
	bassert(block->owner_fn && "Block without owner function cannot be used as an insertion cursor.");
	struct mir_instr_block *prev_insertion_cursor_block = block->owner_fn->insertion_cursor_block;
	block->owner_fn->insertion_cursor_block             = block;
	return prev_insertion_cursor_block;
}

struct mir_instr_block *append_global_block(struct context *ctx, const str_t name) {
	struct mir_instr_block *tmp = create_instr(ctx, MIR_INSTR_BLOCK, NULL);
	tmp->base.value.type        = ctx->builtin_types->t_void;
	tmp->base.value.is_comptime = true;
	tmp->name                   = name;
	ref_instr(&tmp->base);
	push_into_gscope(ctx, &tmp->base);
	analyze_schedule(ctx, &tmp->base);
	return tmp;
}

struct mir_instr *append_instr_set_initializer(struct context *ctx, struct ast *node, struct mir_instr *dest, struct mir_instr *src) {
	struct mir_instr_set_initializer *tmp = create_instr(ctx, MIR_INSTR_SET_INITIALIZER, node);
	tmp->base.value.type                  = ctx->builtin_types->t_void;
	tmp->base.value.is_comptime           = true; // @Incomplete: Is it?
	tmp->base.ref_count                   = MIR_NO_REF_COUNTING;
	tmp->dest                             = ref_instr(dest);
	tmp->src                              = ref_instr(src);

	bassert(dest && dest->kind == MIR_INSTR_DECL_VAR && "Expected variable declaration!");
	struct mir_instr_decl_var *dest_var = (struct mir_instr_decl_var *)dest;
	struct mir_var            *var      = dest_var->var;
	bassert(var && "Missing variable!");

	// Used later to generate IR of the initializer block only in case the variable is used.
	var->initializer_block = (struct mir_instr *)ast_current_block(ctx);

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *
append_instr_type_fn(struct context *ctx, struct ast *node, struct mir_instr *ret_type, mir_instrs_t *args, const bool is_polymorph, const bool is_inside_declaration) {
	struct mir_instr_type_fn *tmp = create_instr(ctx, MIR_INSTR_TYPE_FN, node);
	tmp->base.value.type          = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode     = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime   = true;
	tmp->ret_type                 = ret_type;
	tmp->args                     = args;
	tmp->is_polymorph             = is_polymorph;
	tmp->is_inside_declaration    = is_inside_declaration;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_fn_group(struct context *ctx, struct ast *node, struct id *id, mir_instrs_t *variants) {
	bassert(variants);
	struct mir_instr_type_fn_group *tmp = create_instr(ctx, MIR_INSTR_TYPE_FN_GROUP, node);
	tmp->base.value.type                = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode           = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime         = true;
	tmp->variants                       = variants;
	tmp->id                             = id;
	for (usize i = 0; i < sarrlenu(variants); ++i) {
		ref_instr(sarrpeek(variants, i));
	}
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *_append_instr_type_struct(struct context *ctx, append_instr_type_struct_args_t *args) {
	struct mir_instr_type_struct *tmp = create_instr(ctx, MIR_INSTR_TYPE_STRUCT, args->node);
	tmp->base.value.type              = ctx->builtin_types->t_type;
	tmp->base.value.is_comptime       = true;
	tmp->base.value.addr_mode         = MIR_VAM_RVALUE;
	tmp->members                      = args->members;
	tmp->scope                        = args->scope;
	tmp->scope_layer                  = args->scope_layer;
	tmp->is_packed                    = args->is_packed;
	tmp->is_union                     = args->is_union;
	tmp->is_multi_value               = args->is_multi_value;
	tmp->fwd_decl                     = args->fwd_decl;

	for (usize i = 0; i < sarrlenu(args->members); ++i) {
		ref_instr(sarrpeek(args->members, i));
	}

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *_append_instr_type_enum(struct context *ctx, append_instr_type_enum_args_t *args) {
	struct mir_instr_type_enum *tmp = create_instr(ctx, MIR_INSTR_TYPE_ENUM, args->node);
	tmp->base.value.type            = ctx->builtin_types->t_type;
	tmp->base.value.is_comptime     = true;
	tmp->base.value.addr_mode       = MIR_VAM_RVALUE;
	tmp->variants                   = args->variants;
	tmp->scope                      = args->scope;
	tmp->scope_layer                = args->scope_layer,
	tmp->user_id                    = args->id;
	tmp->base_type                  = args->base_type;
	tmp->is_flags                   = args->is_flags;

	for (usize i = 0; i < sarrlenu(args->variants); ++i) {
		ref_instr(sarrpeek(args->variants, i));
	}

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_ptr(struct context *ctx, struct ast *node, struct mir_instr *type) {
	struct mir_instr_type_ptr *tmp = create_instr(ctx, MIR_INSTR_TYPE_PTR, node);
	tmp->base.value.type           = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode      = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime    = true;
	tmp->type                      = ref_instr(type);
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_poly(struct context *ctx, struct ast *node, struct id *T_id) {
	bassert(T_id && "Missing id for polymorph type!");
	struct mir_instr_type_poly *tmp = create_instr(ctx, MIR_INSTR_TYPE_POLY, node);
	tmp->base.value.type            = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode       = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime     = true;
	tmp->T_id                       = T_id;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_array(struct context *ctx, struct ast *node, struct id *id, struct mir_instr *elem_type, struct mir_instr *len) {
	struct mir_instr_type_array *tmp = create_instr(ctx, MIR_INSTR_TYPE_ARRAY, node);
	tmp->base.value.type             = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode        = MIR_VAM_LVALUE_CONST;
	tmp->base.value.is_comptime      = true;
	tmp->elem_type                   = ref_instr(elem_type);
	tmp->len                         = ref_instr(len);
	tmp->id                          = id;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_slice(struct context *ctx, struct ast *node, struct mir_instr *elem_type) {
	struct mir_instr_type_slice *tmp = create_instr(ctx, MIR_INSTR_TYPE_SLICE, node);
	tmp->base.value.type             = ctx->builtin_types->t_type;
	tmp->base.value.is_comptime      = true;
	tmp->elem_type                   = ref_instr(elem_type);
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_dynarr(struct context *ctx, struct ast *node, struct mir_instr *elem_type) {
	struct mir_instr_type_slice *tmp = create_instr(ctx, MIR_INSTR_TYPE_DYNARR, node);
	tmp->base.value.type             = ctx->builtin_types->t_type;
	tmp->base.value.is_comptime      = true;
	tmp->elem_type                   = ref_instr(elem_type);
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_vargs(struct context *ctx, struct ast *node, struct mir_instr *elem_type) {
	struct mir_instr_type_vargs *tmp = create_instr(ctx, MIR_INSTR_TYPE_VARGS, node);
	tmp->base.value.type             = ctx->builtin_types->t_type;
	tmp->base.value.is_comptime      = true;
	tmp->elem_type                   = ref_instr(elem_type);
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_designator(struct context *ctx, struct ast *node, struct ast *ident, struct mir_instr *value) {
	struct mir_instr_designator *tmp = create_instr(ctx, MIR_INSTR_DESIGNATOR, node);

	tmp->ident           = ident;
	tmp->value           = ref_instr(value);
	tmp->base.value.type = ctx->builtin_types->t_void;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_arg(struct context *ctx, struct ast *node, unsigned i) {
	struct mir_instr_arg *tmp = create_instr(ctx, MIR_INSTR_ARG, node);
	tmp->i                    = i;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_unroll(struct context *ctx, struct ast *node, struct mir_instr *src, u32 index, bool force_tmp) {
	bassert(index >= 0 || index == UNROLL_LAST_INDEX);
	bassert(src);

	struct mir_instr_unroll *tmp = create_instr(ctx, MIR_INSTR_UNROLL, node);
	tmp->src                     = ref_instr(src);
	tmp->index                   = index;
	tmp->force_tmp               = force_tmp;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_using(struct context *ctx, struct ast *node, struct scope *owner_scope, struct mir_instr *scope_expr) {
	struct mir_instr_using *tmp = create_instr(ctx, MIR_INSTR_USING, node);
	tmp->base.value.addr_mode   = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime = true;
	tmp->scope_expr             = ref_instr(scope_expr);
	tmp->scope                  = owner_scope;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *create_instr_phi(struct context *ctx, struct ast *node) {
	struct mir_instr_phi *tmp = create_instr(ctx, MIR_INSTR_PHI, node);
	return &tmp->base;
}

struct mir_instr *_create_instr_call(struct context *ctx, create_instr_call_args_t *args) {
	bassert(args->callee);
	struct mir_instr_call *tmp  = create_instr(ctx, MIR_INSTR_CALL, args->node);
	tmp->base.value.addr_mode   = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime = args->is_comptime;
	tmp->args                   = args->args;
	tmp->callee                 = ref_instr(args->callee);
	tmp->is_inside_recipe       = args->is_inside_recipe;
	// reference all arguments
	for (usize i = 0; i < sarrlenu(args->args); ++i) {
		ref_instr(sarrpeek(args->args, i));
	}

	// Call itself is referenced here because the function call can have side-effects even it's
	// result is not used at all. So we cannot eventually remove it.
	return ref_instr(&tmp->base);
}

struct mir_instr *create_instr_defer_insert(struct context *ctx, struct ast *node, struct scope *break_parent_scope) {
	struct mir_instr_defer_insert *tmp = create_instr(ctx, MIR_INSTR_DEFER_INSERT, node);
	tmp->base.ref_count                = 0; // @Note 2026-01-18: Removed everytime after analyze.
	tmp->base.value.type               = ctx->builtin_types->t_void;
	tmp->base.value.addr_mode          = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime        = true;
	tmp->break_parent_scope            = break_parent_scope;
	tmp->codegen                       = duplicate_codegen(ctx, ctx->codegen);
	return &tmp->base;
}

struct mir_instr *append_instr_compound(struct context *ctx, struct ast *node, struct mir_instr *type, mir_instrs_t *values, bool is_multiple_return_value) {
	struct mir_instr *tmp = create_instr_compound(ctx, node, type, values, is_multiple_return_value);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_compound_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values) {
	struct mir_instr *tmp = append_instr_compound(ctx, node, NULL, values, false);
	tmp->value.type       = type;
	tmp->is_implicit      = true;
	return tmp;
}

struct mir_instr *create_default_value_for_type(struct context *ctx, struct mir_type *type) {
	// Default initializer is only zero initialized compound expression known in compile time,
	// this is universal for every type.
	bassert(type && "Missing type for default zero initializer!");

	struct mir_instr *default_value = NULL;

	switch (type->kind) {
	case MIR_TYPE_ENUM: {
		struct mir_type *base_type = type->data.enm.base_type;

		if (type->data.enm.is_flags) {
			default_value = create_instr_const_int(ctx, NULL, base_type, 0, false);
		} else {
			// Use first enum variant as default.
			struct mir_variant *variant = sarrpeek(type->data.enm.variants, 0);
			default_value               = create_instr_const_int(ctx, NULL, base_type, variant->value, false);
		}
		break;
	}

	case MIR_TYPE_INT: {
		default_value = create_instr_const_int(ctx, NULL, type, 0, false);
		break;
	}

	case MIR_TYPE_REAL: {
		if (type->data.real.bitcount == 32) {
			default_value = create_instr_const_float(ctx, NULL, 0);
		} else {
			default_value = create_instr_const_double(ctx, NULL, 0);
		}
		break;
	}

	case MIR_TYPE_BOOL: {
		default_value = create_instr_const_bool(ctx, NULL, false);
		break;
	}

	case MIR_TYPE_PTR: {
		default_value = create_instr_const_ptr(ctx, NULL, type, NULL);
		break;
	}

	default: {
		// Use zero initialized compound.
		struct mir_instr_compound *compound = (struct mir_instr_compound *)create_instr_compound_impl(ctx, NULL, type, NULL);
		compound->is_naked                  = false;
		compound->base.value.is_comptime    = true;
		default_value                       = &compound->base;
		break;
	}
	}

	bassert(default_value && "Invalid default value!");
	return ref_instr(default_value);
}

struct mir_instr *append_instr_cast(struct context *ctx, struct ast *node, struct mir_instr *type, struct mir_instr *next) {
	struct mir_instr_cast *tmp = create_instr(ctx, MIR_INSTR_CAST, node);
	tmp->base.value.addr_mode  = MIR_VAM_RVALUE;
	tmp->op                    = MIR_CAST_INVALID;
	tmp->type                  = ref_instr(type);
	tmp->expr                  = ref_instr(next);
	tmp->auto_cast             = type == NULL;

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_sizeof(struct context *ctx, struct ast *node, mir_instrs_t *args) {
	struct mir_instr_sizeof *tmp = create_instr(ctx, MIR_INSTR_SIZEOF, node);
	tmp->base.value.type         = ctx->builtin_types->t_usize;
	tmp->base.value.is_comptime  = true;
	tmp->base.value.addr_mode    = MIR_VAM_RVALUE;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	tmp->args = args;

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_alignof(struct context *ctx, struct ast *node, mir_instrs_t *args) {
	struct mir_instr_alignof *tmp = create_instr(ctx, MIR_INSTR_ALIGNOF, node);
	tmp->base.value.type          = ctx->builtin_types->t_usize;
	tmp->base.value.is_comptime   = true;
	tmp->base.value.addr_mode     = MIR_VAM_RVALUE;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	tmp->args = args;

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_typeof(struct context *ctx, struct ast *node, mir_instrs_t *args) {
	struct mir_instr_typeof *tmp = create_instr(ctx, MIR_INSTR_TYPEOF, node);
	tmp->base.value.type         = ctx->builtin_types->t_type;
	tmp->base.value.addr_mode    = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime  = true;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	tmp->args = args;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_type_info(struct context *ctx, struct ast *node, mir_instrs_t *args) {
	struct mir_instr_type_info *tmp = create_instr(ctx, MIR_INSTR_TYPE_INFO, node);
	tmp->base.value.is_comptime     = true;
	tmp->base.value.addr_mode       = MIR_VAM_RVALUE;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	tmp->args = args;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_msg(struct context *ctx, struct ast *node, mir_instrs_t *args, enum mir_user_msg_kind kind) {
	struct mir_instr_msg *tmp = create_instr(ctx, MIR_INSTR_MSG, node);
	tmp->message_kind         = kind;
	for (usize i = 0; i < sarrlenu(args); ++i) {
		ref_instr(sarrpeek(args, i));
	}
	tmp->args = args;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_test_cases(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_TEST_CASES, node);
	tmp->value.is_comptime = true;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_cond_br(struct context *ctx, struct ast *node, struct mir_instr *cond, struct mir_instr_block *then_block, struct mir_instr_block *else_block, const bool is_static) {
	bassert(cond && then_block && else_block);
	ref_instr(&then_block->base);
	ref_instr(&else_block->base);
	struct mir_instr_cond_br *tmp = create_instr(ctx, MIR_INSTR_COND_BR, node);
	tmp->base.value.type          = ctx->builtin_types->t_void;
	tmp->base.ref_count           = MIR_NO_REF_COUNTING;
	tmp->cond                     = ref_instr(cond);
	tmp->then_block               = then_block;
	tmp->else_block               = else_block;
	append_current_block(ctx, &tmp->base);
	struct mir_instr_block *block = ast_current_block(ctx);
	if (!is_block_terminated(block)) terminate_block(block, &tmp->base);
	if (cond->kind == MIR_INSTR_BINOP) {
		((struct mir_instr_binop *)cond)->is_condition = true;
	} else if (cond->kind == MIR_INSTR_UNOP) {
		((struct mir_instr_unop *)cond)->is_condition = true;
	}
	return &tmp->base;
}

struct mir_instr *append_instr_br(struct context *ctx, struct ast *node, struct mir_instr_block *then_block) {
	bassert(then_block);
	ref_instr(&then_block->base);
	struct mir_instr_br *tmp = create_instr(ctx, MIR_INSTR_BR, node);
	tmp->base.value.type     = ctx->builtin_types->t_void;
	tmp->base.ref_count      = MIR_NO_REF_COUNTING;
	tmp->then_block          = then_block;

	struct mir_instr_block *block = ast_current_block(ctx);

	append_current_block(ctx, &tmp->base);
	if (!is_block_terminated(block)) terminate_block(block, &tmp->base);
	return &tmp->base;
}

struct mir_instr *
append_instr_switch(struct context *ctx, struct ast *node, struct mir_instr *value, struct mir_instr_block *default_block, bool user_defined_default, mir_switch_cases_t *cases) {
	bassert(default_block);
	bassert(cases);
	bassert(value);

	ref_instr(&default_block->base);
	ref_instr(value);

	for (usize i = 0; i < sarrlenu(cases); ++i) {
		struct mir_switch_case *c = &sarrpeek(cases, i);
		ref_instr(&c->block->base);
		ref_instr(c->on_value);
	}

	struct mir_instr_switch *tmp  = create_instr(ctx, MIR_INSTR_SWITCH, node);
	tmp->base.value.type          = ctx->builtin_types->t_void;
	tmp->base.ref_count           = MIR_NO_REF_COUNTING;
	tmp->value                    = value;
	tmp->default_block            = default_block;
	tmp->cases                    = cases;
	tmp->has_user_defined_default = user_defined_default;

	struct mir_instr_block *block = ast_current_block(ctx);

	append_current_block(ctx, &tmp->base);
	if (!is_block_terminated(block)) terminate_block(block, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_elem_ptr(struct context *ctx, struct ast *node, struct mir_instr *arr_ptr, struct mir_instr *index) {
	struct mir_instr *tmp = create_instr_elem_ptr(ctx, node, arr_ptr, index);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_phi(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp = create_instr_phi(ctx, node);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *_append_instr_member_ptr(struct context *ctx, append_instr_member_ptr_args_t *args) {
	struct mir_instr *tmp = _create_instr_member_ptr(ctx, args);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_load(struct context *ctx, struct ast *node, struct mir_instr *src, const bool is_deref) {
	struct mir_instr_load *tmp = create_instr(ctx, MIR_INSTR_LOAD, node);
	tmp->src                   = ref_instr(src);
	tmp->is_deref              = is_deref;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_addrof(struct context *ctx, struct ast *node, struct mir_instr *src) {
	struct mir_instr *tmp = create_instr_addrof(ctx, node, src);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_cond_insert(struct context *ctx, struct ast *node, struct mir_instr *cond, struct ast *then_block, struct ast *else_block) {
	bassert(then_block); // @Note 2026-01-17: Else block is optional.
	struct mir_instr_cond_insert *tmp = create_instr(ctx, MIR_INSTR_COND_INSERT, node);
	tmp->base.ref_count               = 0; // @Note 2026-01-18: Removed everytime after analyze.
	tmp->base.value.type              = ctx->builtin_types->t_void;
	tmp->base.value.addr_mode         = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime       = true;
	tmp->cond                         = ref_instr(cond);
	tmp->then_block                   = then_block;
	tmp->else_block                   = else_block;
	tmp->codegen                      = duplicate_codegen(ctx, ctx->codegen);

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_defer(struct context *ctx, struct ast *node, struct ast *code) {
	bassert(code);
	struct mir_instr_defer *tmp = create_instr(ctx, MIR_INSTR_DEFER, node);
	tmp->base.ref_count         = 0; // @Note 2026-01-18: Removed everytime after analyze.
	tmp->base.value.type        = ctx->builtin_types->t_void;
	tmp->base.value.addr_mode   = MIR_VAM_RVALUE;
	tmp->base.value.is_comptime = true;
	tmp->code                   = code;

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

// The break_parent_scope specifies last scope up the tree from defer owner scope to be included in defer list. Null means whole tree.
struct mir_instr *append_instr_defer_insert(struct context *ctx, struct ast *node, struct scope *break_parent_scope) {
	struct mir_instr *tmp = create_instr_defer_insert(ctx, node, break_parent_scope);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_unreachable(struct context *ctx, struct ast *node) {
	struct mir_instr_unreachable *tmp = create_instr(ctx, MIR_INSTR_UNREACHABLE, node);
	tmp->base.value.type              = ctx->builtin_types->t_void;
	tmp->base.ref_count               = MIR_NO_REF_COUNTING;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_debugbreak(struct context *ctx, struct ast *node) {
	struct mir_instr_debugbreak *tmp = create_instr(ctx, MIR_INSTR_DEBUGBREAK, node);
	tmp->base.value.type             = ctx->builtin_types->t_void;
	tmp->base.ref_count              = MIR_NO_REF_COUNTING;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_fn_proto(struct context *ctx, struct ast *node, struct mir_instr *type, struct mir_instr *user_type, bool schedule_analyze) {
	struct mir_instr_fn_proto *tmp = create_instr(ctx, MIR_INSTR_FN_PROTO, node);
	tmp->base.value.addr_mode      = MIR_VAM_LVALUE_CONST;
	tmp->base.value.is_comptime    = true;
	tmp->type                      = type;
	tmp->user_type                 = user_type;
	tmp->base.ref_count            = MIR_NO_REF_COUNTING;
	tmp->pushed_for_analyze        = schedule_analyze;

	push_into_gscope(ctx, &tmp->base);

	if (schedule_analyze) analyze_schedule(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_fn_group(struct context *ctx, struct ast *node, mir_instrs_t *variants) {
	bassert(variants);
	struct mir_instr_fn_group *tmp = create_instr(ctx, MIR_INSTR_FN_GROUP, node);
	tmp->base.value.addr_mode      = MIR_VAM_LVALUE_CONST;
	tmp->base.value.is_comptime    = true;
	tmp->base.ref_count            = MIR_NO_REF_COUNTING;
	tmp->variants                  = variants;

	for (usize i = 0; i < sarrlenu(variants); ++i) {
		struct mir_instr *v = sarrpeek(variants, i);
		ref_instr(v);
	}

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *
_append_instr_decl_ref(struct context *ctx, append_instr_decl_ref_args_t *args) {
	struct mir_instr_decl_ref *tmp = create_instr(ctx, MIR_INSTR_DECL_REF, args->node);
	tmp->scope                     = args->scope;
	tmp->scope_layer               = args->scope_layer;
	tmp->rid                       = args->rid;
	tmp->parent_unit               = args->parent_unit;

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_decl_direct_ref(struct context *ctx, struct ast *node, struct mir_instr *ref) {
	struct mir_instr *tmp                          = create_instr_decl_direct_ref(ctx, node, ref);
	((struct mir_instr_decl_direct_ref *)tmp)->ref = ref;
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *_append_instr_call(struct context *ctx, append_instr_call_args_t *args) {
	struct mir_instr *tmp = _create_instr_call(ctx, args);
	append_current_block(ctx, tmp);
	return tmp;
}

static struct mir_instr *_append_instr_decl_var(struct context *ctx, append_instr_decl_var_args_t *args) {
	bassert(args->id && "Missing id.");
	bassert(args->scope && "Missing scope.");
	struct mir_instr_decl_var *tmp = create_instr(ctx, MIR_INSTR_DECL_VAR, args->node);
	tmp->base.value.type           = ctx->builtin_types->t_void;
	tmp->base.ref_count            = MIR_NO_REF_COUNTING;
	tmp->type                      = ref_instr(args->type);
	tmp->init                      = ref_instr(args->init);
	const bool is_global           = !scope_is_local(args->scope);

	tmp->var = create_var(ctx,
	                      &(create_var_args_t){
	                          .decl_node         = args->node,
	                          .scope             = args->scope,
	                          .id                = args->id,
	                          .is_mutable        = args->is_mutable,
	                          .is_global         = is_global,
	                          .flags             = args->flags,
	                          .builtin_id        = args->builtin_id,
	                          .is_struct_typedef = args->is_struct_typedef,
	                          .is_arg_temporary  = args->is_arg_temporary,
	                          .arg_index         = args->arg_index,
	                      });

	if (is_global) {
		push_into_gscope(ctx, &tmp->base);
		analyze_schedule(ctx, &tmp->base);
	} else {
		append_current_block(ctx, &tmp->base);
	}
	set_compound_naked(args->init, false);
	return &tmp->base;
}

struct mir_instr *_create_instr_decl_var_impl(struct context *ctx, create_instr_decl_var_impl_args_t *args) {
	struct mir_instr_decl_var *tmp = create_instr(ctx, MIR_INSTR_DECL_VAR, args->node);
	tmp->base.value.type           = ctx->builtin_types->t_void;
	tmp->base.ref_count            = MIR_NO_REF_COUNTING;
	tmp->type                      = ref_instr(args->type);
	tmp->init                      = ref_instr(args->init);

	tmp->var = create_var_impl(ctx,
	                           &(create_var_impl_args_t){
	                               .decl_node             = args->node,
	                               .name                  = args->name,
	                               .is_mutable            = args->is_mutable,
	                               .is_global             = args->is_global,
	                               .is_global_inline_init = args->is_global_inline_init,
	                               .is_comptime           = args->is_comptime,
	                               .is_return_temporary   = args->is_return_temporary,
	                           });

	if (!args->init) setflag(tmp->var->flags, FLAG_NO_INIT);
	set_compound_naked(args->init, false);
	return &tmp->base;
}

struct mir_instr *_append_instr_decl_var_impl(struct context *ctx, append_instr_decl_var_impl_args_t *args) {
	struct mir_instr *tmp = _create_instr_decl_var_impl(ctx, args);
	if (args->is_global) {
		push_into_gscope(ctx, tmp);
		analyze_schedule(ctx, tmp);
	} else {
		append_current_block(ctx, tmp);
	}
	return tmp;
}

static struct mir_instr *append_instr_decl_member(struct context *ctx, append_instr_decl_member_args_t *args) {
	if (!args->id) args->id = args->node ? &args->node->data.ident.id : NULL;
	return append_instr_decl_member_impl(ctx, args);
}

static struct mir_instr *append_instr_decl_member_impl(struct context *ctx, append_instr_decl_member_args_t *args) {
	struct mir_instr_decl_member *tmp = create_instr(ctx, MIR_INSTR_DECL_MEMBER, args->node);
	tmp->base.value.is_comptime       = true;
	tmp->base.value.type              = ctx->builtin_types->t_void;
	tmp->base.ref_count               = MIR_NO_REF_COUNTING;
	tmp->type                         = ref_instr(args->type);
	tmp->tag                          = args->tag;

	tmp->member = create_member(ctx, args->node, args->id, -1, NULL);

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

static struct mir_instr *append_instr_decl_arg(struct context *ctx, append_instr_decl_arg_args_t *args) {
	ref_instr(args->value);
	struct mir_instr_decl_arg *tmp = create_instr(ctx, MIR_INSTR_DECL_ARG, args->node);
	tmp->base.value.is_comptime    = true;
	tmp->base.value.type           = ctx->builtin_types->t_void;

	tmp->base.ref_count = MIR_NO_REF_COUNTING;
	tmp->type           = ref_instr(args->type);

	tmp->arg = create_arg(ctx,
	                      .node                  = args->node,
	                      .id                    = args->id,
	                      .value                 = args->value,
	                      .flags                 = args->flags,
	                      .index                 = args->index,
	                      .entry                 = args->entry,
	                      .generation_call       = args->generation_call,
	                      .is_inside_declaration = args->is_inside_declaration,
	                      .is_inside_recipe      = args->is_inside_recipe);

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *
append_instr_decl_variant(struct context *ctx, struct ast *node, struct mir_instr *value, struct mir_instr *base_type, struct mir_variant *prev_variant, const bool is_flags) {
	struct mir_instr_decl_variant *tmp = create_instr(ctx, MIR_INSTR_DECL_VARIANT, node);
	tmp->base.value.is_comptime        = true;
	tmp->base.value.type               = ctx->builtin_types->t_void;
	tmp->base.value.addr_mode          = MIR_VAM_LVALUE_CONST;
	tmp->base.ref_count                = MIR_NO_REF_COUNTING;
	tmp->value                         = value;
	tmp->base_type                     = ref_instr(base_type);
	tmp->prev_variant                  = prev_variant;
	tmp->is_flags                      = is_flags;

	bassert(node && node->kind == AST_IDENT);
	struct id *id = &node->data.ident.id;
	tmp->variant  = create_variant(ctx, id, NULL, 0);

	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

inline struct mir_instr *append_instr_const_int(struct context *ctx, struct ast *node, struct mir_type *type, u64 val, bool is_volatile_type) {
	struct mir_instr *tmp = create_instr_const_int(ctx, node, type, val, is_volatile_type);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_type(struct context *ctx, struct ast *node, struct mir_type *type) {
	struct mir_instr *tmp = create_instr_const_type(ctx, node, type);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_scope(struct context *ctx, struct ast *node, struct scope *scope) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.type        = ctx->builtin_types->t_scope;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	tmp->value.is_comptime = true;
	MIR_CEV_WRITE_AS(struct scope *, &tmp->value, scope);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_float(struct context *ctx, struct ast *node, float val) {
	struct mir_instr *tmp = create_instr_const_float(ctx, node, val);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_double(struct context *ctx, struct ast *node, double val) {
	struct mir_instr *tmp = create_instr_const_double(ctx, node, val);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_bool(struct context *ctx, struct ast *node, bool val) {
	struct mir_instr *tmp = create_instr_const_bool(ctx, node, val);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_const_string(struct context *ctx, struct ast *node, str_t str) {
	// Build up string as compound expression of length and pointer to data.
	mir_instrs_t *values = arena_alloc(ctx->small_array_arena);

	struct mir_instr *len = create_instr_const_int(ctx, node, ctx->builtin_types->t_s64, str.len, false);
	struct mir_instr *ptr = create_instr_const_ptr(ctx, node, ctx->builtin_types->t_u8_ptr, (vm_stack_ptr_t)str.ptr);

	analyze_instr_rq(ctx, len);
	analyze_instr_rq(ctx, ptr);

	sarrput(values, len);
	sarrput(values, ptr);

	struct mir_instr_compound *compound = (struct mir_instr_compound *)append_instr_compound_impl(ctx, node, ctx->builtin_types->t_string_literal, values);

	compound->is_naked               = false;
	compound->base.value.is_comptime = true;
	compound->base.value.addr_mode   = MIR_VAM_RVALUE;
	compound->base.value.type        = ctx->builtin_types->t_string_literal;

	return &compound->base;
}

inline struct mir_instr *append_instr_const_char(struct context *ctx, struct ast *node, char c) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = ctx->builtin_types->t_u8;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	MIR_CEV_WRITE_AS(char, &tmp->value, c);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_null(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = create_type_null(ctx, ctx->builtin_types->t_u8_ptr);
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	MIR_CEV_WRITE_AS(void *, &tmp->value, NULL);
	append_current_block(ctx, tmp);
	return tmp;
}

inline struct mir_instr *append_instr_const_void(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp  = create_instr(ctx, MIR_INSTR_CONST, node);
	tmp->value.is_comptime = true;
	tmp->value.type        = ctx->builtin_types->t_void;
	tmp->value.addr_mode   = MIR_VAM_RVALUE;
	MIR_CEV_WRITE_AS(void *, &tmp->value, NULL);
	append_current_block(ctx, tmp);
	return tmp;
}

struct mir_instr *append_instr_ret(struct context *ctx, struct ast *node, struct mir_instr *value, bool expected_comptime) {
	if (value) ref_instr(value);

	struct mir_instr_ret *tmp = create_instr(ctx, MIR_INSTR_RET, node);
	tmp->base.value.type      = ctx->builtin_types->t_void;
	tmp->base.value.addr_mode = MIR_VAM_RVALUE;
	tmp->base.ref_count       = MIR_NO_REF_COUNTING;
	tmp->value                = value;
	tmp->expected_comptime    = expected_comptime;
	append_current_block(ctx, &tmp->base);
	struct mir_instr_block *block = ast_current_block(ctx);
	if (!is_block_terminated(block)) terminate_block(block, &tmp->base);
	struct mir_fn *fn = block->owner_fn;
	bassert(fn);
	fn->terminal_instr = tmp;
	return &tmp->base;
}

struct mir_instr *append_instr_store(struct context *ctx, struct ast *node, struct mir_instr *src, struct mir_instr *dest) {
	bassert(src && dest);
	struct mir_instr_store *tmp = create_instr(ctx, MIR_INSTR_STORE, node);
	tmp->base.value.type        = ctx->builtin_types->t_void;
	tmp->base.ref_count         = MIR_NO_REF_COUNTING;
	tmp->src                    = ref_instr(src);
	tmp->dest                   = ref_instr(dest);
	set_compound_naked(src, false);
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_binop(struct context *ctx, struct ast *node, struct mir_instr *lhs, struct mir_instr *rhs, enum binop_kind op) {
	bassert(lhs && rhs);
	struct mir_instr_binop *tmp = create_instr(ctx, MIR_INSTR_BINOP, node);
	tmp->lhs                    = ref_instr(lhs);
	tmp->rhs                    = ref_instr(rhs);
	tmp->op                     = op;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *append_instr_unop(struct context *ctx, struct ast *node, struct mir_instr *instr, enum unop_kind op) {
	bassert(instr);
	struct mir_instr_unop *tmp = create_instr(ctx, MIR_INSTR_UNOP, node);
	tmp->expr                  = ref_instr(instr);
	tmp->op                    = op;
	append_current_block(ctx, &tmp->base);
	return &tmp->base;
}

struct mir_instr *create_instr_vargs_impl(struct context *ctx, struct ast *node, struct mir_type *type, mir_instrs_t *values) {
	bassert(type);
	struct mir_instr_vargs *tmp = create_instr(ctx, MIR_INSTR_VARGS, node);
	tmp->type                   = type;
	tmp->values                 = values;
	return &tmp->base;
}

struct mir_instr *append_instr_call_loc(struct context *ctx, struct ast *node) {
	struct mir_instr *tmp = create_instr_call_loc(ctx, node, NULL);
	append_current_block(ctx, tmp);
	return tmp;
}

// analyze
void erase_instr_tree(struct mir_instr *instr, bool keep_root, bool force) {
#define erase(i) \
	if ((i) && (i)->state != MIR_IS_ERASED) { \
		sarrput(&queue, unref_instr((i))); \
	}
	if (!instr) return;
	instrs_t queue = SARR_ZERO;

	// Intentionally not use 'erase' macro here to catch errors!
	sarrput(&queue, instr);
	struct mir_instr *top;
	while (sarrlenu(&queue)) {
		top = sarrpop(&queue);
		if (!top) continue;

		bassert(isflag(top->state, MIR_IS_ANALYZED) && "Trying to erase instruction in non-analyzed state.");
		if (!force) {
			if (top->ref_count == MIR_NO_REF_COUNTING) continue;
			if (top->ref_count > 0) continue;
		}

		switch (top->kind) {
		case MIR_INSTR_COMPOUND: {
			struct mir_instr_compound *compound = (struct mir_instr_compound *)top;
			if (mir_is_zero_initialized(compound)) break;
			for (usize i = 0; i < sarrlenu(compound->values); ++i) {
				struct mir_instr *it = sarrpeek(compound->values, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_BINOP: {
			struct mir_instr_binop *binop = (struct mir_instr_binop *)top;
			erase(binop->rhs);
			erase(binop->lhs);
			break;
		}

		case MIR_INSTR_LOAD: {
			struct mir_instr_load *load = (struct mir_instr_load *)top;
			erase(load->src);
			break;
		}

		case MIR_INSTR_ALIGNOF: {
			struct mir_instr_alignof *alof = (struct mir_instr_alignof *)top;
			erase(alof->expr);
			break;
		}

		case MIR_INSTR_SIZEOF: {
			struct mir_instr_sizeof *szof = (struct mir_instr_sizeof *)top;
			erase(szof->expr);
			break;
		}

		case MIR_INSTR_ELEM_PTR: {
			struct mir_instr_elem_ptr *ep = (struct mir_instr_elem_ptr *)top;
			erase(ep->arr_ptr);
			erase(ep->index);
			break;
		}

		case MIR_INSTR_MEMBER_PTR: {
			struct mir_instr_member_ptr *mp = (struct mir_instr_member_ptr *)top;
			erase(mp->target_ptr);
			break;
		}

		case MIR_INSTR_TYPE_INFO: {
			struct mir_instr_type_info *info = (struct mir_instr_type_info *)top;
			erase(info->expr);
			break;
		}

		case MIR_INSTR_TYPEOF: {
			struct mir_instr_typeof *type_of = (struct mir_instr_typeof *)top;
			erase(type_of->expr);
			break;
		}

		case MIR_INSTR_CAST: {
			struct mir_instr_cast *cast = (struct mir_instr_cast *)top;
			erase(cast->expr);
			erase(cast->type);
			break;
		}

		case MIR_INSTR_CALL: {
			struct mir_instr_call *call = (struct mir_instr_call *)top;
			for (usize i = 0; i < sarrlenu(call->args); ++i) {
				struct mir_instr *it = sarrpeek(call->args, i);
				erase(it);
			}
			erase(call->callee);
			break;
		}

		case MIR_INSTR_ADDROF: {
			struct mir_instr_addrof *addrof = (struct mir_instr_addrof *)top;
			erase(addrof->src);
			break;
		}

		case MIR_INSTR_UNOP: {
			struct mir_instr_unop *unop = (struct mir_instr_unop *)top;
			erase(unop->expr);
			break;
		}

		case MIR_INSTR_TYPE_PTR: {
			struct mir_instr_type_ptr *tp = (struct mir_instr_type_ptr *)top;
			erase(tp->type);
			break;
		}

		case MIR_INSTR_TYPE_ENUM: {
			struct mir_instr_type_enum *te = (struct mir_instr_type_enum *)top;
			erase(te->base_type);

			for (usize i = 0; i < sarrlenu(te->variants); ++i) {
				struct mir_instr *it = sarrpeek(te->variants, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_TYPE_FN: {
			struct mir_instr_type_fn *tf = (struct mir_instr_type_fn *)top;
			erase(tf->ret_type);

			for (usize i = 0; i < sarrlenu(tf->args); ++i) {
				struct mir_instr *it = sarrpeek(tf->args, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_TYPE_FN_GROUP: {
			struct mir_instr_type_fn_group *group = (struct mir_instr_type_fn_group *)top;
			bassert(group->variants);
			for (usize i = 0; i < sarrlenu(group->variants); ++i) {
				struct mir_instr *it = sarrpeek(group->variants, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_TYPE_VARGS: {
			struct mir_instr_type_vargs *vargs = (struct mir_instr_type_vargs *)top;
			erase(vargs->elem_type);
			break;
		}

		case MIR_INSTR_TYPE_ARRAY: {
			struct mir_instr_type_array *ta = (struct mir_instr_type_array *)top;
			erase(ta->elem_type);
			erase(ta->len);
			break;
		}

		case MIR_INSTR_TYPE_DYNARR:
		case MIR_INSTR_TYPE_SLICE:
		case MIR_INSTR_TYPE_STRUCT: {
			struct mir_instr_type_struct *ts = (struct mir_instr_type_struct *)top;
			for (usize i = 0; i < sarrlenu(ts->members); ++i) {
				struct mir_instr *it = sarrpeek(ts->members, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_VARGS: {
			struct mir_instr_vargs *vargs = (struct mir_instr_vargs *)top;
			for (usize i = 0; i < sarrlenu(vargs->values); ++i) {
				struct mir_instr *it = sarrpeek(vargs->values, i);
				erase(it);
			}
			break;
		}

		case MIR_INSTR_USING: {
			struct mir_instr_using *using = (struct mir_instr_using *)top;
			erase(using->scope_expr);
			break;
		}

		case MIR_INSTR_COND_INSERT: {
			struct mir_instr_cond_insert *cond_insert = (struct mir_instr_cond_insert *)top;
			erase(cond_insert->cond);
			break;
		}

		case MIR_INSTR_BLOCK:
			continue;

		case MIR_INSTR_DECL_REF:
		case MIR_INSTR_DECL_MEMBER:
		case MIR_INSTR_DECL_ARG:
		case MIR_INSTR_DECL_VARIANT:
		case MIR_INSTR_CONST:
		case MIR_INSTR_DECL_DIRECT_REF:
		case MIR_INSTR_CALL_LOC:
		case MIR_INSTR_TYPE_POLY:
		case MIR_INSTR_MSG:
		case MIR_INSTR_UNROLL:
		case MIR_INSTR_ARG:
		case MIR_INSTR_DEFER:
		case MIR_INSTR_DEFER_INSERT:
			break;

		case MIR_INSTR_FN_PROTO:
		case MIR_INSTR_FN_GROUP:
			// Skip erase even in the force-erase mode.
			continue;

		default:
			babort("Missing erase for instruction '%s'", mir_instr_name(top));
		}

		if (keep_root && top == instr) continue;
		erase_instr(top);
	}
	sarrfree(&queue);

#undef erase
}

enum vm_interp_state evaluate(struct context *ctx, struct mir_instr *instr) {
	if (!instr) return VM_INTERP_PASSED;
	bassert(instr->state == MIR_IS_ANALYZED && "Non-analyzed instruction cannot be evaluated!");
	bassert(instr->state != MIR_IS_COMPLETE && "Instruction already evaluated!");
	// We can evaluate compile time know instructions only.
	if (!mir_is_comptime(instr)) return VM_INTERP_PASSED;

	// Special cases
	switch (instr->kind) {
	case MIR_INSTR_CALL: {
		// Call instruction must be evaluated and then later converted to constant in case it's
		// supposed to be called in compile time, otherwise we leave it as it is.
		struct mir_instr_call *call = (struct mir_instr_call *)instr;

		// Compile-time evaluated calls should be skipped while in function type recipe!
		if (!call->is_inside_recipe) {
			struct mir_fn *fn = mir_get_callee(call);
			if (!fn->is_fully_analyzed) return VM_INTERP_POSTPONE;
			const enum vm_interp_state state = vm_execute_comptime_call(ctx->vm, ctx->assembly, call);

			if (state != VM_INTERP_PASSED) {
				return state;
			}
		} else if (call->base.value.type->kind != MIR_TYPE_VOID) {
			// Replace call type inside recipe by placeholder since the function cannot be called.
			call->base.value.type = ctx->builtin_types->t_placeholer;
		}
		// Every call instruction has reference count set (at least) to one when it's generated
		// (function call can have some side-effects even if it's result is not used). However once
		// the call is evaluated in compile time and become constant later, there is no need to keep
		// it referenced when it's not used. (Function was already called and side-effect are
		// applied if any).
		unref_instr(&call->base);
		break;
	}

	case MIR_INSTR_DESIGNATOR:
		// Nothing for now?
		return VM_INTERP_PASSED;

	default:
		if (!vm_eval_instr(ctx->vm, ctx->assembly, instr)) {
			// Evaluation was aborted due to error.
			return VM_INTERP_ABORT;
		}
		break;
	}

	if (can_mutate_comptime_to_const(ctx, instr)) {
		if (mir_type_cmp(instr->value.type, ctx->builtin_types->t_string_literal)) {
			// This can be dangerous, we allow conversion from string view  to string literal here,
			// this seems fine, however string views used as return type of a compile time function
			// can point to any arbitrary data existing only in compile time.
			// We should address this issue somehow in general, and improve compile time checks of
			// compile time evaluated functions.
			instr->value.type->data.strct.is_string_literal = true;
		}
		erase_instr_tree(instr, true, true);
		mutate_instr(instr, MIR_INSTR_CONST);
	}

	return VM_INTERP_PASSED;
}

static struct result analyze_call_resolver(struct context *ctx, struct mir_instr *resolver) {
	bassert(resolver && "Expected resolver call.");
	bassert(mir_is_comptime(resolver));

	if (resolver->kind == MIR_INSTR_CALL) {
		bassert(resolver->state != MIR_IS_COMPLETE && "In case the resolver call is analyzed it's supposed to be already converted to "
		                                              "the constant value during evaluation!");
		struct result result = analyze_instr(ctx, resolver);
		if (result.state != ANALYZE_PASSED) return result;
	} else {
		bassert(resolver->kind == MIR_INSTR_CONST);
	}
	return PASS;
}

struct result analyze_resolve_type(struct context *ctx, struct mir_instr *resolver, struct mir_type **out_type) {
	struct result result = analyze_call_resolver(ctx, resolver);
	if (result.state != ANALYZE_PASSED) return result;

	// Type resolver was already executed during evaluation pass since it's comptime.
	struct mir_type *resolved = MIR_CEV_READ_AS(struct mir_type *, &resolver->value);
	// @Hack: Here we assume the null returned type from the resolver is placeholder type. This
	// allows using the compile-time known arguments as types of another argument while we analyze
	// function recipe and argument values are not known yet!
	if (resolved) {
		bmagic_assert(resolved);
		*out_type = resolved;
	} else {
		*out_type = ctx->builtin_types->t_placeholer;
	}
	return PASS;
}

struct result analyze_resolve_bool_expr(struct context *ctx, struct mir_instr *resolver, bool *out_bool) {
	struct result result = analyze_call_resolver(ctx, resolver);
	if (result.state != ANALYZE_PASSED) return result;
	*out_bool = MIR_CEV_READ_AS(bool, &resolver->value);
	return PASS;
}

struct result analyze_instr_toany(struct context *ctx, struct mir_instr_to_any *toany) {
	zone();
	struct mir_instr *expr      = toany->expr;
	struct mir_type  *any_type  = ctx->builtin_types->t_Any;
	struct mir_type  *expr_type = expr->value.type;

	bassert(any_type && expr && expr_type);

	struct id *missing_rtti_type_id = lookup_builtins_rtti(ctx);
	if (missing_rtti_type_id) {
		return_zone(WAIT(missing_rtti_type_id->hash));
	}

	struct mir_type *rtti_type       = expr_type;
	const bool       is_deref_needed = is_load_needed(expr);
	if (is_deref_needed) rtti_type = mir_deref_type(rtti_type);

	const bool is_type       = rtti_type->kind == MIR_TYPE_TYPE || rtti_type->kind == MIR_TYPE_FN;
	const bool is_tmp_needed = expr->value.addr_mode == MIR_VAM_RVALUE && !is_type;

	if (rtti_type->kind == MIR_TYPE_VOID) {
		report_error(INVALID_TYPE, expr->node, "Expression yields 'void' value and cannot be converted to Any.");
		return_zone(FAIL);
	}

	if (is_tmp_needed && expr_type->store_size_bytes > 0) {
		// Target expression is not allocated object on the stack, so we need to crate
		// temporary variable containing the value and fetch pointer to this variable.
		toany->expr_tmp = create_var_impl(ctx,
		                                  &(create_var_impl_args_t){
		                                      .name       = unique_name(ctx, IMPL_ANY_EXPR_TMP),
		                                      .alloc_type = rtti_type,
		                                  });
	}

	// Generate RTTI for expression's type.
	toany->rtti_type = rtti_type;
	rtti_gen(ctx, rtti_type);

	if (is_type) {
		bassert(mir_is_comptime(expr));
		bassert(!is_tmp_needed);

		vm_stack_ptr_t expr_data = NULL;
		if (is_deref_needed) {
			expr_data = *MIR_CEV_READ_AS(vm_stack_ptr_t *, &expr->value);
		} else {
			expr_data = MIR_CEV_READ_AS(vm_stack_ptr_t, &expr->value);
		}

		struct mir_type *rtti_data = NULL;

		switch (rtti_type->kind) {
		case MIR_TYPE_FN: {
			struct mir_fn *fn = (struct mir_fn *)expr_data;
			rtti_data         = fn->type;
			break;
		}

		case MIR_TYPE_TYPE: {
			rtti_data = (struct mir_type *)expr_data;
			break;
		}

		default:
			babort("Invalid expression type!");
		}

		bassert(rtti_data && "Missing specification type for RTTI generation!");
		toany->rtti_data = rtti_data;

		rtti_gen(ctx, rtti_data);
		erase_instr_tree(expr, false, true);
	}

	// This is temporary variable used for Any data.
	const str_t tmp_var_name = unique_name(ctx, IMPL_ANY_TMP);
	toany->tmp               = create_var_impl(ctx,
                                 &(create_var_impl_args_t){
	                                               .name       = tmp_var_name,
	                                               .alloc_type = any_type,
                                 });

	return_zone(PASS);
}

static struct mir_instr_block *trace_comptime_execution(struct mir_instr_br *start_br, struct mir_instr_block *dst_block) {
#define MAX_DEPTH 1024
	bassert(start_br->base.kind == MIR_INSTR_BR);

	struct mir_instr_block *block  = start_br->then_block;
	struct mir_instr_block *result = start_br->base.owner_block;
	bassert(result);
	bassert(block);

	int n = 0;
	while (block != dst_block && n++ < MAX_DEPTH) {
		struct mir_instr_br *br = (struct mir_instr_br *)block->terminal;
		bassert(br);
		if (br->base.kind != MIR_INSTR_BR) {
			// 2024-08-07 Maybe assert here?
			return NULL;
		}
		result = block;
		block  = br->then_block;
		bassert(block);
	}

	return result;
}

struct result analyze_instr_phi(struct context *ctx, struct mir_instr_phi *phi) {
	zone();
	struct mir_type *type = NULL;

	int  result_income_index  = -1;
	bool are_incomes_comptime = true;

	// 2024-08-07 Phi instruction is supposed to have 2 incomes before it's analyzed. This is a bit simplification of
	// rather complicated branching resolve we can find in C for example. Final value is composed in multiple steps
	// processing 2 incomes at a time.
	bassert(phi->num == 2);

	struct mir_instr_block *phi_owner_block = phi->base.owner_block;
	struct mir_instr       *origin_br       = phi->origin_br;
	struct mir_fn          *fn              = phi_owner_block->owner_fn;

	bassert(origin_br && (origin_br->kind == MIR_INSTR_COND_BR || origin_br->kind == MIR_INSTR_BR));

	struct mir_instr_block *result_block = NULL;
	if (origin_br->kind == MIR_INSTR_BR) {
		result_block = trace_comptime_execution((struct mir_instr_br *)origin_br, phi_owner_block);
		bassert(result_block);
	}

	for (s32 i = 0; i < phi->num; ++i) {
		bassert(phi->incoming_values[i]);
		bassert(phi->incoming_blocks[i]);
		bassert(i == 0 || type);
		const analyze_stage_fn_t *conf = i == 0 ? analyze_slot_conf_basic : analyze_slot_conf_default;
		if (analyze_slot(ctx, conf, &phi->incoming_values[i], type) != ANALYZE_PASSED) return_zone(FAIL);

		// @Note 2026-01-20: This complication was introduced by conditional compilation (static if) where analyze
		//                   pass might completely change block hierarchy in case static if is present in the function.
		//                   We essentially have to override incoming block in case it changes.
		//
		//                   There might be better solution to this, however I tried to encapsulate inserted code into
		//                   dedicated branch, but since the original block might get split in the middle the issue
		//                   is still present.
		//
		// @Note 2026-11-17: The insertion_boundary_id relates to remapping of phi income blocks while inserting new code during
		//                   analyze pass into existing block. Unique (instruction) ID is recorded and remapping should be
		//                   applied only in case phi instruction is older than this id (we don't want to remap income blocks
		//                   which were generated by insertion itself).
		s32 index = tbl_lookup_index(fn->phi_block_mapping, phi->incoming_blocks[i]);
		while (index != -1 && fn->phi_block_mapping[index].insertion_boundary_id > phi->base.id) {
			struct mir_instr_block *remapped = fn->phi_block_mapping[index].value;
			bassert(remapped != phi->incoming_blocks[i]);
			phi->incoming_blocks[i] = remapped;
			index                   = tbl_lookup_index(fn->phi_block_mapping, remapped);
		}

		struct mir_instr       *value = phi->incoming_values[i];
		struct mir_instr_block *block = phi->incoming_blocks[i];

		if (block == result_block) result_income_index = i;

		are_incomes_comptime = are_incomes_comptime && mir_is_comptime(value);
		if (!type) type = value->value.type;
	}

	bassert(result_block == NULL || result_income_index != -1);

	phi->base.value.type        = type;
	phi->base.value.addr_mode   = MIR_VAM_RVALUE;
	phi->base.value.is_comptime = are_incomes_comptime && result_income_index != -1;

	// 2024-08-07 In case the result income value is known (first income br instruction was optimized from conditional
	// to direct break, we can simplify the phi itself and remove unused income. However it does not mean the phi is
	// comptime, income values might be still runtime, even if there is just one.
	if (result_income_index != -1) {
		const int discard_income_index = result_income_index == 0 ? 1 : 0;

		struct mir_instr       *result_income_value  = phi->incoming_values[result_income_index];
		struct mir_instr_block *result_income_block  = phi->incoming_blocks[result_income_index];
		struct mir_instr       *discard_income_value = phi->incoming_values[discard_income_index];
		struct mir_instr_block *discard_income_block = phi->incoming_blocks[discard_income_index];

		unref_instr(discard_income_value);
		unref_instr(&discard_income_block->base);

		if (discard_income_value->ref_count == 0) {
			erase_instr_tree(discard_income_value, false, false);
		}

		if (are_incomes_comptime) {
			struct mir_instr_const *tmp = mutate_instr(&phi->base, MIR_INSTR_CONST);
			memcpy(&tmp->base.value, &result_income_value->value, sizeof(tmp->base.value));
			unref_instr(result_income_value);
			unref_instr(&result_income_block->base);

			if (result_income_value->ref_count == 0) {
				erase_instr_tree(result_income_value, false, false);
			}
		} else {
			phi->num                = 1;
			phi->incoming_values[0] = result_income_value;
			phi->incoming_blocks[0] = result_income_block;
		}
	}

	return_zone(PASS);
}

struct result analyze_instr_using(struct context *ctx, struct mir_instr_using *using) {
	zone();
	if (analyze_slot(ctx, analyze_slot_conf_basic, &using->scope_expr, NULL) != ANALYZE_PASSED) return_zone(FAIL);
	struct mir_instr *scope_expr = using->scope_expr;
	bassert(scope_expr);

	if (!mir_is_comptime(scope_expr)) goto INVALID;

	struct mir_type *type = scope_expr->value.type;
	bassert(type);
	struct scope *used_scope = NULL;

	switch (type->kind) {
	case MIR_TYPE_NAMED_SCOPE: {
		struct scope *scope = MIR_CEV_READ_AS(struct scope *, &scope_expr->value);
		bmagic_assert(scope);
		bassert(scope->kind == SCOPE_MODULE);
		used_scope = scope;
		break;
	}
	case MIR_TYPE_TYPE: {
		struct mir_type *inner_type = MIR_CEV_READ_AS(struct mir_type *, &scope_expr->value);
		bmagic_assert(inner_type);
		if (inner_type->kind == MIR_TYPE_ENUM) {
			used_scope = inner_type->data.enm.scope;
		} else {
			goto INVALID;
		}

		break;
	}
	default:
		goto INVALID;
	}

	bassert(used_scope);
	if (scope_is_subtree_of(using->scope, used_scope)) {
		report_warning(using->base.node, "Attempt to use current scope. The using statement will be ignored.");
	} else {
		scope_inject(using->scope, used_scope);
	}
	using->base.value.type = type;
	return_zone(PASS);

INVALID:
	report_error(INVALID_TYPE, scope_expr->node, "Expected scope or enumerator name.");
	return_zone(FAIL);
}

struct result analyze_instr_unroll(struct context *ctx, struct mir_instr_unroll *unroll) {
	/*

	@Note 2026-02-24: In general, the unroll is supposed to pick element at index of multi-value return result of call. However there
	                  there are other usecases as well. One important thing here is that call expression might be replaced by constant
	                  value in case it's known at compile-time. Also there is special usage requred by 'catch' error semantics.

	                  Unroll will be generated when source type is composit multi-value type, when source is used more than once:
	                  a, b :: return_single_value(), or unroll forces temporary variable generation (this is a special case for 'catch'
	                  expression; the call result containing error might be used at any arbitrary place in the error handling block,
	                  thus we need to store it into temporary declaration).

	                  Temporary is required in general for unroll to work properly, the source function must be called only once and
	                  we have to distribute all returned values into individual destinations.

	                  *Cases*
	                  a, b :: 10;                   | Translates to: a :: 10; b :: a;.
	                  a    :: single_value();       | Call used once, unroll removed.
	                  a    :: single_value#();      | Call (converted to const) used once, unroll removed.
	                  a, b :: single_value();       | Call used 2 times, generates temporary.
	                  a, b :: single_value#();      | Call (converted to const) used 2 times, generates temporary.

	                  a    :: multi_value();        | Call is multi-value, generates temporary.
	                  a, b :: multi_value();        | Call is multi-value, generates temporary.
	                  a    :: multi_value#();       | Call (converted to const) is multi-value, generates temporary.
	                  a, b :: multi_value#();       | Call (converted to const) is multi-value, generates temporary.

	                  single_value() catch;         | Forced to generate temporary.
	                  e :: single_value() catch;    | Forced to generate temporary.
	                  multi_value() catch;          | Forced to generate temporary.
	                  a, e :: multi_value() catch;  | Forced to generate temporary.

	*/

	zone();
	struct mir_instr *src   = unroll->src;
	u32               index = unroll->index;

	bassert(src && "Missing unroll input!");
	bassert(index >= 0 || index == (u32)UNROLL_LAST_INDEX);
	bassert(src->value.type);

	// @Note 2026-02-24: Invalid global variable initialization is handled later in 'analyze_instr_set_initializer'.
	const bool is_global  = !scope_is_local(unroll->base.node->owner_scope);
	const bool is_invalid = is_global && !mir_is_comptime(src);

	struct mir_type *src_type         = src->value.type;
	const bool       is_multi_value   = mir_is_composite_type(src_type) && src_type->data.strct.is_multi_value;
	const bool       is_unroll_needed = unroll->force_tmp || is_multi_value || (src->kind == MIR_INSTR_CALL && src->ref_count > 1) || (src->kind == MIR_INSTR_CONST && src->ref_count > 1);
	if (!is_unroll_needed || is_invalid) {
		// @Note 2026-02-19: Unroll will be removed in 'analyze_stage_unroll' pass.

		unroll->index                  = 0;
		unroll->base.value.type        = src_type;
		unroll->base.value.is_comptime = unroll->src->value.is_comptime;
		unroll->base.value.addr_mode   = unroll->src->value.addr_mode;

		return_zone(PASS);
	}

	struct mir_instr *tmp_var = src->tmp_var;
	if (!tmp_var) {
		tmp_var = create_instr_decl_var_impl(ctx,
		                                     .node                  = unroll->base.node,
		                                     .name                  = unique_name(ctx, IMPL_TMP),
		                                     .init                  = src,
		                                     .is_global_inline_init = is_global);
		insert_instr_after(src, tmp_var);
		const struct result r = analyze_instr(ctx, tmp_var);
		if (r.state != ANALYZE_PASSED) {
			return_zone(r);
		}
		src->tmp_var = tmp_var;
	}
	src = tmp_var;

	if (is_multi_value) {

		if (index == (u32)UNROLL_LAST_INDEX) {
			// @Note 2026-02-05: In case of UNROLL_LAST_INDEX we're supposed to set index to the last element, this is used for error
			//                   capture.
			index = ((u32)sarrlenu(src_type->data.strct.members) - 1);
		}

		if (src->kind == MIR_INSTR_DECL_VAR) {
			// @Note 2026-02-24: Referenced right here, because it's explicitly used in following member_ptr.
			src = ref_instr(create_instr_decl_direct_ref(ctx, unroll->base.node, src));
			insert_instr_before(&unroll->base, src);
			analyze_instr_rq(ctx, src);
		}

		struct mir_instr_member_ptr *member_ptr = mutate_instr(&unroll->base, MIR_INSTR_MEMBER_PTR);
		member_ptr->id_kind                     = MIR_INSTR_MEMBER_ID_INDEX;
		member_ptr->id.index                    = index;
		member_ptr->target_ptr                  = src;

	} else {

		struct mir_instr_decl_direct_ref *ref = mutate_instr(&unroll->base, MIR_INSTR_DECL_DIRECT_REF);
		ref->ref                              = ref_instr(src);
	}

	// @Note 2026-02-19: Unroll was mutated at this point and needs to be analyzed again, thus we postpone here.
	bassert(unroll->base.kind != MIR_INSTR_UNROLL);
	return_zone(POSTPONE);
}

static struct result analyze_instr_compound_regular(struct context *ctx, struct mir_instr_compound *cmp) {
	zone();
	bcheck_main_thread();

	struct id *missing_any = lookup_builtins_any(ctx);
	if (missing_any) return_zone(WAIT(missing_any->hash));

	if (cmp->is_multiple_return_value) {
		bassert(cmp->base.value.type == NULL && "Multi-return compound expression is supposed to have type of the return type of the "
		                                        "current function, not explicitly specified one!");
		// Compound expression used as multiple return value has no type specified; function
		// return type must by used.
		struct mir_fn *fn = mir_instr_owner_fn(&cmp->base);
		bassert(fn && fn->type);
		cmp->base.value.type = fn->type->data.fn.ret_type;
		bassert(cmp->base.value.type);
	} else if (!cmp->base.value.type && cmp->type) {
		// Generate load instruction if needed
		bassert(cmp->type->state == MIR_IS_COMPLETE);
		if (analyze_slot(ctx, analyze_slot_conf_basic, &cmp->type, NULL) != ANALYZE_PASSED) return_zone(FAIL);

		struct mir_instr *instr_type = cmp->type;
		if (instr_type->value.type->kind != MIR_TYPE_TYPE) {
			report_error(INVALID_TYPE, instr_type->node, "Expected type before compound expression.");
			return_zone(FAIL);
		}
		struct mir_type *type = MIR_CEV_READ_AS(struct mir_type *, &instr_type->value);
		bmagic_assert(type);
		cmp->base.value.type = type;
	} else if (!cmp->base.value.type) {
		bassert(cmp->type == NULL);
		cmp->base.value.type = ctx->builtin_types->t_inferred;
		return_zone(SKIP);
	}

	struct mir_type *type = cmp->base.value.type;
	bassert(type);

	cmp->base.value.is_comptime = true; // can be overridden later
	if (mir_is_zero_initialized(cmp)) return_zone(PASS);

	mir_instrs_t *values = cmp->values;
	bassert(values && "Values should be valid array in case the compound expression is not zero initialized.");

	switch (type->kind) {
	case MIR_TYPE_ARRAY: {
		// All array element values must be provided for now, we can eventually do something similar
		// like in C and allow users to address individual elements explicitly by indices, but we
		// keep it simple for now. I'm not sure if even similar feature in C is commonly used or
		// not.
		if (sarrlenu(values) != (usize)type->data.array.len) {
			report_error(INVALID_INITIALIZER,
			             cmp->base.node,
			             "Array initializer must explicitly set all array elements or "
			             "initialize array to 0 by zero initializer {}. Expected is "
			             "%llu but given %llu.",
			             (unsigned long long)type->data.array.len,
			             sarrlenu(values));
			return_zone(FAIL);
		}

		// Else iterate over values
		for (usize i = 0; i < sarrlenu(values); ++i) {
			struct mir_instr **value_ref = &sarrpeek(values, i);
			if ((*value_ref)->kind == MIR_INSTR_DESIGNATOR) {
				report_error(INVALID_INITIALIZER,
				             (*value_ref)->node,
				             "Invalid array element initializer! Designator can be used only for "
				             "composite types, sadly there is currently no way how to initialize "
				             "elements addressed by index.");
				return_zone(FAIL);
			}

			if (analyze_slot(ctx, analyze_slot_conf_default, value_ref, type->data.array.elem_type) != ANALYZE_PASSED) return_zone(FAIL);

			cmp->base.value.is_comptime = (*value_ref)->value.is_comptime ? cmp->base.value.is_comptime : false;
		}

		break;
	}

	case MIR_TYPE_DYNARR:
	case MIR_TYPE_SLICE:
	case MIR_TYPE_STRING:
	case MIR_TYPE_VARGS:
	case MIR_TYPE_STRUCT: {
		const usize memc = sarrlenu(type->data.strct.members);
		if (sarrlenu(values) != memc) {
			if (cmp->is_multiple_return_value) {
				// We expect exact value count for multiple return values.
				report_error(INVALID_INITIALIZER, cmp->base.node, "Expected %llu return values but given %llu.", (unsigned long long)memc, (unsigned long long)sarrlenu(values));
				return_zone(FAIL);
			} else if (sarrlenu(values) > memc) {
				// Too much values provided.
				report_error(INVALID_INITIALIZER,
				             cmp->base.node,
				             "Too much values provided to initialize the structure! Expected "
				             "%llu but given %llu.",
				             (unsigned long long)memc,
				             (unsigned long long)sarrlenu(values));
				return_zone(FAIL);
			}
		}

		// Else iterate over values and do the mapping
		ints_t     *value_member_mapping = arena_alloc(ctx->small_array_arena);
		ast_nodes_t initialized_members  = SARR_ZERO;
		sarraddn(&initialized_members, memc);
		memset(sarrdata(&initialized_members), 0, sizeof(void *) * sarrlenu(&initialized_members));

		struct scope    *scope = type->data.strct.scope;
		struct mir_type *member_type;
		s64              last_member_index = 0;
		bool             store_mapping     = false;

		struct mir_instr **value_ref;
		for (usize i = 0; i < sarrlenu(values); ++i, ++last_member_index) {
			value_ref = &sarrpeek(values, i);
			if ((*value_ref)->kind == MIR_INSTR_DESIGNATOR) {
				struct mir_instr_designator *designator = (struct mir_instr_designator *)*value_ref;
				bassert(designator->ident && designator->ident->kind == AST_IDENT);
				struct id *id = &designator->ident->data.ident.id;
				// We should have to support also inherited members from the base structures.
				struct scope_entry *found = NULL;
				scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
				                                       .id    = id,
				                                       .layer = type->data.strct.scope_layer,
				                                   },
				             &found,
				             1);
				if (!found) {
					str_buf_t type_name = mir_type2str(type, /* prefer_name */ true);
					report_error(INVALID_INITIALIZER,
					             designator->ident,
					             "Structure member designator '" STR_FMT "' does not refer to any member of initialized structure type '" STR_FMT "'.",
					             STR_ARG(id->str),
					             STR_ARG(type_name));
					put_tmp_str(type_name);
					goto STRUCT_FAILED;
				}
				bassert(found->kind == SCOPE_ENTRY_MEMBER);
				last_member_index = found->as.member->index;
				*value_ref        = designator->value;
				erase_instr(&designator->base);
				designator    = NULL;
				store_mapping = true;
			}

			if ((usize)last_member_index >= memc) {
				report_error(INVALID_INITIALIZER, (*value_ref)->node, "Too much values provided to initialize the structure!");
				goto STRUCT_FAILED;
			}

			sarrput(value_member_mapping, last_member_index);
			member_type = mir_get_struct_elem_type(type, (usize)last_member_index);
			if (analyze_slot(ctx, analyze_slot_conf_full, value_ref, member_type) != ANALYZE_PASSED) return_zone(FAIL);

			cmp->base.value.is_comptime = (*value_ref)->value.is_comptime ? cmp->base.value.is_comptime : false;
			struct ast *other_init      = sarrdata(&initialized_members)[last_member_index];
			if (other_init) {
				report_error(INVALID_INITIALIZER, (*value_ref)->node, "Structure member is already initialized.");
				report_note(other_init, "Previous initialization here.");
				goto STRUCT_FAILED;
			}
			sarrdata(&initialized_members)[last_member_index] = (*value_ref)->node;
		}

		if (store_mapping) {
			bassert(sarrlen(value_member_mapping) == sarrlen(values));
			cmp->value_member_mapping = value_member_mapping;
		}

		break;

	STRUCT_FAILED:
		sarrfree(&initialized_members);
		return_zone(FAIL);
	}

	default: {
		// Non-aggregate type.
		if (sarrlen(values) > 1) {
			struct mir_instr *value = sarrpeek(values, 1);
			report_error(INVALID_INITIALIZER, value->node, "One value only is expected for non-aggregate types.");
			return_zone(FAIL);
		}
		struct mir_instr        **value_ref = &sarrpeek(values, 0);
		const analyze_stage_fn_t *conf      = type ? analyze_slot_conf_default : analyze_slot_conf_basic;
		if (analyze_slot(ctx, conf, value_ref, type) != ANALYZE_PASSED) return_zone(FAIL);
		cmp->base.value.is_comptime = (*value_ref)->value.is_comptime;
	}
	}

	return_zone(PASS);
}

static struct result analyze_instr_compound_implicit(struct context *ctx, struct mir_instr_compound *cmp) {
	zone();
	bassert(cmp->base.value.type && "Missing type for implicit compound!");
	mir_instrs_t *values       = cmp->values;
	bool          all_comptime = true;
	for (usize i = 0; all_comptime && i < sarrlenu(values); ++i) {
		all_comptime &= mir_is_comptime(sarrpeek(values, i));
	}
	cmp->base.value.is_comptime = all_comptime;
	return_zone(PASS);
}

struct result analyze_instr_compound(struct context *ctx, struct mir_instr_compound *cmp) {
	zone();
	struct result result = PASS;
	if (cmp->base.is_implicit) {
		result = analyze_instr_compound_implicit(ctx, cmp);
	} else {
		result = analyze_instr_compound_regular(ctx, cmp);
	}

	if (result.state != ANALYZE_PASSED) return_zone(result);
	struct mir_type *type = cmp->base.value.type;
	bassert(type);

	if (!mir_is_global(&cmp->base) && cmp->is_naked) {
		bassert(cmp->tmp_var == NULL);
		// For naked non-compile time compounds we need to generate implicit temp storage to
		// keep all data.
		cmp->tmp_var = create_var_impl(ctx,
		                               &(create_var_impl_args_t){
		                                   .name       = unique_name(ctx, IMPL_COMPOUND_TMP),
		                                   .alloc_type = type,
		                                   .is_mutable = true,
		                               });
	}

	return_zone(PASS);
}

struct result analyze_instr_designator(struct context *ctx, struct mir_instr_designator *d) {
	zone();
	bassert(d->ident && d->ident->kind == AST_IDENT);
	bassert(d->value);
	return_zone(PASS);
}

struct result analyze_var(struct context *ctx, struct mir_var *var, const bool check_usage) {
	zone();
	if (!var->value.type) {
		babort("unknown declaration type");
	}
	switch (var->value.type->kind) {
	case MIR_TYPE_TYPE:
		// Type variable can be mutable in case it's used as return temporary variable, this
		// exception allows even types to be returned from compile time functions.
		if (isnotflag(var->iflags, MIR_VAR_MUTABLE) || isflag(var->iflags, MIR_VAR_RET_TMP)) break;
		report_error(INVALID_MUTABILITY, var->decl_node, "Type declaration must be immutable.");
		return_zone(FAIL);
	case MIR_TYPE_FN:
		report_error(INVALID_TYPE,
		             var->decl_node,
		             "Invalid type of the variable, functions can be referenced "
		             "only by pointers.");
		return_zone(FAIL);
	case MIR_TYPE_FN_GROUP:
		if (isnotflag(var->iflags, MIR_VAR_MUTABLE)) break;
		report_error(INVALID_MUTABILITY, var->decl_node, "Function group must be immutable.");
		return_zone(FAIL);
	case MIR_TYPE_VOID:
		// Allocated type is void type.
		report_error(INVALID_TYPE, var->decl_node, "Cannot allocate void variable.");
		return_zone(FAIL);
	case MIR_TYPE_NAMED_SCOPE:
		if (isflag(var->iflags, MIR_VAR_MUTABLE)) {
			report_error(INVALID_MUTABILITY, var->decl_node, "Named module import scope wrapper must be immutable.");
			return_zone(FAIL);
		}
		if (scope_is_local(var->entry->parent_scope)) {
			report_error(UNEXPECTED_DECL, var->decl_node, "Module import is allowed only in global scope for now.");
			return_zone(FAIL);
		}
		break;
	default:
		break;
	}

	if (isnotflag(var->iflags, MIR_VAR_IMPLICIT)) {
		commit_var(ctx, var, check_usage);
	}
	// Type declaration should not be generated in LLVM.
	const enum mir_type_kind var_type_kind = var->value.type->kind;
	setflagif(var->iflags, MIR_VAR_EMIT_LLVM, var_type_kind != MIR_TYPE_TYPE && var_type_kind != MIR_TYPE_FN_GROUP);
	// Just take note whether variable was fully analyzed.
	setflag(var->iflags, MIR_VAR_ANALYZED);
	return_zone(PASS);
}

struct result analyze_instr_set_initializer(struct context *ctx, struct mir_instr_set_initializer *si) {
	zone();
	bassert(si->dest && "Expected at least one variable.");
	// Just pre-scan to check if all destination variables are analyzed.
	bassert(si->dest->kind == MIR_INSTR_DECL_VAR);
	if (si->dest->state != MIR_IS_COMPLETE) {
		return_zone(POSTPONE); // PERFORMANCE: use wait???
	}

	struct mir_type *type = ((struct mir_instr_decl_var *)si->dest)->var->value.type;

	// When there is no source initialization value to set global we can omit type inferring and
	// initialization value slot analyze pass.
	const bool is_default = !si->src;
	if (!is_default) {
		const analyze_stage_fn_t *config = type ? analyze_slot_conf_default : analyze_slot_conf_basic;

		if (analyze_slot(ctx, config, &si->src, type) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		// Infer variable type if needed.
		if (!type) type = si->src->value.type;
	} else {
		// Generate default value based on type!
		bassert(type && "Missing variable initializer type for default global initializer!");
		struct mir_instr *default_init = create_default_value_for_type(ctx, type);
		insert_instr_before(&si->base, default_init);
		analyze_instr_rq(ctx, default_init);
		si->src = default_init;
	}

	bassert(type && "Missing variable initializer type for default global initializer!");
	bassert(type->kind != MIR_TYPE_VOID && "Global value cannot be void!");
	bassert(si->src && "Invalid global initializer source value.");

	// Global initializer must be compile time known.
	if (!mir_is_comptime(si->src)) {
		report_error(EXPECTED_COMPTIME, si->dest->node, "Global variables must be initialized with compile-time known value.");
		if (si->src->kind == MIR_INSTR_CALL) {
			report_note(si->src->node, "Consider use of compile-time call '#()'.");
		}

		return_zone(FAIL);
	}

	set_compound_naked(si->src, false);

	struct mir_var *var = ((struct mir_instr_decl_var *)si->dest)->var;
	bassert(var && "Missing struct mir_var for variable declaration!");
	bassert((isflag(var->iflags, MIR_VAR_GLOBAL) || isflag(var->iflags, MIR_VAR_STRUCT_TYPEDEF)) && "Only global variables can be initialized by initializer!");
	var->value.type = type;
	// Initializer value is guaranteed to be comptime so we just check variable mutability.
	// (mutable variables cannot be comptime)
	var->value.is_comptime = !isflag(var->iflags, MIR_VAR_MUTABLE);

	// Disable thread locality for some types.
	if (isflag(var->flags, FLAG_THREAD_LOCAL)) {
		switch (var->value.type->kind) {
		case MIR_TYPE_FN:
		case MIR_TYPE_FN_GROUP:
		case MIR_TYPE_TYPE:
			report_error(INVALID_TYPE, var->decl_node, "Invalid type of thread local variable.");
			return FAIL;
		default:
			break;
		}
	}

	struct result state = analyze_var(ctx, var, /* check_usage */ true);
	if (state.state != ANALYZE_PASSED) return_zone(state);

	if (!var->value.is_comptime) {
		// Global variables which are not compile time constants are allocated
		// on the stack, one option is to do allocation every time when we
		// invoke comptime function execution, but we don't know which globals
		// will be used by function and we also don't known whatever function
		// has some side effect or not. So we produce allocation here. Variable
		// will be stored in static data segment. There is no need to use
		// relative pointers here.
		vm_alloc_global(ctx->vm, ctx->assembly, var);
	}

	// Check whether variable is command_line_arguments, we store pointer to this variable
	// for later use (it's going to be set to user input arguments in case of compile-time
	// execution).
	if (var->builtin_id == BUILTIN_ID_COMMAND_LINE_ARGUMENTS) {
		bassert(!ctx->assembly->vm_run.command_line_arguments);
		ctx->assembly->vm_run.command_line_arguments = var;
	}

	return_zone(PASS);
}

struct result analyze_instr_vargs(struct context *ctx, struct mir_instr_vargs *vargs) {
	zone();

	struct id *missing_any = lookup_builtins_any(ctx);
	if (missing_any) return_zone(WAIT(missing_any->hash));

	struct mir_type *type   = vargs->type;
	mir_instrs_t    *values = vargs->values;
	bassert(type && values);
	type             = create_type_slice(ctx, MIR_TYPE_VARGS, NULL, create_type_ptr(ctx, type), false);
	const usize valc = sarrlen(values);
	if (valc > 0) {
		// Prepare tmp array for values
		const str_t      tmp_name = unique_name(ctx, IMPL_VARGS_TMP_ARR);
		struct mir_type *tmp_type = create_type_array(ctx, NULL, vargs->type, (u32)valc);

		vargs->arr_tmp = create_var_impl(ctx,
		                                 &(create_var_impl_args_t){
		                                     .name       = tmp_name,
		                                     .alloc_type = tmp_type,
		                                     .is_mutable = true,
		                                 });
	}

	{
		// Prepare tmp slice for vargs
		const str_t tmp_name = unique_name(ctx, IMPL_VARGS_TMP);

		vargs->vargs_tmp = create_var_impl(ctx,
		                                   &(create_var_impl_args_t){
		                                       .name       = tmp_name,
		                                       .alloc_type = type,
		                                       .is_mutable = true,
		                                       .is_global  = mir_is_global(&vargs->base),
		                                   });
	}

	struct mir_instr **value;
	for (usize i = 0; i < valc; ++i) {
		value = &sarrpeek(values, i);
		if (analyze_slot(ctx, analyze_slot_conf_full, value, vargs->type) != ANALYZE_PASSED) return_zone(FAIL);
	}

	vargs->base.value.type = type;
	return_zone(PASS);
}

struct result analyze_instr_elem_ptr(struct context *ctx, struct mir_instr_elem_ptr *elem_ptr) {
	zone();
	if (analyze_slot(ctx, analyze_slot_conf_default, &elem_ptr->index, ctx->builtin_types->t_s64) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	struct mir_instr *arr_ptr = elem_ptr->arr_ptr;
	bassert(arr_ptr);
	bassert(arr_ptr->value.type);

	const bool require_tmp = arr_ptr->kind == MIR_INSTR_CALL && !mir_is_pointer_type(arr_ptr->value.type);

	struct mir_type *arr_type = mir_is_pointer_type(elem_ptr->arr_ptr->value.type) ? mir_deref_type(arr_ptr->value.type) : arr_ptr->value.type;
	bassert(arr_type);

	if (!mir_is_array_type(arr_type)) {
		str_buf_t invalid_type_name = mir_type2str(arr_type, /* prefer_name */ true);
		report_error(INVALID_TYPE, arr_ptr->node, "Expected array or slice type, given '%s'.", str_buf_to_c(invalid_type_name));
		put_tmp_str(invalid_type_name);
		return_zone(FAIL);
	}

	if (require_tmp) {
		// GEP instruction requires source value to be pointer, this might not be fulfilled in case the
		// source is produced by call instruction. We have to allocate temporary and take its address here.

		bassert(arr_ptr->kind == MIR_INSTR_CALL);
		struct mir_instr_call *call    = (struct mir_instr_call *)arr_ptr;
		struct mir_instr      *tmp_var = call->base.tmp_var;
		if (!tmp_var) {
			tmp_var = create_instr_decl_var_impl(ctx,
			                                     .name = unique_name(ctx, IMPL_TMP),
			                                     .init = arr_ptr);
			insert_instr_after(arr_ptr, tmp_var);
			analyze_instr_rq(ctx, tmp_var);
			call->base.tmp_var = tmp_var;
		}

		tmp_var = create_instr_decl_direct_ref(ctx, arr_ptr->node, tmp_var);
		insert_instr_before(&elem_ptr->base, tmp_var);
		analyze_instr_rq(ctx, tmp_var);

		elem_ptr->arr_ptr = ref_instr(tmp_var);
		arr_ptr           = elem_ptr->arr_ptr; // update orig value
	}

	switch (arr_type->kind) {
	case MIR_TYPE_ARRAY: {
		if (mir_is_comptime(elem_ptr->index)) {
			const s64 len = arr_type->data.array.len;
			const s64 i   = MIR_CEV_READ_AS(s64, &elem_ptr->index->value);
			if (i >= len || i < 0) {
				report_error(BOUND_CHECK_FAILED,
				             elem_ptr->index->node,
				             "Array index is out of the bounds, array size is %lli so index must "
				             "fit in range from 0 to %lli.",
				             len,
				             len - 1);
				return_zone(FAIL);
			}
		}

		// setup ElemPtr instruction const_value type
		struct mir_type *elem_type = arr_type->data.array.elem_type;
		bassert(elem_type);
		elem_ptr->base.value.type = create_type_ptr(ctx, elem_type);
		break;
	}
	case MIR_TYPE_SLICE:
	case MIR_TYPE_STRING:
	case MIR_TYPE_VARGS:
	case MIR_TYPE_DYNARR: {
		// Support of direct slice access -> slice[N]
		// Since slice is special kind of structure data we need to handle
		// access to pointer and length later during execution. We cannot create
		// member pointer instruction here because we need check boundaries on
		// array later during runtime. This leads to special kind of elemptr
		// interpretation and IR generation also.

		// setup type
		struct mir_type *elem_type = mir_get_struct_elem_type(arr_type, MIR_SLICE_PTR_INDEX);
		bassert(elem_type);
		elem_ptr->base.value.type = elem_type;
		break;
	}

	default: {
		babort("Unexpected type");
	}
	}

	elem_ptr->base.value.addr_mode   = mir_is_comptime(arr_ptr) ? arr_ptr->value.addr_mode : MIR_VAM_LVALUE;
	elem_ptr->base.value.is_comptime = mir_is_comptime(arr_ptr) && mir_is_comptime(elem_ptr->index);
	return_zone(PASS);
}

struct result analyze_instr_member_ptr(struct context *ctx, struct mir_instr_member_ptr *member_ptr) {
#define IS_BUILTIN_MEMBER(kind) (member_ptr->id_kind == MIR_INSTR_MEMBER_ID_BUILTIN && member_ptr->id.builtin_id == (kind)) || \
	                                (member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT && is_builtin(member_ptr->id.ident, (kind)))

	zone();
	struct mir_instr *target_ptr = member_ptr->target_ptr;
	bassert(target_ptr);

	struct mir_type *target_type = target_ptr->value.type;
	bassert(target_type);

	enum mir_value_address_mode target_addr_mode = target_ptr->value.addr_mode;

	if (target_type->kind == MIR_TYPE_NAMED_SCOPE) {

		struct scope_entry *scope_entry = MIR_CEV_READ_AS(struct scope_entry *, &target_ptr->value);
		bmagic_assert(scope_entry);
		bassert(scope_entry->kind == SCOPE_ENTRY_NAMED_SCOPE && "Expected named scope.");
		struct scope *scope = scope_entry->as.scope;
		bmagic_assert(scope);

		bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
		struct id   *rid         = &member_ptr->id.ident->data.ident.id;
		struct unit *parent_unit = member_ptr->id.ident->location->unit;
		bassert(rid);
		bassert(parent_unit);

		struct mir_instr_decl_ref *decl_ref = (struct mir_instr_decl_ref *)mutate_instr(&member_ptr->base, MIR_INSTR_DECL_REF);
		decl_ref->scope                     = scope;
		decl_ref->scope_layer               = ctx->codegen->current_scope_layer;
		decl_ref->parent_unit               = parent_unit;
		decl_ref->rid                       = rid;

		decl_ref->ignore_scope_parents = true; // Do not lookup in parent scope tree!

		unref_instr(target_ptr);
		erase_instr_tree(target_ptr, false, false);

		return_zone(POSTPONE);
	}

	if (mir_is_pointer_type(target_type)) {
		target_type = mir_deref_type(target_type);
	}

	if (target_type->kind == MIR_TYPE_NAMED_SCOPE) {
		// generate load instruction if needed
		struct scope *scope = *MIR_CEV_READ_AS(struct scope **, &target_ptr->value);
		bmagic_assert(scope);
		bassert(scope->kind == SCOPE_MODULE);

		bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
		struct id   *rid         = &member_ptr->id.ident->data.ident.id;
		struct unit *parent_unit = member_ptr->id.ident->location->unit;
		bassert(rid);
		bassert(parent_unit);

		struct mir_instr_decl_ref *decl_ref = (struct mir_instr_decl_ref *)mutate_instr(&member_ptr->base, MIR_INSTR_DECL_REF);
		decl_ref->scope                     = scope;
		decl_ref->scope_layer               = ctx->codegen->current_scope_layer;
		decl_ref->parent_unit               = parent_unit;
		decl_ref->rid                       = rid;

		decl_ref->ignore_scope_parents = true; // Do not lookup in parent scope tree!

		unref_instr(target_ptr);
		erase_instr_tree(target_ptr, false, false);

		return_zone(POSTPONE);
	}

	// Array type
	if (target_type->kind == MIR_TYPE_ARRAY) {
		bassert(member_ptr->id_kind != MIR_INSTR_MEMBER_ID_INDEX);

		// check array builtin members
		if (IS_BUILTIN_MEMBER(BUILTIN_ID_ARR_LEN)) {
			// @Incomplete <2022-06-21 Tue> I don't remember why we need both checks here.
			// .len
			// mutate instruction into constant
			unref_instr(member_ptr->target_ptr);
			erase_instr_tree(member_ptr->target_ptr, false, false);
			struct mir_instr_const *len = (struct mir_instr_const *)mutate_instr(&member_ptr->base, MIR_INSTR_CONST);
			len->base.value.is_comptime = true;
			len->base.value.type        = ctx->builtin_types->t_s64;
			target_addr_mode            = MIR_VAM_RVALUE;
			MIR_CEV_WRITE_AS(s64, &len->base.value, target_type->data.array.len);
		} else if (IS_BUILTIN_MEMBER(BUILTIN_ID_ARR_PTR)) {
			// @Incomplete <2022-06-21 Tue> I don't remember why we need both checks here.
			// .ptr -> This will be replaced by:
			//     elemptr
			//     addrof
			// to match syntax: &array[0]
			struct mir_instr *index = create_instr_const_int(ctx, NULL, ctx->builtin_types->t_s64, 0, false);

			insert_instr_before(&member_ptr->base, index);

			struct mir_instr *elem_ptr = create_instr_elem_ptr(ctx, NULL, target_ptr, index);
			ref_instr(elem_ptr);

			insert_instr_before(&member_ptr->base, elem_ptr);

			analyze_instr_rq(ctx, index);
			analyze_instr_rq(ctx, elem_ptr);

			struct mir_instr_addrof *addrof_elem = (struct mir_instr_addrof *)mutate_instr(&member_ptr->base, MIR_INSTR_ADDROF);
			addrof_elem->base.state              = MIR_IS_PENDING;
			addrof_elem->src                     = elem_ptr;

			analyze_instr_rq(ctx, &addrof_elem->base);
		} else {
			bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
			report_error(INVALID_MEMBER_ACCESS, member_ptr->id.ident, "Unknown member.");
			return_zone(FAIL);
		}

		member_ptr->base.value.addr_mode = target_addr_mode;
		return_zone(PASS);
	}

	// Sub type member.
	if (target_type->kind == MIR_TYPE_TYPE) {
		bassert(member_ptr->id_kind != MIR_INSTR_MEMBER_ID_INDEX);

		// generate load instruction if needed
		if (analyze_slot(ctx, analyze_slot_conf_basic, &member_ptr->target_ptr, NULL) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		struct mir_type *sub_type = MIR_CEV_READ_AS(struct mir_type *, &member_ptr->target_ptr->value);
		bmagic_assert(sub_type);

		if (sub_type->kind == MIR_TYPE_ENUM) {
			bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
			struct ast *ident = member_ptr->id.ident;

			struct scope       *scope       = sub_type->data.enm.scope;
			const hash_t        scope_layer = sub_type->data.enm.scope_layer;
			struct scope_entry *found       = NULL;
			scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
			                                       .layer = scope_layer,
			                                       .id    = &ident->data.ident.id,
			                                   },
			             &found,
			             1);
			if (!found) {
				report_error(UNKNOWN_SYMBOL, ident, "Unknown enumerator variant.");
				return_zone(FAIL);
			}

			bassert(found->kind == SCOPE_ENTRY_VARIANT);

			member_ptr->scope_entry            = found;
			member_ptr->base.value.type        = found->as.variant->value_type;
			member_ptr->base.value.addr_mode   = target_addr_mode;
			member_ptr->base.value.is_comptime = true;
			return_zone(PASS);

		} else if (sub_type->kind == MIR_TYPE_ARRAY) {
			bassert(member_ptr->id_kind != MIR_INSTR_MEMBER_ID_INDEX);

			// check array builtin members
			if (IS_BUILTIN_MEMBER(BUILTIN_ID_ARR_LEN)) {
				// @Incomplete 2022-06-21: I don't remember why we need both checks here.
				// .len
				// mutate instruction into constant
				unref_instr(member_ptr->target_ptr);
				erase_instr_tree(member_ptr->target_ptr, false, false);
				struct mir_instr_const *len = (struct mir_instr_const *)mutate_instr(&member_ptr->base, MIR_INSTR_CONST);
				len->base.value.type        = ctx->builtin_types->t_type;
				len->base.value.addr_mode   = target_addr_mode;
				len->base.value.is_comptime = true;
				MIR_CEV_WRITE_AS(struct mir_type *, &len->base.value, ctx->builtin_types->t_s64);
				return_zone(PASS);
			} else if (IS_BUILTIN_MEMBER(BUILTIN_ID_ARR_PTR)) {
				// @Incomplete 2022-06-21: I don't remember why we need both checks here.
				// .ptr -> This will be replaced by:
				// mutate instruction into constant
				unref_instr(member_ptr->target_ptr);
				erase_instr_tree(member_ptr->target_ptr, false, false);
				struct mir_instr_const *len    = (struct mir_instr_const *)mutate_instr(&member_ptr->base, MIR_INSTR_CONST);
				len->base.value.type           = ctx->builtin_types->t_type;
				len->base.value.addr_mode      = target_addr_mode;
				len->base.value.is_comptime    = true;
				struct mir_type *elem_ptr_type = create_type_ptr(ctx, sub_type->data.array.elem_type);
				MIR_CEV_WRITE_AS(struct mir_type *, &len->base.value, elem_ptr_type);
				return_zone(PASS);
			} else {
				bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
				report_error(INVALID_MEMBER_ACCESS, member_ptr->id.ident, "Unknown member.");
				return_zone(FAIL);
			}

			member_ptr->base.value.addr_mode = target_addr_mode;
			return_zone(PASS);
		} else if (sub_type->kind == MIR_TYPE_POLY) {
			// @Hack
			member_ptr->scope_entry            = ctx->analyze->unnamed_entry;
			member_ptr->base.value.type        = ctx->builtin_types->t_type;
			member_ptr->base.value.addr_mode   = target_addr_mode;
			member_ptr->base.value.is_comptime = true;

			// @Cleanup: This should be inside evaluator
			MIR_CEV_WRITE_AS(struct mir_type *, &member_ptr->base.value, sub_type);
			return_zone(PASS);
		} else if (mir_is_composite_type(sub_type)) {
			bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT);
			struct ast *ident = member_ptr->id.ident;

			struct scope       *scope       = sub_type->data.strct.scope;
			const hash_t        scope_layer = sub_type->data.strct.scope_layer;
			struct scope_entry *found       = NULL;
			scope_lookup(ctx->assembly, scope, &(scope_lookup_args_t){
			                                       .layer = scope_layer,
			                                       .id    = &ident->data.ident.id,
			                                   },
			             &found,
			             1);
			if (!found) {
				report_error(UNKNOWN_SYMBOL, ident, "Unknown type member.");
				return_zone(FAIL);
			}

			bassert(found->kind == SCOPE_ENTRY_MEMBER);
			bassert(found->as.member && found->as.member->type);

			// @Hack
			member_ptr->scope_entry            = ctx->analyze->unnamed_entry;
			member_ptr->base.value.addr_mode   = target_addr_mode;
			member_ptr->base.value.is_comptime = true;
			member_ptr->base.value.type        = ctx->builtin_types->t_type;

			// @Cleanup: This should be inside evaluator
			MIR_CEV_WRITE_AS(struct mir_type *, &member_ptr->base.value, found->as.member->type);
			return_zone(PASS);
		}
	}

	bool additional_load_needed = false;
	if (mir_is_pointer_type(target_type)) {
		// We try to access structure member via pointer so we need one more load.
		additional_load_needed = true;
		target_type            = mir_deref_type(target_type);
		target_addr_mode       = MIR_VAM_LVALUE;
	}

	const bool is_global   = !scope_is_local(member_ptr->base.node->owner_scope);
	const bool require_tmp = !mir_is_pointer_type(member_ptr->target_ptr->value.type);

	// struct type
	if (mir_is_composite_type(target_type)) {
		bassert(member_ptr->id_kind != MIR_INSTR_MEMBER_ID_BUILTIN);

		// Check if structure type is complete, if not analyzer must wait for it!
		if (is_incomplete_struct_type(target_type)) {
			return_zone(WAIT(target_type->user_id->hash));
		}

		if (additional_load_needed) {
			member_ptr->target_ptr = insert_instr_load(ctx, member_ptr->target_ptr);
			analyze_instr_rq(ctx, member_ptr->target_ptr);
		}

		if (require_tmp) {
			struct mir_instr *tmp_var = member_ptr->target_ptr->tmp_var;
			if (!tmp_var) {
				tmp_var = create_instr_decl_var_impl(ctx,
				                                     .name                  = unique_name(ctx, IMPL_TMP),
				                                     .init                  = member_ptr->target_ptr,
				                                     .is_global_inline_init = is_global);
				insert_instr_after(member_ptr->target_ptr, tmp_var);
				analyze_instr_rq(ctx, tmp_var);
				member_ptr->target_ptr->tmp_var = tmp_var;
			}
			tmp_var = ref_instr(create_instr_decl_direct_ref(ctx, NULL, tmp_var));
			insert_instr_before(&member_ptr->base, tmp_var);
			struct result result = analyze_instr(ctx, tmp_var);
			if (result.state != ANALYZE_PASSED) {
				return result;
			}

			member_ptr->target_ptr = tmp_var;
		}

		struct mir_member *member = NULL;

		if (member_ptr->id_kind == MIR_INSTR_MEMBER_ID_IDENT) {
			struct ast *ident = member_ptr->id.ident;

			struct id       *rid  = &ident->data.ident.id;
			struct mir_type *type = target_type;

			struct scope_entry *found = lookup_composit_member(ctx, target_type, rid, &type);

			// Check if member was found in base type's scope.
			if (found && found->parent_scope != target_type->data.strct.scope) {
				// @HACK: It seems to be the best way for now just create implicit
				// cast to desired base type and use this as target, that also
				// should solve problems with deeper nesting (bitcast of pointer is
				// better then multiple GEPs?)
				if (is_load_needed(member_ptr->target_ptr)) {
					member_ptr->target_ptr = insert_instr_addrof(ctx, member_ptr->target_ptr);
					analyze_instr_rq(ctx, member_ptr->target_ptr);
				}
				member_ptr->target_ptr = insert_instr_cast(ctx, member_ptr->target_ptr, create_type_ptr(ctx, type));
				analyze_instr_rq(ctx, member_ptr->target_ptr);
			}

			if (!found) {
				// Member not found!
				report_error(UNKNOWN_SYMBOL, ident, "Unknown structure member.");
				return_zone(FAIL);
			}

			bassert(found->kind == SCOPE_ENTRY_MEMBER);
			member = found->as.member;
		} else {
			bassert(member_ptr->id_kind == MIR_INSTR_MEMBER_ID_INDEX);
			const u32 index = member_ptr->id.index;

			mir_members_t *members = target_type->data.strct.members;
			if (index >= sarrlenu(members)) {
				// Member not found!
				report_error(INVALID_EXPR, member_ptr->base.node, "Multi-value expression does not provide required value with index %u. Provided value count is %llu.", index, sarrlenu(members));
				return_zone(FAIL);
			}

			member = sarrpeek(members, index);
		}

		bassert(member);

		// setup member_ptr type
		struct mir_type *member_ptr_type   = create_type_ptr(ctx, member->type);
		member_ptr->base.value.type        = member_ptr_type;
		member_ptr->base.value.addr_mode   = target_addr_mode;
		member_ptr->base.value.is_comptime = mir_is_comptime(target_ptr);
		member_ptr->scope_entry            = member->entry;

		return_zone(PASS);
	}

	// Invalid
	str_buf_t type_name = mir_type2str(target_ptr->value.type, /* prefer_name */ true);
	report_error(INVALID_TYPE, target_ptr->node, "Expected structure or enumerator type, got '" STR_FMT "'.", STR_ARG(type_name));
	put_tmp_str(type_name);
	return_zone(FAIL);

#undef IS_BUILTIN_MEMBER
}

struct result analyze_instr_addrof(struct context *ctx, struct mir_instr_addrof *addrof) {
	zone();
	bassert(addrof->src);
	bassert(addrof->src->state != MIR_IS_ERASED && "Taking adress of erased instruction!");
	if (addrof->src->state != MIR_IS_COMPLETE) return_zone(POSTPONE);

	if (analyze_slot(ctx, analyze_slot_conf_minimal, &addrof->src, NULL) != ANALYZE_PASSED) return_zone(FAIL);

	struct mir_instr                 *src           = addrof->src;
	const enum mir_value_address_mode src_addr_mode = src->value.addr_mode;

	struct mir_type *type = src->value.type;
	bmagic_assert(type);

	const bool can_grab_address = src_addr_mode == MIR_VAM_LVALUE || src_addr_mode == MIR_VAM_LVALUE_CONST || type->kind == MIR_TYPE_FN;

	if (type->kind == MIR_TYPE_FN) {
		struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, &src->value);
		bmagic_assert(fn);
		if (isflag(fn->flags, FLAG_INTRINSIC)) {
			report_error(EXPECTED_DECL,
			             addrof->base.node,
			             "Cannot take the address of an intrinsic function.");
			report_note(fn->decl_node, "Function declared here:");
			return_zone(FAIL);
		}

		if (fn->recipe_ext && fn->recipe_ext->flavor) {
			enum mir_fn_recipe_flavor flavor = fn->recipe_ext->flavor;
			if (isflag(flavor, MIR_FN_RECIPE_FLAVOR_POLY)) {
				report_error(EXPECTED_DECL,
				             addrof->base.node,
				             "Cannot take the address of polymorph function, its implementation may differ based on call side arguments, so the memory location may be ambiguous.");
				report_note(fn->decl_node, "Function declared here:");
			} else if (isflag(flavor, MIR_FN_RECIPE_FLAVOR_COMPTIME_ARGS)) {
				report_error(EXPECTED_DECL,
				             addrof->base.node,
				             "Cannot take the address of compile-time generated function, the implementation may differ based on call-side arguments. Compile-time generated function is function having at least one comptime argument.");
				report_note(fn->decl_node, "Function declared here:");
			} else {
				BL_UNREACHABLE;
			}
			return_zone(FAIL);
		} else if (isflag(fn->flags, FLAG_COMPTIME)) {
			report_error(EXPECTED_DECL, addrof->base.node, "Cannot take the address of comptime marked function. It has no valid representation in runtime.");
			report_note(fn->decl_node, "Function declared here:");
		}

		// @Note: Here we increase function ref count.
		++fn->ref_count;
		type = create_type_ptr(ctx, type);
	}

	if (!can_grab_address) {
		report_error(EXPECTED_DECL, addrof->base.node, "Cannot take the address of unallocated object.");
		return_zone(FAIL);
	}

	addrof->base.value.type        = type;
	addrof->base.value.is_comptime = addrof->src->value.is_comptime;
	addrof->base.value.addr_mode   = MIR_VAM_LVALUE;
	bassert(addrof->base.value.type && "invalid type");
	return_zone(PASS);
}

struct result analyze_instr_cast(struct context *ctx, struct mir_instr_cast *cast, bool analyze_op_only) {
	zone();
	struct mir_type *dest_type = cast->base.value.type;

	if (!analyze_op_only) {
		if (!dest_type && !cast->auto_cast) {
			struct result result = analyze_resolve_type(ctx, cast->type, &dest_type);
			if (result.state != ANALYZE_PASSED) return_zone(result);
		}

		const analyze_stage_fn_t *config = cast->base.is_implicit ? analyze_slot_conf_dummy : analyze_slot_conf_basic;

		if (analyze_slot(ctx, config, &cast->expr, dest_type) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		bassert(cast->expr->value.type && "invalid cast source type");

		if (!dest_type && cast->auto_cast) {
			dest_type = cast->expr->value.type;
		}
	}

	bassert(dest_type && "invalid cast destination type");
	bassert(cast->expr->value.type && "invalid cast source type");

	struct mir_type *expr_type = cast->expr->value.type;

	// Setup const int type.
	if (analyze_stage_propagate_volatile_type(ctx, NULL, &cast->expr, dest_type, false) == ANALYZE_STAGE_BREAK) {
		cast->op = MIR_CAST_NONE;
		goto DONE;
	}

	cast->op = get_cast_op(expr_type, dest_type);
	if (cast->op == MIR_CAST_INVALID) {
		error_types(ctx, expr_type, dest_type, cast->base.node, "Invalid cast from '%s' to '%s'.");
		return_zone(FAIL);
	}

DONE:
	cast->base.value.type        = dest_type;
	cast->base.value.is_comptime = cast->expr->value.is_comptime;

	return_zone(PASS);
}

struct result analyze_instr_sizeof(struct context *ctx, struct mir_instr_sizeof *szof) {
	zone();
	if (!szof->expr) {
		if (sarrlenu(szof->args) != 1) {
			report_invalid_call_argument_count(ctx, szof->base.node, 1, sarrlenu(szof->args));
			return_zone(FAIL);
		}
		szof->expr = sarrpeek(szof->args, 0);
	}

	if (!szof->resolved_type) {
		if (analyze_slot(ctx, analyze_slot_conf_basic, &szof->expr, NULL) == ANALYZE_PASSED) {
			szof->resolved_type = szof->expr->value.type;
			if (szof->resolved_type->kind == MIR_TYPE_TYPE) {
				szof->resolved_type = MIR_CEV_READ_AS(struct mir_type *, &szof->expr->value);
				bmagic_assert(szof->resolved_type);
			}
		} else {
			return_zone(FAIL);
		}
	}
	bassert(szof->resolved_type);

	if (is_incomplete_struct_type(szof->resolved_type)) {
		// No need to do e deep check, only pointers to incomplete types are allowed so far.
		struct mir_type *incomplete = szof->resolved_type;
		if (incomplete->user_id) return_zone(WAIT(incomplete->user_id->hash));
		return_zone(POSTPONE);
	}

	const usize bytes = szof->resolved_type->store_size_bytes;
	bassert(bytes > 0);

	// sizeof operator needs only type of input expression so we can erase whole call
	// tree generated to get this expression
	unref_instr(szof->expr);
	erase_instr_tree(szof->expr, false, false);
	MIR_CEV_WRITE_AS(u64, &szof->base.value, bytes);
	return_zone(PASS);
}

struct result analyze_instr_alignof(struct context *ctx, struct mir_instr_alignof *alof) {
	zone();
	if (!alof->expr) {
		if (sarrlenu(alof->args) != 1) {
			report_invalid_call_argument_count(ctx, alof->base.node, 1, sarrlenu(alof->args));
			return_zone(FAIL);
		}
		alof->expr = sarrpeek(alof->args, 0);
	}

	if (analyze_slot(ctx, analyze_slot_conf_basic, &alof->expr, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	struct mir_type *type = alof->expr->value.type;
	bassert(type);

	if (type->kind == MIR_TYPE_TYPE) {
		type = MIR_CEV_READ_AS(struct mir_type *, &alof->expr->value);
		bmagic_assert(type);
	}

	MIR_CEV_WRITE_AS(s32, &alof->base.value, (s32)type->alignment);
	return_zone(PASS);
}

struct result analyze_instr_typeof(struct context *ctx, struct mir_instr_typeof *type_of) {
	zone();
	if (!type_of->expr) {
		if (sarrlenu(type_of->args) != 1) {
			report_invalid_call_argument_count(ctx, type_of->base.node, 1, sarrlenu(type_of->args));
			return_zone(FAIL);
		}
		type_of->expr = sarrpeek(type_of->args, 0);
	}
	bassert(type_of->base.value.type == ctx->builtin_types->t_type);
	if (analyze_slot(ctx, analyze_slot_conf_basic, &type_of->expr, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}
	const struct mir_type *expr_type = type_of->expr->value.type;
	bassert(expr_type);
	switch (expr_type->kind) {
	case MIR_TYPE_NAMED_SCOPE:
		report_error(INVALID_TYPE, type_of->expr->node, "Invalid expression for typeof operator.");
		return_zone(FAIL);
	default:
		break;
	}
	return_zone(PASS);
}

struct result analyze_instr_type_info(struct context *ctx, struct mir_instr_type_info *type_info) {
	zone();
	if (!type_info->rtti_type) {
		if (!type_info->expr) {
			if (sarrlenu(type_info->args) != 1) {
				report_invalid_call_argument_count(ctx, type_info->base.node, 1, sarrlenu(type_info->args));
				return_zone(FAIL);
			}
			type_info->expr = sarrpeek(type_info->args, 0);
		}
		struct id *missing_rtti_type_id = lookup_builtins_rtti(ctx);
		if (missing_rtti_type_id) {
			return_zone(WAIT(missing_rtti_type_id->hash));
		}
		if (analyze_slot(ctx, analyze_slot_conf_basic, &type_info->expr, NULL) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}
		struct mir_type *type = type_info->expr->value.type;
		bmagic_assert(type);
		if (type->kind == MIR_TYPE_TYPE) {
			type = MIR_CEV_READ_AS(struct mir_type *, &type_info->expr->value);
			bmagic_assert(type);
		}
		type_info->rtti_type = type;
	}

	// In case the required type is incomplete, we have to wait!
	struct mir_type *incomplete_type = is_incomplete_type(ctx, type_info->rtti_type);
	if (incomplete_type) {
		if (incomplete_type->user_id) return_zone(WAIT(incomplete_type->user_id->hash));
		return_zone(POSTPONE);
	}
	if (type_info->rtti_type->kind == MIR_TYPE_NAMED_SCOPE) {
		report_error(INVALID_TYPE, type_info->expr->node, "No type info available for scope type.");
		return_zone(FAIL);
	}
	if (type_info->rtti_type->kind == MIR_TYPE_FN && type_info->rtti_type->data.fn.is_polymorph) {
		report_error(INVALID_TYPE, type_info->expr->node, "No type info available for polymorph function recipe.");
		return_zone(FAIL);
	}
	rtti_gen(ctx, type_info->rtti_type);
	type_info->base.value.type = ctx->builtin_types->t_TypeInfo_ptr;

	erase_instr_tree(type_info->expr, false, true);
	return_zone(PASS);
}

static struct result lookup_ref(struct context *ctx, const struct mir_instr_decl_ref *ref, struct scope_entry **out_found, bool *out_of_function) {
	zone();
	bassert(out_found);
	bcheck_main_thread();

	// Currently we report max 8 ambiguous results, note that this might be later used for implicit function
	// overloading if we decide to support it.
	struct scope_entry *found[8];
	s32                 found_num = 0;

	scope_lookup_args_t lookup_args = {
	    .layer           = ref->scope_layer,
	    .id              = ref->rid,
	    .out_of_function = out_of_function,
	};

	// In case the private scope is present, we have to search it too. Because the private scope can exist only
	// in non-local scopes, we can reach global scope even if searching from the private one.
	// Note that local symbols might shadow global ones.

	if (ref->ignore_scope_parents) {
		// We're searching just ref->scope so there should not be any ambiguous symbols, these should be already reported
		// as symbol collisiton on symbol registration.
		lookup_args.in_tree = false;
		found_num           = scope_lookup(ctx->assembly, ref->scope, &lookup_args, found, 1);
	} else {
		lookup_args.in_tree = true;

		// Search local scopes (function bodies) first.
		lookup_args.local_only = true;
		found_num              = scope_lookup(ctx->assembly, ref->scope, &lookup_args, found, static_arrlenu(found));
		lookup_args.local_only = false;

		if (!found_num) {
			// Private scope is parented on module private scope in case the is one.
			struct scope *scope = ref->parent_unit->private_scope;
			if (!scope) scope = ref->parent_unit->module ? ref->parent_unit->module->private_scope : NULL;
			if (!scope) scope = scope_find_closest_global(ref->scope);
			bassert(scope);

			found_num = scope_lookup(ctx->assembly, scope, &lookup_args, found, static_arrlenu(found));
		}
	}

	if (found_num > 1) {
		report_error(AMBIGUOUS, ref->base.node, "Symbol is ambiguous. Multiple symbols with the same name found.");
		for (s32 i = 0; i < found_num; ++i) {
			report_note(found[i]->node, "Possible implementation found here.");
		}
		return_zone(FAIL);
	}

	if (!found_num) return_zone(WAIT(ref->rid->hash));
	bassert(found_num == 1);
	*out_found = found[0];

	return_zone(PASS);
}

struct result analyze_instr_decl_ref(struct context *ctx, struct mir_instr_decl_ref *ref) {
	zone();
	if (!ref->scope) {
		// @Note 2025-12-07: Scope is not known '.FOO' syntax for enums.
		ref->base.value.type = ctx->builtin_types->t_inferred;
		return_zone(SKIP);
	}

	struct scope_entry *found           = ref->scope_entry;
	bool                out_of_function = false;

	if (!found) {
		struct result r = lookup_ref(ctx, ref, &found, &out_of_function);
		if (r.state != ANALYZE_PASSED) return_zone(r);
		bassert(found);
		ref->scope_entry = found;
	}

	if (found->node && ref->base.node &&
	    scope_is_local(found->parent_scope) && scope_is_local(ref->base.node->owner_scope) &&
	    scope_is_subtree_of(ref->base.node->owner_scope, found->parent_scope)) {
		// 2024-08-12 It's actually possible, the symbol goes after it's usage, for example we can have local
		// struct type definition with tag defined after. Struct type is resolved in separate block so, we get to
		// tag definition even when structure type is not complete yet. This might lead to breaking rules of
		// definition flow in local scopes.
		if (found->node->location->line > ref->base.node->location->line) {
			str_t sym_name = ref->rid->str;
			report_error(UNKNOWN_SYMBOL, ref->base.node, "Symbol '" STR_FMT "' is used before it is declared.", STR_ARG(sym_name));
			report_note(found->node, "Symbol declaration found here.");
			return_zone(FAIL);
		}
	}

	if (found->kind == SCOPE_ENTRY_INCOMPLETE) {
		return_zone(WAIT(ref->rid->hash));
	}

	scope_entry_ref(found);
	switch (found->kind) {
	case SCOPE_ENTRY_FN: {
		struct mir_fn *fn = found->as.fn;
		bassert(fn);
		struct mir_type *type = fn->type;
		bassert(type);

		ref->base.value.type        = type;
		ref->base.value.is_comptime = true;
		ref->base.value.addr_mode   = MIR_VAM_RVALUE;

		// CLEANUP: We should be able to delete this line but, it's not working in
		// all test cases.
		//
		// We increase ref_count when function is called and also if we take address
		// of it, but it's probably not handle all possible cases. So I leave this
		// problem open, basically it's not an issue to have invalid function
		// reference count, main goal is not to have zero ref count for function
		// which are used.
		++fn->ref_count;

		const bool is_in_group = ref->scope->kind == SCOPE_FN_GROUP;

		// Report if the referenced function is obsolete.
		if (isflag(fn->flags, FLAG_OBSOLETE) && !is_in_group) {
			report_warning(ref->base.node, "Function is marked as obsolete. " STR_FMT "", STR_ARG(fn->obsolete_message));
		}
		break;
	}

	case SCOPE_ENTRY_TYPE: {
		ref->base.value.type        = ctx->builtin_types->t_type;
		ref->base.value.is_comptime = true;
		ref->base.value.addr_mode   = MIR_VAM_RVALUE;
		break;
	}

	case SCOPE_ENTRY_NAMED_SCOPE: {
		ref->base.value.type        = ctx->builtin_types->t_scope;
		ref->base.value.is_comptime = true;
		ref->base.value.addr_mode   = MIR_VAM_RVALUE;
		break;
	}

	case SCOPE_ENTRY_VARIANT: {
		struct mir_variant *variant = found->as.variant;
		bassert(variant);
		struct mir_type *type = variant->value_type;
		bassert(type);
		type                        = create_type_ptr(ctx, type);
		ref->base.value.type        = type;
		ref->base.value.is_comptime = true;
		ref->base.value.addr_mode   = MIR_VAM_RVALUE;
		break;
	}

	case SCOPE_ENTRY_VAR: {
		struct mir_var *var = found->as.var;
		bassert(var);
		if (var->value.is_comptime && !isflag(var->iflags, MIR_VAR_ANALYZED)) {
			return_zone(POSTPONE);
		}

		struct mir_type *type = var->value.type;
		bassert(type);
		++var->ref_count;
		// Check if we try get reference to incomplete structure type.
		if (type->kind == MIR_TYPE_TYPE && !mir_is_in_comptime_fn(&ref->base)) {
			struct mir_type *t = MIR_CEV_READ_AS(struct mir_type *, &var->value);
			bmagic_assert(t);
			if (!ref->accept_incomplete_type && is_incomplete_struct_type(t)) {
				bassert(t->user_id);
				return_zone(WAIT(t->user_id->hash));
			}
		} else if (!isflag(var->iflags, MIR_VAR_GLOBAL) && out_of_function) {
			// Here we must handle situation when we try to reference variables declared in parent
			// functions of local functions. (We try to implicitly capture those variables and this
			// leads to invalid LLVM IR.)
			report_error(INVALID_REFERENCE, ref->base.node, "Attempt to reference variable from parent function. This is not allowed.");
			report_note(var->decl_node, "Variable declared here:");
			return_zone(FAIL);
		}
		ref->base.value.type        = create_type_ptr(ctx, type);
		ref->base.value.is_comptime = var->value.is_comptime;
		if (type->kind == MIR_TYPE_FN_GROUP || type->kind == MIR_TYPE_TYPE) {
			ref->base.value.addr_mode = MIR_VAM_RVALUE;
		} else {
			ref->base.value.addr_mode = isflag(var->iflags, MIR_VAR_MUTABLE) ? MIR_VAM_LVALUE : MIR_VAM_LVALUE_CONST;
		}
		break;
	}

	case SCOPE_ENTRY_ARG: {
		struct mir_arg *arg = found->as.arg;
		bassert(arg);

		struct mir_type *ref_type = arg->type;
		bassert(ref_type);
		if (arg->is_inside_recipe && ref_type->kind != MIR_TYPE_POLY) {
			ref_type = ctx->builtin_types->t_placeholer;
		}

		++arg->ref_count;

		ref->base.value.type        = ref_type;
		ref->base.value.is_comptime = isflag(arg->flags, FLAG_COMPTIME);
		ref->base.value.addr_mode   = MIR_VAM_RVALUE;
		break;
	}

	default:
		babort("invalid scope entry kind");
	}

	return_zone(PASS);
}

struct result analyze_instr_decl_direct_ref(struct context *ctx, struct mir_instr_decl_direct_ref *ref) {
	zone();
	bassert(ref->ref && "Missing declaration reference for direct ref.");
	bassert(ref->ref->state != MIR_IS_ERASED && "Taking reference to erased instruction!");
	switch (ref->ref->kind) {
	case MIR_INSTR_DECL_VAR:
		if (ref->ref->state != MIR_IS_COMPLETE) return_zone(POSTPONE);
		struct mir_var *var = ((struct mir_instr_decl_var *)ref->ref)->var;
		bassert(var);
		if (var->value.is_comptime && !isflag(var->iflags, MIR_VAR_ANALYZED)) {
			return_zone(POSTPONE);
		}
		++var->ref_count;
		struct mir_type *type = var->value.type;
		bassert(type);
		type                        = create_type_ptr(ctx, type);
		ref->base.value.type        = type;
		ref->base.value.is_comptime = var->value.is_comptime;
		ref->base.value.addr_mode   = isflag(var->iflags, MIR_VAR_MUTABLE) ? MIR_VAM_LVALUE : MIR_VAM_LVALUE_CONST;
		break;

	case MIR_INSTR_FN_PROTO:
		if (ref->ref->state != MIR_IS_COMPLETE) return_zone(POSTPONE);
		struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, &ref->ref->value);
		bmagic_assert(fn);
		bassert(fn->type && fn->type == ref->ref->value.type);
		++fn->ref_count;

		struct mir_instr_const *replacement = (struct mir_instr_const *)mutate_instr(&ref->base, MIR_INSTR_CONST);
		replacement->base.value.data        = (vm_stack_ptr_t)&ref->base.value._tmp;

		replacement->base.value.type = fn->type;
		MIR_CEV_WRITE_AS(struct mir_fn *, &replacement->base.value, fn);
		break;

	default:
		BL_UNIMPLEMENTED;
	}
	return_zone(PASS);
}

struct result analyze_instr_arg(struct context UNUSED(*ctx), struct mir_instr_arg *arg) {
	zone();
	struct mir_fn *fn = arg->base.owner_block->owner_fn;
	bmagic_assert(fn);

	struct mir_arg *arg_data = mir_get_fn_arg(fn->type, arg->i);
	assert(arg_data);
	const bool is_comptime = isflag(arg_data->flags, FLAG_COMPTIME);

#if BL_ASSERT_ENABLE
	if (is_comptime) bassert(arg_data->generation_call && "Compile time known arguments not provided for mixed function!");
#endif

	struct mir_type *type = arg_data->type;
	bassert(type);
	if (!is_comptime && type->kind == MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE,
		             arg->base.node,
		             "Argument has invalid type 'type', this is allowed only in compile-time "
		             "evaluated functions or in case the argument is compile-time known.");
		return_zone(FAIL);
	}
	arg->base.value.type        = type;
	arg->base.value.is_comptime = is_comptime;
	if (is_comptime) {
		arg->base.value.addr_mode = MIR_VAM_LVALUE_CONST;
	} else {
		arg->base.value.addr_mode = MIR_VAM_RVALUE;
	}
	arg_data->ref_count += 1;
	return_zone(PASS);
}

struct result analyze_instr_unreachable(struct context *ctx, struct mir_instr_unreachable *unr) {
	zone();
	struct mir_fn *abort_fn = lookup_builtin_fn(ctx, BUILTIN_ID_ABORT_FN);
	if (!abort_fn) return_zone(POSTPONE);
	++abort_fn->ref_count;
	unr->abort_fn = abort_fn;
	return_zone(PASS);
}

struct result analyze_instr_debugbreak(struct context *ctx, struct mir_instr_debugbreak *debug_break) {
	zone();
	struct mir_fn *break_fn = lookup_builtin_fn(ctx, BUILTIN_ID_OS_DEBUG_BREAK_FN);
	if (!break_fn) return_zone(POSTPONE);
	++break_fn->ref_count;
	debug_break->break_fn = break_fn;
	return_zone(PASS);
}

struct result analyze_instr_test_cases(struct context *ctx, struct mir_instr_test_case UNUSED(*tc)) {
	zone();
	struct id *missing = lookup_builtins_test_cases(ctx);
	if (missing) return_zone(WAIT(missing->hash));
	tc->base.value.type = ctx->builtin_types->t_TestCases_slice;
	if (ctx->assembly->testing.expected_test_count == 0) return_zone(PASS);
	testing_gen_meta(ctx);
	return_zone(PASS);
}

struct result analyze_instr_fn_proto(struct context *ctx, struct mir_instr_fn_proto *fn_proto) {
	zone();
	// resolve type
	if (!fn_proto->base.value.type) {
		struct mir_type *fn_type = NULL;
		struct result    result  = analyze_resolve_type(ctx, fn_proto->type, &fn_type);
		if (result.state != ANALYZE_PASSED) return_zone(result);

		// Analyze user defined type (this must be compared with inferred type).
		if (fn_proto->user_type) {
			struct mir_type *user_fn_type = NULL;
			result                        = analyze_resolve_type(ctx, fn_proto->user_type, &user_fn_type);
			if (result.state != ANALYZE_PASSED) return_zone(result);

			if (!mir_type_cmp(fn_type, user_fn_type)) {
				error_types(ctx, fn_type, user_fn_type, fn_proto->user_type->node, NULL);
			}
		}

		fn_proto->base.value.type = fn_type;
	}
	// resolve enable-if expression
	bool is_enabled = true;
	if (fn_proto->enable_if) {
		struct result result = analyze_resolve_bool_expr(ctx, fn_proto->enable_if, &is_enabled);
		if (result.state != ANALYZE_PASSED) return_zone(result);
	}

	struct mir_const_expr_value *value = &fn_proto->base.value;

	bassert(value->type && "function has no valid type");
	bassert(value->data);

	struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, value);
	bmagic_assert(fn);

	if (isflag(fn->flags, FLAG_TEST_FN)) {
		// We must wait for builtin types for test cases.
		struct id *missing = lookup_builtins_test_cases(ctx);
		if (missing) return_zone(WAIT(missing->hash));
	}

	fn->type          = value->type;
	fn->type->user_id = fn->id;
	fn->is_disabled   = !is_enabled;

	bassert(fn->type);

	if (fn->type->data.fn.ret_type->kind == MIR_TYPE_TYPE && fn->decl_node && !isflag(fn->flags, FLAG_COMPTIME)) {
		// Check function return type, we use check for 'decl_node' here to exclude implicit
		// type resolvers, probably better idea would be introduce something like 'is_implicit'
		// flag for the 'mir_fn' but for now it's enough.
		report_error(INVALID_TYPE, fn_proto->base.node, "Invalid function return type 'type', mark the function as #comptime.");
		return_zone(FAIL);
	}

	// Set builtin ID to type if there is one. We must store this information in function
	// type because we need it during call analyze pass, in this case function can be called via
	// pointer or directly, so we don't have access to struct mir_fn instance.
	fn->type->data.fn.builtin_id = fn->builtin_id;

	if (fn->ret_tmp) {
		bassert(fn->ret_tmp->kind == MIR_INSTR_DECL_VAR);
		((struct mir_instr_decl_var *)fn->ret_tmp)->var->value.type = value->type->data.fn.ret_type;
	}

	// Contains the prefix (based on the scope) if any.
	str_buf_t name_prefix = get_tmp_str();

	if (fn->decl_node) {
		struct scope *owner_scope = fn->decl_node->owner_scope;
		bassert(owner_scope);
		scope_get_full_name(&name_prefix, owner_scope);
	}

	// Setup function linkage name, this will be later used by LLVM backend.
	if (fn->id && !fn->linkage_name.len) { // Has ID and has no linkage name specified.
		// Setup function full name.
		if (name_prefix.len) {
			fn->full_name = scprint(ctx->string_cache, "{str}.{str}", name_prefix, fn->id->str);
		} else {
			fn->full_name = fn->id->str;
		}
		bassert(fn->full_name.len);

		// Setup function linkage name.
		if (isflag(fn->flags, FLAG_EXTERN) || isflag(fn->flags, FLAG_ENTRY) || isflag(fn->flags, FLAG_EXPORT) || isflag(fn->flags, FLAG_INTRINSIC)) {
			fn->linkage_name = fn->id->str;
		} else {
			// Here we generate unique linkage name
			fn->linkage_name = unique_name(ctx, fn->full_name);
		}
	} else if (!fn->linkage_name.len) {
		// Anonymous function use implicit unique name in format [prefix].<IMPL_NAME>.
		str_buf_t full_name = get_tmp_str();

		if (name_prefix.len) {
			str_buf_append(&full_name, name_prefix);
		}
		// . is already in IMPL_FN_NAME!!!
		str_buf_append(&full_name, IMPL_FN_NAME);

		fn->linkage_name = unique_name(ctx, full_name);
		fn->full_name    = fn->linkage_name;
		put_tmp_str(full_name);
	}

	put_tmp_str(name_prefix);
	bassert(fn->linkage_name.len);
	if (!fn->full_name.len) fn->full_name = fn->linkage_name;

	// Check build entry function.
	if (isflag(fn->flags, FLAG_BUILD_ENTRY)) {
		if (sarrlenu(fn->type->data.fn.args) > 0) {
			report_error(INVALID_ARG_COUNT, fn_proto->base.node, "Build entry function cannot take arguments.");
			return_zone(FAIL);
		}

		if (fn->type->data.fn.ret_type->kind != MIR_TYPE_VOID) {
			report_error(INVALID_TYPE, fn_proto->base.node, "Build entry function cannot return value.");
			return_zone(FAIL);
		}

		if (ctx->assembly->target->kind == ASSEMBLY_BUILD_PIPELINE) {
			ctx->assembly->vm_run.build_entry = fn;
		} else {
			report_error(DUPLICATE_ENTRY, fn_proto->base.node, "More than one build entry per assembly is not allowed.");
			return_zone(FAIL);
		}
	}

	bassert(fn->linkage_name.len && "Function without linkage name!");

	if (isflag(fn->flags, FLAG_NO_CACHE) && !isflag(fn->flags, FLAG_COMPTIME)) {
		report_warning(fn_proto->base.node, "Directive '#nocache' ignored for regular runtime function.");
	}

	if (isflag(fn->flags, FLAG_EXTERN)) {
		bassert(!fn->dyncall_ext);
		fn->dyncall_ext = arena_alloc(&ctx->mir_arenas->fn_dyncall);

		// lookup external function exec handle
		fn->dyncall_ext->extern_entry = assembly_find_extern(ctx->assembly, fn->linkage_name);
		fn->is_fully_analyzed         = true;
	} else if (isflag(fn->flags, FLAG_INTRINSIC)) {
		// For intrinsics we use shorter names defined in user code, so we need username ->
		// internal name mapping in this case.
		const str_t intrinsic_name = get_intrinsic(fn->linkage_name);
		if (!intrinsic_name.len) {
			report_error(UNKNOWN_SYMBOL, fn_proto->base.node, "Unknown compiler intrinsic '" STR_FMT "'.", STR_ARG(fn->linkage_name));
			return_zone(FAIL);
		}

		bassert(!fn->dyncall_ext);
		fn->dyncall_ext               = arena_alloc(&ctx->mir_arenas->fn_dyncall);
		fn->dyncall_ext->extern_entry = assembly_find_extern(ctx->assembly, intrinsic_name);
		fn->is_fully_analyzed         = true;
	} else if (fn->recipe_ext) {
		// Nothing to do, function is just a recipe.
		bassert(fn->recipe_ext && "Missing generation recipe.");
	} else {
		// Add entry block of the function into analyze queue.
		struct mir_instr *entry_block = (struct mir_instr *)fn->entry_block;
		if (!entry_block) {
			// INCOMPLETE: not the best place to do this check, move into struct ast
			// generation later
			report_error(EXPECTED_BODY, fn_proto->base.node, "Missing function body.");
			return_zone(FAIL);
		}

		analyze_schedule(ctx, entry_block);
	}

	bool schedule_llvm_generation = false;
	if (isflag(fn->flags, FLAG_EXPORT)) {
		schedule_llvm_generation = true;
		++fn->ref_count;
		if (fn->recipe_ext) {
			// Use the flavor for better error messages?
			report_error(UNEXPECTED_DIRECTIVE, fn_proto->base.node, "Recipe function cannot be exported.");
			return_zone(FAIL);
		}
	}

	if (isflag(fn->flags, FLAG_ENTRY)) {
		schedule_llvm_generation = true;
		fn->ref_count            = MIR_NO_REF_COUNTING;
	}

	// Store test case for later use if it's going to be tested.
	if (isflag(fn->flags, FLAG_TEST_FN)) {
		schedule_llvm_generation = true;
		bassert(fn->id && "Test case without name!");

		if (sarrlenu(fn->type->data.fn.args) > 0) {
			report_error(INVALID_ARG_COUNT, fn_proto->base.node, "Test case function cannot have arguments.");
			return_zone(FAIL);
		}

		if (fn->type->data.fn.ret_type->kind != MIR_TYPE_VOID) {
			report_error(UNEXPECTED_RETURN, fn_proto->base.node, "Test case function cannot return value.");
			return_zone(FAIL);
		}

		testing_add_test_case(ctx, fn);
		++fn->ref_count;
	}

	if (fn->id && fn->scope_entry) {
		if (fn->scope_entry->kind == SCOPE_ENTRY_UNNAMED) {
			report_error(INVALID_NAME, fn->decl_node, "Functions cannot be explicitly unnamed.");
			return_zone(FAIL);
		}
		commit_fn(ctx, fn);
	} else if (fn->id) {
		// This is special case for functions generated from polymorph replacement. In general
		// we can replace polymorph based only on call side information (all argument types are
		// provided) and call instruction will wait until replacement function is analyzed.
		// However polymorph replacement does not exist in any scope and cannot be called
		// directly by user code.
		analyze_notify_provided(ctx, fn->id->hash);
	}

	if (schedule_llvm_generation) {
		spl_lock(&ctx->mir->exported_instrs_lock);
		arrput(ctx->mir->exported_instrs, &fn_proto->base);
		spl_unlock(&ctx->mir->exported_instrs_lock);
	}

	return_zone(PASS);
}

s32 _group_compare(const void *_first, const void *_second) {
	struct mir_fn *first  = *(struct mir_fn **)_first;
	struct mir_fn *second = *(struct mir_fn **)_second;
	bmagic_assert(first);
	bmagic_assert(second);
	bassert(first->type && second->type);
	return (s32)(first->type->data.fn.argument_hash - second->type->data.fn.argument_hash);
}

struct result analyze_instr_fn_group(struct context *ctx, struct mir_instr_fn_group *group) {
	zone();
	mir_instrs_t *variants = group->variants;
	bassert(variants);
	const usize vc = sarrlenu(variants);
	bassert(vc);
	for (usize i = 0; i < vc; ++i) {
		struct mir_instr *variant_ref = sarrpeek(variants, i);
		bassert(variant_ref->state != MIR_IS_ERASED);
		if (variant_ref->state != MIR_IS_COMPLETE) {
			return_zone(POSTPONE);
		}
	}
	struct result result           = PASS;
	mir_types_t  *variant_types    = arena_alloc(ctx->small_array_arena);
	mir_fns_t    *variant_fns      = arena_alloc(ctx->small_array_arena);
	mir_fns_t     validation_queue = SARR_ZERO;
	sarrsetlen(variant_types, vc);
	sarrsetlen(variant_fns, vc);
	sarrsetlen(&validation_queue, vc);
	for (usize i = 0; i < vc; ++i) {
		struct mir_instr **variant_ref = &sarrpeek(variants, i);
		if (analyze_slot(ctx, analyze_slot_conf_basic, variant_ref, NULL) != ANALYZE_PASSED) {
			result = FAIL;
			goto FINALLY;
		}
		struct mir_instr *variant = *variant_ref;
		if (variant->value.type->kind != MIR_TYPE_FN) {
			report_error(EXPECTED_FUNC, variant->node, "Expected a function name.");
			result = FAIL;
			goto FINALLY;
		}

		bassert(mir_is_comptime(variant));
		struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, &variant->value);
		bmagic_assert(fn);
		bassert(fn->type && "Missing function type!");
		sarrpeek(variant_fns, i)       = fn;
		sarrpeek(variant_types, i)     = fn->type;
		sarrpeek(&validation_queue, i) = fn;
		if (variant->kind == MIR_INSTR_FN_PROTO) {
			++fn->ref_count;
		}
	}
	// Validate group.
	qsort(sarrdata(&validation_queue), sarrlenu(&validation_queue), sizeof(struct mir_fn *), &_group_compare);
	struct mir_fn *prev_fn = NULL;
	for (usize i = sarrlenu(&validation_queue); i-- > 0;) {
		struct mir_fn *it = sarrpeek(&validation_queue, i);
		const hash_t   h1 = it->type->data.fn.argument_hash;
		const hash_t   h2 = prev_fn ? prev_fn->type->data.fn.argument_hash : 0;
		if (h1 == h2) {
			report_error(AMBIGUOUS, it->decl_node, "Function overload is ambiguous in group.");
			report_note(group->base.node, "Group defined here:");
		}
		prev_fn = it;
	}
	group->base.value.type = create_type_fn_group(ctx, NULL, variant_types);
	MIR_CEV_WRITE_AS(struct mir_fn_group *, &group->base.value, create_fn_group(ctx, group->base.node, variant_fns));
FINALLY:
	sarrfree(&validation_queue);
	return_zone(result);
}

static enum stage_state analyze_stage_check_catch(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	struct mir_type *input_type = (*input)->value.type;
	bassert(input_type);
	bassert(parent_instr && parent_instr->kind == MIR_INSTR_COND_BR);
	if (mir_type_cmp(input_type, ctx->builtin_types->t__Error_ptr)) return ANALYZE_STAGE_CONTINUE;

	error_types(ctx, input_type, ctx->builtin_types->t__Error_ptr, parent_instr->node, "Invalid error value of type '%s' captured by catch statement; "
	                                                                                   "type of the last returned value from the function must be '%s' aka 'Error'.");
	return ANALYZE_STAGE_FAILED;
}

struct result analyze_instr_cond_br(struct context *ctx, struct mir_instr_cond_br *br) {
	zone();
	bassert(br->cond && br->then_block && br->else_block);

	// 2025-02-19: Because the catch error feature does not have any representation in MIR and is purely syntax-sugar we should
	//             use this custom analyze configuration to provide better errors for user. We expect the break expression to
	//             be of Error type; thus we cannot allow implicit casting of anything to bool here (as it would be with default
	//             analyzer.
	//             Reported issues also need to point to the catch itself, not to value source.
	const analyze_stage_fn_t analyze_slot_conf_catch[] = {
	    analyze_stage_unroll,
	    analyze_stage_load,
	    analyze_stage_check_catch,   // Custom check for valid *Error type.
	    analyze_stage_implicit_cast, // Cast to bool (should never fail).
	    NULL,
	};

	if (br->is_catch) {
		// 2025-02-19: Error compiler marked type is neeeded to check the incomming expression in case break is used in
		//             context of catch statement.
		struct id *missing_error = lookup_builtins_error(ctx);
		if (missing_error) return_zone(WAIT(missing_error->hash));
	}

	if (analyze_slot_with_parent(ctx, br->is_catch ? analyze_slot_conf_catch : analyze_slot_conf_default, &br->base, &br->cond, ctx->builtin_types->t_bool) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	const bool is_condition_comptime = mir_is_comptime(br->cond);
	if (is_condition_comptime) {
		// Comptime conditional break can be simplified into direct break instruction in case
		// the expression is known in compile time. Dropped branch is kept for analyze but
		// reference count is reduced. This can eventually lead to marking the branch as
		// unreachable and produce compiler warning.
		const bool cond = MIR_CEV_READ_AS(bool, &br->cond->value);

		struct mir_instr_block *continue_block = cond ? br->then_block : br->else_block;
		struct mir_instr_block *discard_block  = !cond ? br->then_block : br->else_block;

		unref_instr(&discard_block->base);
		unref_instr(br->cond);

		// @Note 2026-01-17: Erase condition itself.
		if (br->cond->ref_count == 0) erase_instr_tree(br->cond, false, false);

		struct mir_instr_br *tmp = mutate_instr(&br->base, MIR_INSTR_BR);
		tmp->then_block          = continue_block;
	}

	return_zone(PASS);
}

struct result analyze_instr_br(struct context UNUSED(*ctx), struct mir_instr_br *br) {
	zone();
	bassert(br->then_block);
	return_zone(PASS);
}

struct result analyze_instr_switch(struct context *ctx, struct mir_instr_switch *sw) {
	zone();
	if (analyze_slot(ctx, analyze_slot_conf_basic, &sw->value, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	struct mir_type *expected_case_type = sw->value->value.type;
	bassert(expected_case_type);

	if (expected_case_type->kind != MIR_TYPE_INT && expected_case_type->kind != MIR_TYPE_ENUM) {
		report_error(INVALID_TYPE, sw->value->node, "Invalid type of switch expression. Only integer types and enums can be used.");
		return_zone(FAIL);
	}

	if (!sarrlen(sw->cases)) {
		report_warning(sw->base.node, "Empty switch statement.");
		return_zone(PASS);
	}

	struct presented_entry {
		s64                     hash;
		struct mir_switch_case *value;
	};

	hash_table(struct presented_entry) presented = NULL;

	for (usize i = sarrlenu(sw->cases); i-- > 0;) {
		struct mir_switch_case *c = &sarrpeek(sw->cases, i);
		if (analyze_slot(ctx, analyze_slot_conf_default, &c->on_value, expected_case_type) != ANALYZE_PASSED) {
			tbl_free(presented);
			return_zone(FAIL);
		}

		if (!mir_is_comptime(c->on_value)) {
			report_error(EXPECTED_COMPTIME, c->on_value->node, "Switch case value must be compile-time known.");
			tbl_free(presented);
			return_zone(FAIL);
		}

		{ // validate value
			const s64 v               = MIR_CEV_READ_AS(s64, &c->on_value->value);
			const s32 collision_index = tbl_lookup_index(presented, v);
			if (collision_index != -1) {
				struct mir_switch_case *ce = presented[collision_index].value;
				report_error(DUPLICIT_SWITCH_CASE, c->on_value->node, "Switch already contains case for this value!");
				report_note(ce->on_value->node, "Same value found here.");
				tbl_free(presented);
				return_zone(FAIL);
			}
			struct presented_entry entry = (struct presented_entry){.hash = v, .value = c};
			tbl_insert(presented, entry);
		}
	}
	tbl_free(presented);

	mir_variants_t *variants            = expected_case_type->data.enm.variants;
	s64             expected_case_count = expected_case_type->kind == MIR_TYPE_ENUM ? sarrlen(variants) : -1;

	if ((expected_case_count > sarrlen(sw->cases)) && !sw->has_user_defined_default) {
		bassert(expected_case_type->kind == MIR_TYPE_ENUM);
		for (usize i = 0; i < sarrlenu(variants); ++i) {
			struct mir_variant *variant = sarrpeek(variants, i);
			bool                hit     = false;
			for (usize i2 = 0; i2 < sarrlenu(sw->cases); ++i2) {
				struct mir_switch_case *c             = &sarrpeek(sw->cases, i2);
				const s64               on_value      = MIR_CEV_READ_AS(s64, &c->on_value->value);
				const s64               variant_value = (s64)variant->value;
				if (on_value == variant_value) {
					hit = true;
					break;
				}
			}
			if (!hit) {
				report_warning(sw->base.node, "Missing switch case for enumerator variant '" STR_FMT "'.", STR_ARG(variant->id->str));
			}
		}
	}
	return_zone(PASS);
}

struct result analyze_instr_load(struct context *ctx, struct mir_instr_load *load) {
	zone();
	bassert(load->src);

	if (analyze_slot(ctx, analyze_slot_conf_minimal, &load->src, NULL) != ANALYZE_PASSED) return_zone(FAIL);

	struct mir_instr *src      = load->src;
	struct mir_type  *err_type = src->value.type;

	const bool is_additional_load_needed = is_load_needed(src);

	if (mir_is_pointer_type(src->value.type)) {
		struct mir_type *type = mir_deref_type(src->value.type);
		bassert(type);

		enum mir_value_address_mode addr_mode = src->value.addr_mode;
		if (load->is_deref) {
			// Check if we're dereferencing pointer.
			if (is_additional_load_needed) {
				if (!mir_is_pointer_type(type)) {
					err_type = type;
					goto INVALID_SRC;
				}

				if (mir_deref_type(type)->kind == MIR_TYPE_FN) {
					report_error(INVALID_TYPE, src->node, "Function pointers cannot be dereferenced. Function pointers are supposed to be called directly.");
					return_zone(FAIL);
				}
			}

			if (!mir_is_comptime(src)) {
				addr_mode = MIR_VAM_LVALUE;
			}
		}

		load->base.value.type        = type;
		load->base.value.is_comptime = mir_is_comptime(src);
		load->base.value.addr_mode   = addr_mode;
	} else if (src->value.type->kind == MIR_TYPE_TYPE) {
		bassert(mir_is_comptime(load->src));

		struct mir_type *type = MIR_CEV_READ_AS(struct mir_type *, &src->value);
		bmagic_assert(type);
		if (!mir_is_pointer_type(type) && type->kind != MIR_TYPE_POLY) {
			err_type = type;
			goto INVALID_SRC;
		}
		load->base.value.type        = src->value.type;
		load->base.value.is_comptime = true;
		load->base.value.addr_mode   = src->value.addr_mode;
	} else {
		goto INVALID_SRC;
	}

	return_zone(PASS);

INVALID_SRC: {
	bassert(err_type);
	str_buf_t type_name = mir_type2str(err_type, /* prefer_name */ true);
	report_error(INVALID_TYPE, src->node, "Expected value of pointer type, got '" STR_FMT "'.", STR_ARG(type_name));
	put_tmp_str(type_name);
	return_zone(FAIL);
}
}

struct result analyze_instr_type_fn(struct context *ctx, struct mir_instr_type_fn *type_fn) {
	zone();
	bassert(type_fn->ret_type ? (type_fn->ret_type->state == MIR_IS_COMPLETE) : true);

	bool       is_vargs         = false;
	bool       has_default_args = false;
	const bool is_polymorph     = type_fn->is_polymorph;

	if (is_polymorph && !type_fn->is_inside_declaration) {
		report_error(INVALID_TYPE, type_fn->base.node, "Polymorph function type used outside of function declaration.");
		return_zone(FAIL);
	}

	mir_args_t *args = NULL;
	if (type_fn->args) {
		const usize argc = sarrlenu(type_fn->args);

		for (usize i = 0; i < argc; ++i) {
			bassert(sarrpeek(type_fn->args, i)->kind == MIR_INSTR_DECL_ARG);
			struct mir_instr_decl_arg *decl_arg = (struct mir_instr_decl_arg *)sarrpeek(type_fn->args, i);
			struct mir_arg            *arg      = decl_arg->arg;
			if (arg->default_value && arg->default_value->state != MIR_IS_COMPLETE) {
				return_zone(POSTPONE);
			}
		}

		args = arena_alloc(ctx->small_array_arena);
		for (usize i = 0; i < argc; ++i) {
			bassert(sarrpeek(type_fn->args, i)->kind == MIR_INSTR_DECL_ARG);
			struct mir_instr_decl_arg **arg_ref = (struct mir_instr_decl_arg **)&sarrpeek(type_fn->args, i);
			bassert(mir_is_comptime(&(*arg_ref)->base));

			if (analyze_slot(ctx, analyze_slot_conf_basic, (struct mir_instr **)arg_ref, NULL) != ANALYZE_PASSED) {
				return_zone(FAIL);
			}

			struct mir_arg *arg = (*arg_ref)->arg;
			bassert(arg);
			bassert(arg->type && "Unknown argument type!");

			// Validate arg type
			switch (arg->type->kind) {
			case MIR_TYPE_INVALID:
			case MIR_TYPE_VOID:
			case MIR_TYPE_FN:
			case MIR_TYPE_FN_GROUP:
			case MIR_TYPE_NAMED_SCOPE: {
				str_buf_t type_name = mir_type2str(arg->type, /* prefer_name */ true);
				report_error(INVALID_TYPE, arg->decl_node, "Invalid function argument type '" STR_FMT "'.", STR_ARG(type_name));
				put_tmp_str(type_name);
				return_zone(FAIL);
			}
			default:
				break;
			}

			is_vargs         = arg->type->kind == MIR_TYPE_VARGS ? true : is_vargs;
			has_default_args = arg->default_value ? true : has_default_args;
			if (is_vargs && i != sarrlenu(type_fn->args) - 1) {
				report_error(INVALID_TYPE, arg->decl_node, "VArgs function argument must be the last in the argument list.");
				return_zone(FAIL);
			}
			if (is_vargs && has_default_args) {
				struct mir_instr *arg_prev = sarrpeek(type_fn->args, i - 1);
				report_error(INVALID_TYPE,
				             arg_prev->node,
				             "Argument with default value cannot be used with VArgs presented in "
				             "the function argument list.");
				return_zone(FAIL);
			}
			if (!arg->default_value && has_default_args) {
				struct mir_instr *arg_prev = sarrpeek(type_fn->args, i - 1);
				report_error(INVALID_TYPE,
				             arg_prev->node,
				             "All arguments with default value must be listed last in the function "
				             "argument list. Before arguments without default value.");
				return_zone(FAIL);
			}
			sarrput(args, arg);
		}
	}

	struct mir_type *ret_type = NULL;
	if (type_fn->ret_type) {
		if (analyze_slot(ctx, analyze_slot_conf_basic, &type_fn->ret_type, NULL) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		if (!mir_is_comptime(type_fn->ret_type)) {
			report_error(EXPECTED_COMPTIME, type_fn->ret_type->node, "Return type is expected to be compile-time known.");
			return_zone(FAIL);
		}

		if (type_fn->ret_type->value.type->kind == MIR_TYPE_PLACEHOLDER) {
			ret_type = type_fn->ret_type->value.type;
		} else if (type_fn->ret_type->value.type->kind != MIR_TYPE_TYPE) {
			report_error(INVALID_TYPE, type_fn->ret_type->node, "Expected type name.");
			return_zone(FAIL);
		} else {
			ret_type = MIR_CEV_READ_AS(struct mir_type *, &type_fn->ret_type->value);
		}

		bmagic_assert(ret_type);

		// Disable polymorph master as return type.
		if (ret_type->kind == MIR_TYPE_POLY && ret_type->data.poly.is_master) {
			report_error(INVALID_TYPE, type_fn->ret_type->node, "Polymorph master type cannot be used as return type.");
			return_zone(FAIL);
		}
	}

	struct mir_type *result_type = create_type_fn(ctx,
	                                              &(create_type_fn_args_t){
	                                                  .ret_type         = ret_type,
	                                                  .args             = args,
	                                                  .is_vargs         = is_vargs,
	                                                  .has_default_args = has_default_args,
	                                                  .is_polymorph     = is_polymorph,
	                                              });

	MIR_CEV_WRITE_AS(struct mir_type *, &type_fn->base.value, result_type);
	return_zone(PASS);
}

struct result analyze_instr_type_fn_group(struct context *ctx, struct mir_instr_type_fn_group *group) {
	zone();
	mir_instrs_t *variants = group->variants;
	bassert(variants);
	const usize varc = sarrlenu(variants);
	if (varc == 0) {
		report_error(INVALID_TYPE, group->base.node, "Function group type must contain one function type at least.");
		return_zone(FAIL);
	}
	mir_types_t *variant_types = arena_alloc(ctx->small_array_arena);
	sarrsetlen(variant_types, varc);
	for (usize i = 0; i < varc; ++i) {
		struct mir_instr **variant_ref = &sarrpeek(variants, i);
		if (analyze_slot(ctx, analyze_slot_conf_basic, variant_ref, NULL) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}
		struct mir_instr *variant = *variant_ref;
		bassert(variant->value.type);
		if (variant->value.type->kind != MIR_TYPE_TYPE) {
			report_error(INVALID_TYPE, variant->node, "Function group type variant is supposed to be function type.");
			return_zone(FAIL);
		}
		struct mir_type *variant_type = MIR_CEV_READ_AS(struct mir_type *, &variant->value);
		bmagic_assert(variant_type);
		if (variant_type->kind != MIR_TYPE_FN) {
			report_error(INVALID_TYPE, variant->node, "Function group type variant is supposed to be function type.");
			return_zone(FAIL);
		}
		sarrpeek(variant_types, i) = variant_type;
	}
	MIR_CEV_WRITE_AS(struct mir_type *, &group->base.value, create_type_fn_group(ctx, NULL, variant_types));
	return_zone(PASS);
}

struct result analyze_instr_decl_member(struct context *ctx, struct mir_instr_decl_member *decl) {
	zone();
	struct mir_member *member    = decl->member;
	u64                tag_value = 0;

	// Analyze struct member tag.
	if (decl->tag) {
		if (analyze_slot(ctx, analyze_slot_conf_default, &decl->tag, ctx->builtin_types->t_u64) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		if (!mir_is_comptime(decl->tag)) {
			report_error(EXPECTED_COMPTIME, decl->tag->node, "Struct member tag must be compile-time constant.");
			return_zone(FAIL);
		}

		// Tags are used the same way as flags.
		tag_value = vm_read_int(decl->tag->value.type, decl->tag->value.data);
	}
	member->tag = tag_value;

	bassert(decl->type);
	if (analyze_slot(ctx, analyze_slot_conf_basic, &decl->type, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}
	if (decl->type->value.type->kind != MIR_TYPE_TYPE && !mir_is_placeholder(decl->type)) {
		str_buf_t type_name = mir_type2str(decl->type->value.type, /* prefer_name */ true);
		report_error(INVALID_TYPE, decl->type->node, "Invalid type of the structure member, expected is 'type', got '" STR_FMT "'", STR_ARG(type_name));
		put_tmp_str(type_name);
		return_zone(FAIL);
	}

	// NOTE: Members will be provided by instr type struct because we need to
	// know right ordering of members inside structure layout. (index and LLVM
	// element offset need to be calculated)
	return_zone(PASS);
}

struct result analyze_instr_decl_variant(struct context *ctx, struct mir_instr_decl_variant *variant_instr) {
	zone();
	struct mir_variant *variant = variant_instr->variant;
	bassert(variant && "Missing variant.");
	const bool       is_flags  = variant_instr->is_flags;
	struct mir_type *base_type = NULL;
	if (variant_instr->base_type && variant_instr->base_type->kind == MIR_INSTR_CONST) {
		// In case the type resolver was already called (call in supposed to be converted into
		// the compile time constant containing resolved type).
		base_type = MIR_CEV_READ_AS(struct mir_type *, &variant_instr->base_type->value);
	} else if (variant_instr->base_type) {
		struct result result = analyze_resolve_type(ctx, variant_instr->base_type, &base_type);
		if (result.state != ANALYZE_PASSED) return_zone(result);
	} else {
		base_type = is_flags ? ctx->builtin_types->t_u32 : ctx->builtin_types->t_s32;
	}
	bmagic_assert(base_type);

	if (variant_instr->value) {
		// User defined initialization value.
		if (analyze_slot(ctx, analyze_slot_conf_default, &variant_instr->value, base_type) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}
		if (!mir_is_comptime(variant_instr->value)) {
			report_error(INVALID_EXPR, variant_instr->value->node, "Enum variant value must be compile time known.");
			return_zone(FAIL);
		}
		// Setup value.
		variant_instr->variant->value = MIR_CEV_READ_AS(u64, &variant_instr->value->value);
	} else if (variant_instr->prev_variant) {
		u64       value      = 0;
		const u64 prev_value = variant_instr->prev_variant->value;
		const s32 bitcount   = base_type->data.integer.bitcount;
		const u64 max_value  = bitcount == 64 ? ULLONG_MAX : (1ull << bitcount) - 1;
		if (is_flags && prev_value == 0) {
			value = 1;
		} else if (is_flags) {
			value = (prev_value << 1) & ~prev_value;
		} else {
			value = prev_value + 1;
		}
		const bool u64overflow = value == 0;
		if (is_flags && (value > max_value || u64overflow)) {
			// @Incomplete: Detect overflow also for regular enums?
			str_buf_t base_type_name = mir_type2str(base_type, /* prefer_name */ true);
			report_error(NUM_LIT_OVERFLOW,
			             variant_instr->base.node,
			             "Enum variant value overflow on variant '" STR_FMT "', maximum value for type "
			             "'" STR_FMT "' is %llu.",
			             STR_ARG(variant->id->str),
			             STR_ARG(base_type_name),
			             max_value);
			put_tmp_str(base_type_name);
			return_zone(FAIL);
		}
		variant_instr->variant->value = value;
	} else {
		variant_instr->variant->value = is_flags ? 1 : 0;
	}
	if (variant->entry->kind == SCOPE_ENTRY_UNNAMED) {
		report_error(INVALID_NAME, variant_instr->base.node, "Enum variant cannot be explicitly unnamed.");
		return_zone(FAIL);
	}
	// Set variant type.
	//
	// The variant type is for now set to the base type of the enum, due to this we can use numeric
	// operators and set values of variants to results of expressions. However this is not so
	// practical to have variants of the base type later, so we replace the variant's type with type
	// of enum later when enum type is complete.
	//
	// Anyway, this works pretty well, but on the other hand, we have kinda inconsistent behavior
	// of numeric operators applied on enumerator variants; we can i.e. do A | B in enumerator body
	// but not in rest of the code (that's why we have helpers like make_flags). This should be
	// probably unified somehow later (use make_flags everywhere or/and allow numeric operations
	// also for enum types).
	variant_instr->variant->value_type = base_type;

	commit_variant(ctx, variant);
	return_zone(PASS);
}

struct result analyze_instr_decl_arg(struct context *ctx, struct mir_instr_decl_arg *decl) {
	zone();
	struct mir_arg *arg = decl->arg;
	bassert(arg);
	if (decl->type) {
		// Variable type is explicitly defined.
		if (decl->type->kind == MIR_INSTR_CALL) {
			struct result result = analyze_resolve_type(ctx, decl->type, &arg->type);
			if (result.state != ANALYZE_PASSED) return_zone(result);
		} else {
			if (analyze_slot(ctx, analyze_slot_conf_basic, &decl->type, NULL) != ANALYZE_PASSED) {
				return_zone(FAIL);
			}
			arg->type = MIR_CEV_READ_AS(struct mir_type *, &decl->type->value);
			bmagic_assert(arg->type);
		}
		// @NOTE: Argument default value is generated as an implicit global constant
		// variable with proper expected type defined, so there is no need to do any type
		// validation with user type, variable analyze pass will do it for us.
	} else {
		// There is no explicitly defined argument type, but we have default argument value
		// to infer type from.
		bassert(arg->default_value);
		if (arg->default_value->state != MIR_IS_COMPLETE) {
			return_zone(POSTPONE);
		}
		if (arg->default_value->kind == MIR_INSTR_DECL_VAR) {
			struct mir_var *var = ((struct mir_instr_decl_var *)arg->default_value)->var;
			bassert(var);
			if (!isflag(var->iflags, MIR_VAR_ANALYZED)) return_zone(POSTPONE);
			arg->type = var->value.type;
		} else {
			arg->type = arg->default_value->value.type;
		}
	}
	bassert(arg->type && "Invalid argument type!");
	if (arg->type->kind == MIR_TYPE_TYPE && !isflag(arg->flags, FLAG_COMPTIME)) {
		report_error(INVALID_TYPE,
		             decl->base.node,
		             "Types can be passed only as comptime arguments into the functions. Use the '#comptime' directive for the argument '" STR_FMT "'.",
		             STR_ARG(arg->id->str));
		return_zone(FAIL);
	} else if (arg->type->kind == MIR_TYPE_VARGS && isflag(arg->flags, FLAG_COMPTIME)) {
		report_error(INVALID_TYPE, decl->base.node, "Compile-time VArgs are not supported for now.");
		return_zone(FAIL);
	}
	if (!arg->is_inside_declaration && isflag(arg->flags, FLAG_COMPTIME)) {
		report_error(INVALID_TYPE, decl->base.node, "Compile-time argument outside of function declaration.");
		return_zone(FAIL);
	}

	if (is_argument_unnamed_or_ignored(arg)) {
		bassert(arg->entry == NULL);
	} else {
		bassert(arg->entry && "Missing scope entry for function argument.");
		arg->entry->kind   = SCOPE_ENTRY_ARG;
		arg->entry->as.arg = arg;
	}

	if (isflag(arg->flags, FLAG_COMPTIME) && arg->generation_call) {
		// Functions with compile-time arguments are uniquely generated for each call, and call slot
		// must be analyzed here after the compile-time known argument is analyzed. Imagine
		// situations when type of this argument is based on compile-time value of previous one. The
		// compile-time value is not known until the function is called; but call cannot be
		// completely analyzed until the argument type is known.
		return_zone(analyze_call_slot(ctx, arg->generation_call, arg));
	}

	return_zone(PASS);
}

struct result analyze_instr_type_struct(struct context *ctx, struct mir_instr_type_struct *type_struct) {
	zone();
	mir_members_t   *members   = NULL;
	struct mir_type *base_type = NULL;
	const bool       is_union  = type_struct->is_union;

	if (type_struct->members) {
		struct mir_instr            **member_instr;
		struct mir_instr_decl_member *decl_member;
		struct mir_type              *member_type;
		members = arena_alloc(ctx->small_array_arena);
		for (usize i = 0; i < sarrlenu(type_struct->members); ++i) {
			member_instr = &sarrpeek(type_struct->members, i);
			if (analyze_slot(ctx, analyze_slot_conf_basic, member_instr, NULL) != ANALYZE_PASSED) {
				return_zone(FAIL);
			}
			decl_member = (struct mir_instr_decl_member *)*member_instr;
			bassert(decl_member->base.kind == MIR_INSTR_DECL_MEMBER);
			bassert(mir_is_comptime(&decl_member->base));

			if (!mir_is_comptime(decl_member->type)) {
				report_error(EXPECTED_COMPTIME, decl_member->type->node, "Structure member type must be compile-time known.");
				return_zone(FAIL);
			}

			// solve member type
			if (mir_is_placeholder(decl_member->type)) {
				member_type = decl_member->type->value.type;
			} else {
				bassert(decl_member->type->value.type->kind == MIR_TYPE_TYPE);
				member_type = MIR_CEV_READ_AS(struct mir_type *, &decl_member->type->value);
				bmagic_assert(member_type);
			}

			if (member_type->kind == MIR_TYPE_FN) {
				report_error(INVALID_TYPE,
				             (*member_instr)->node,
				             "Invalid type of the structure member, functions can "
				             "be referenced only by pointers.");
				return_zone(FAIL);
			}
			if (member_type->kind == MIR_TYPE_TYPE) {
				report_error(INVALID_TYPE, decl_member->type->node, "Generic 'type' cannot be used as struct member type.");
				return_zone(FAIL);
			}

			// setup and provide member
			struct mir_member *member = decl_member->member;
			bassert(member);
			member->type            = member_type;
			member->index           = (s64)i;
			member->is_parent_union = is_union;

			if (member->is_base) {
				bassert(!base_type && "Structure cannot have more than one base type!");
				base_type = member_type;
			}

			sarrput(members, member);
			commit_member(ctx, member);
		}
	}

	struct mir_type *result_type = NULL;

	if (type_struct->fwd_decl) {
		// Type has fwd declaration. In this case we set all desired information
		// about struct type into previously created forward declaration.
		result_type = complete_type_struct(ctx,
		                                   &(complete_type_struct_args_t){
		                                       .fwd_decl       = type_struct->fwd_decl,
		                                       .scope          = type_struct->scope,
		                                       .scope_layer    = type_struct->scope_layer,
		                                       .members        = members,
		                                       .base_type      = base_type,
		                                       .is_packed      = type_struct->is_packed,
		                                       .is_union       = type_struct->is_union,
		                                       .is_multi_value = type_struct->is_multi_value,
		                                   });

		analyze_notify_provided(ctx, result_type->user_id->hash);
	} else {
		result_type = create_type_struct(ctx,
		                                 .kind           = MIR_TYPE_STRUCT,
		                                 .scope          = type_struct->scope,
		                                 .scope_layer    = type_struct->scope_layer,
		                                 .members        = members,
		                                 .base_type      = base_type,
		                                 .is_union       = is_union,
		                                 .is_packed      = type_struct->is_packed,
		                                 .is_multi_value = type_struct->is_multi_value);
	}

	bassert(result_type);
	MIR_CEV_WRITE_AS(struct mir_type *, &type_struct->base.value, result_type);
	return_zone(PASS);
}

struct result analyze_instr_type_slice(struct context *ctx, struct mir_instr_type_slice *type_slice) {
	zone();
	bassert(type_slice->elem_type);

	if (analyze_slot(ctx, analyze_slot_conf_basic, &type_slice->elem_type, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	struct id *user_id = NULL;
	if (type_slice->base.node && type_slice->base.node->kind == AST_IDENT) {
		user_id = &type_slice->base.node->data.ident.id;
	}

	if (mir_is_placeholder(type_slice->elem_type)) {
		MIR_CEV_WRITE_AS(struct mir_type *, &type_slice->base.value, ctx->builtin_types->t_placeholer);
		return_zone(PASS);
	}

	if (type_slice->elem_type->value.type->kind != MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_slice->elem_type->node, "Expected type name.");
		return_zone(FAIL);
	}

	bassert(mir_is_comptime(type_slice->elem_type) && "This should be an error");
	struct mir_type *elem_type = MIR_CEV_READ_AS(struct mir_type *, &type_slice->elem_type->value);
	bmagic_assert(elem_type);

	if (elem_type->kind == MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_slice->elem_type->node, "Generic 'type' cannot be used as slice base type.");
		return_zone(FAIL);
	}

	elem_type = create_type_ptr(ctx, elem_type);

	MIR_CEV_WRITE_AS(struct mir_type *, &type_slice->base.value, create_type_slice(ctx, MIR_TYPE_SLICE, user_id, elem_type, false));

	return_zone(PASS);
}

struct result analyze_instr_type_dynarr(struct context *ctx, struct mir_instr_type_dyn_arr *type_dynarr) {
	zone();
	// We need TypeInfo initialized because it's needed as member of dynamic array type!
	struct id *missing_rtti_type_id = lookup_builtins_rtti(ctx);
	if (missing_rtti_type_id) {
		return_zone(WAIT(missing_rtti_type_id->hash));
	}

	bassert(type_dynarr->elem_type);

	if (analyze_slot(ctx, analyze_slot_conf_basic, &type_dynarr->elem_type, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	struct id *user_id = NULL;
	if (type_dynarr->base.node && type_dynarr->base.node->kind == AST_IDENT) {
		user_id = &type_dynarr->base.node->data.ident.id;
	}

	if (mir_is_placeholder(type_dynarr->elem_type)) {
		MIR_CEV_WRITE_AS(struct mir_type *, &type_dynarr->base.value, ctx->builtin_types->t_placeholer);
		return_zone(PASS);
	}

	if (type_dynarr->elem_type->value.type->kind != MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_dynarr->elem_type->node, "Expected type name.");
		return_zone(FAIL);
	}

	if (!mir_is_comptime(type_dynarr->elem_type)) {
		report_error(EXPECTED_COMPTIME, type_dynarr->elem_type->node, "Dynamic array element type is supposed to be compile-time known.");
		return_zone(FAIL);
	}
	struct mir_type *elem_type = MIR_CEV_READ_AS(struct mir_type *, &type_dynarr->elem_type->value);
	bmagic_assert(elem_type);

	if (elem_type->kind == MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_dynarr->elem_type->node, "Generic 'type' cannot be used as dynamic array base type.");
		return_zone(FAIL);
	}

	elem_type = create_type_ptr(ctx, elem_type);

	MIR_CEV_WRITE_AS(struct mir_type *, &type_dynarr->base.value, create_type_struct_dynarr(ctx, MIR_TYPE_DYNARR, user_id, elem_type));

	return_zone(PASS);
}

struct result analyze_instr_type_vargs(struct context *ctx, struct mir_instr_type_vargs *type_vargs) {
	zone();
	struct mir_type *elem_type = NULL;
	if (type_vargs->elem_type) {
		if (analyze_slot(ctx, analyze_slot_conf_basic, &type_vargs->elem_type, NULL) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}

		if (type_vargs->elem_type->value.type->kind != MIR_TYPE_TYPE) {
			report_error(INVALID_TYPE, type_vargs->elem_type->node, "Expected type name.");
			return_zone(FAIL);
		}

		bassert(mir_is_comptime(type_vargs->elem_type) && "This should be an error");
		elem_type = MIR_CEV_READ_AS(struct mir_type *, &type_vargs->elem_type->value);
		bmagic_assert(elem_type);
	} else {
		// use Any
		elem_type = lookup_builtin_type(ctx, BUILTIN_ID_ANY);
		if (!elem_type) return_zone(WAIT(builtin_ids[BUILTIN_ID_ANY].hash));
	}
	bassert(elem_type);
	elem_type = create_type_ptr(ctx, elem_type);
	MIR_CEV_WRITE_AS(struct mir_type *, &type_vargs->base.value, create_type_slice(ctx, MIR_TYPE_VARGS, NULL, elem_type, false));

	return_zone(PASS);
}

struct result analyze_instr_type_array(struct context *ctx, struct mir_instr_type_array *type_arr) {
	zone();
	bassert(type_arr->base.value.type);
	bassert(type_arr->elem_type->state == MIR_IS_COMPLETE);

	if (!mir_is_placeholder(type_arr->len) && analyze_slot(ctx, analyze_slot_conf_default, &type_arr->len, ctx->builtin_types->t_s64) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	if (analyze_slot(ctx, analyze_slot_conf_basic, &type_arr->elem_type, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	// len
	if (!mir_is_comptime(type_arr->len)) {
		report_error(EXPECTED_CONST, type_arr->len->node, "Array size must be compile-time constant.");
		return_zone(FAIL);
	}

	if (mir_is_placeholder(type_arr->elem_type)) {
		MIR_CEV_WRITE_AS(struct mir_type *, &type_arr->base.value, ctx->builtin_types->t_placeholer);
		return_zone(PASS);
	}

	if (type_arr->elem_type->value.type->kind != MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_arr->elem_type->node, "Expected type name.");
		return_zone(FAIL);
	}

	// We use 1 as default array size in case it's just a placeholder type in the function recipe!
	const s64 len = mir_is_placeholder(type_arr->len) ? 1 : MIR_CEV_READ_AS(s64, &type_arr->len->value);
	if (len == 0) {
		report_error(INVALID_ARR_SIZE, type_arr->len->node, "Array size cannot be 0.");
		return_zone(FAIL);
	}

	// elem type
	bassert(mir_is_comptime(type_arr->elem_type));

	struct mir_type *elem_type = MIR_CEV_READ_AS(struct mir_type *, &type_arr->elem_type->value);
	bmagic_assert(elem_type);

	if (elem_type->kind == MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_arr->elem_type->node, "Generic 'type' cannot be used as array element type.");
		return_zone(FAIL);
	}

	MIR_CEV_WRITE_AS(struct mir_type *, &type_arr->base.value, create_type_array(ctx, type_arr->id, elem_type, len));
	return_zone(PASS);
}

struct result analyze_instr_type_poly(struct context *ctx, struct mir_instr_type_poly *type_poly) {
	zone();
	// nothing to do here...
	return_zone(PASS);
}

struct result analyze_instr_type_enum(struct context *ctx, struct mir_instr_type_enum *type_enum) {
	zone();
	mir_instrs_t *variant_instrs = type_enum->variants;
	const bool    is_flags       = type_enum->is_flags;
	bassert(sarrlenu(variant_instrs));
	// Validate and setup enum base type.
	struct mir_type *base_type;
	if (type_enum->base_type) {
		// @Incomplete 2026-09-05: Enum should probably use type resolver as well?
		base_type = MIR_CEV_READ_AS(struct mir_type *, &type_enum->base_type->value);
		bmagic_assert(base_type);

		// Enum type must be integer!
		if (base_type->kind != MIR_TYPE_INT) {
			report_error(INVALID_TYPE, type_enum->base_type->node, "Base type of enumerator must be an integer type.");
			return_zone(FAIL);
		}
		if (is_flags && base_type->data.integer.is_signed) {
			report_warning(type_enum->base_type->node, "Base type of 'flags' enumerator should be unsigned number.");
		}
	} else {
		base_type = is_flags ? ctx->builtin_types->t_u32 : ctx->builtin_types->t_s32;
	}
	bassert(base_type && "Invalid enum base type.");
	mir_variants_t *variants = arena_alloc(ctx->small_array_arena);
	for (usize i = 0; i < sarrlenu(variant_instrs); ++i) {
		struct mir_instr              *it            = sarrpeek(variant_instrs, i);
		struct mir_instr_decl_variant *variant_instr = (struct mir_instr_decl_variant *)it;
		struct mir_variant            *variant       = variant_instr->variant;
		bassert(variant && "Missing variant.");
		sarrput(variants, variant);
	}

	struct mir_type *type = create_type_enum(ctx,
	                                         .user_id     = type_enum->user_id,
	                                         .scope       = type_enum->scope,
	                                         .scope_layer = type_enum->scope_layer,
	                                         .base_type   = base_type,
	                                         .variants    = variants,
	                                         .is_flags    = is_flags);

	MIR_CEV_WRITE_AS(struct mir_type *, &type_enum->base.value, type);
	return_zone(PASS);
}

struct result analyze_instr_type_ptr(struct context *ctx, struct mir_instr_type_ptr *type_ptr) {
	zone();
	bassert(type_ptr->type);

	if (analyze_slot(ctx, analyze_slot_conf_basic, &type_ptr->type, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	if (!mir_is_comptime(type_ptr->type)) {
		report_error(INVALID_TYPE, type_ptr->type->node, "Expected compile time known type after '*' pointer type declaration.");
		return_zone(FAIL);
	}

	struct mir_type *src_type = type_ptr->type->value.type;
	if (mir_is_placeholder(type_ptr->type)) {
		type_ptr->base.value.type = src_type;
		return_zone(PASS);
	}

	if (src_type->kind != MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_ptr->type->node, "Expected type name.");
		return_zone(FAIL);
	}

	struct mir_type *src_type_value = MIR_CEV_READ_AS(struct mir_type *, &type_ptr->type->value);
	bmagic_assert(src_type_value);

	if (src_type_value->kind == MIR_TYPE_TYPE) {
		report_error(INVALID_TYPE, type_ptr->base.node, "Cannot create pointer to type.");
		return_zone(FAIL);
	}

	MIR_CEV_WRITE_AS(struct mir_type *, &type_ptr->base.value, create_type_ptr(ctx, src_type_value));
	return_zone(PASS);
}

static inline bool is_type_valid_for_binop(const struct mir_type *type, const enum binop_kind op) {
	bassert(type);
	switch (type->kind) {
	case MIR_TYPE_INT:
	case MIR_TYPE_NULL:
	case MIR_TYPE_REAL:
	case MIR_TYPE_PTR:
	case MIR_TYPE_POLY:
	case MIR_TYPE_PLACEHOLDER:
		return true;
	case MIR_TYPE_BOOL:
		return ast_binop_is_logic(op);
	case MIR_TYPE_TYPE:
	case MIR_TYPE_ENUM: {
		if (type->data.enm.is_flags) {
			return op == BINOP_EQ || op == BINOP_NEQ || op == BINOP_OR || op == BINOP_AND;
		} else {
			return op == BINOP_EQ || op == BINOP_NEQ;
		}
	}
	default:
		break;
	}
	return false;
}

struct result analyze_instr_binop(struct context *ctx, struct mir_instr_binop *binop) {
	zone();

	const bool is_lhs_volatile_int = mir_is_volatile_int_type(binop->lhs);
	const bool is_rhs_volatile_int = mir_is_volatile_int_type(binop->rhs);

	if (is_lhs_volatile_int && is_rhs_volatile_int) {
		mir_set_volatile_int_type(&binop->base, binop->lhs->value.type);
		return_zone(SKIP);
	}

	{ // Handle type propagation & waiting for incomplete types...
		struct mir_type *lhs_type = binop->lhs->value.type;
		struct mir_type *rhs_type = binop->rhs->value.type;

		if (is_load_needed(binop->lhs)) lhs_type = mir_deref_type(lhs_type);
		if (is_load_needed(binop->rhs)) rhs_type = mir_deref_type(rhs_type);

		// Check incomplete types to support implicit casts from child to base structs.
		if (mir_is_pointer_type(lhs_type)) {
			struct result result = analyze_check_incomplete_struct_inheritance_hierarchy(binop->lhs);
			if (result.state != ANALYZE_PASSED) return result;
		}
		if (mir_is_pointer_type(rhs_type)) {
			struct result result = analyze_check_incomplete_struct_inheritance_hierarchy(binop->rhs);
			if (result.state != ANALYZE_PASSED) return result;
		}

		const bool lhs_is_null        = binop->lhs->value.type->kind == MIR_TYPE_NULL;
		const bool can_propagate_RtoL = (can_impl_cast(lhs_type, rhs_type) && !is_rhs_volatile_int) || is_lhs_volatile_int || mir_is_inferred_type(lhs_type);

		if (can_propagate_RtoL) {
			// Propagate right hand side expression type to the left.
			if (analyze_slot(ctx, analyze_slot_conf_default, &binop->lhs, rhs_type) != ANALYZE_PASSED) return_zone(FAIL);
			if (analyze_slot(ctx, analyze_slot_conf_basic, &binop->rhs, NULL) != ANALYZE_PASSED) return_zone(FAIL);
		} else {
			// Propagate left hand side expression type to the right.
			if (analyze_slot(ctx, analyze_slot_conf_basic, &binop->lhs, NULL) != ANALYZE_PASSED) return_zone(FAIL);
			if (analyze_slot(ctx, lhs_is_null ? analyze_slot_conf_basic : analyze_slot_conf_default, &binop->rhs, lhs_is_null ? NULL : binop->lhs->value.type) != ANALYZE_PASSED) return_zone(FAIL);
			if (lhs_is_null) {
				if (analyze_stage_set_null(ctx, NULL, &binop->lhs, binop->rhs->value.type, false) != ANALYZE_STAGE_BREAK) return_zone(FAIL);
			}
		}
	}

	struct mir_instr *lhs = binop->lhs;
	struct mir_instr *rhs = binop->rhs;
	bassert(lhs && rhs);
	bassert(lhs->state == MIR_IS_COMPLETE);
	bassert(rhs->state == MIR_IS_COMPLETE);

	const bool lhs_valid = is_type_valid_for_binop(lhs->value.type, binop->op);
	const bool rhs_valid = is_type_valid_for_binop(rhs->value.type, binop->op);
	if (!(lhs_valid && rhs_valid)) {
		error_types(ctx, lhs->value.type, rhs->value.type, binop->base.node, "Invalid operation for %s type.");
		return_zone(FAIL);
	}

	struct mir_type *type = ast_binop_is_logic(binop->op) ? ctx->builtin_types->t_bool : lhs->value.type;
	bassert(type);

	binop->base.value.type = type;
	// when binary operation has lhs and rhs values known in compile it is known
	// in compile time also
	binop->base.value.is_comptime = lhs->value.is_comptime && rhs->value.is_comptime;
	binop->base.value.addr_mode   = MIR_VAM_RVALUE;

	return_zone(PASS);
}

struct result analyze_instr_call_loc(struct context *ctx, struct mir_instr_call_loc *loc) {
	zone();
	struct id *missing = lookup_builtins_code_loc(ctx);
	if (missing) return_zone(WAIT(missing->hash));
	loc->base.value.type = ctx->builtin_types->t_CodeLocation_ptr;
	if (!loc->call_node) return_zone(PASS);

	struct mir_type *type = ctx->builtin_types->t_CodeLocation;
	struct mir_var  *var  = create_var_impl(ctx,
                                          &(create_var_impl_args_t){
	                                            .name        = IMPL_CALL_LOC,
	                                            .alloc_type  = type,
	                                            .is_global   = true,
	                                            .is_comptime = true,
                                          });
	vm_alloc_global(ctx->vm, ctx->assembly, var);

	vm_stack_ptr_t   dest               = vm_read_var(ctx->vm, var);
	struct mir_type *dest_file_type     = mir_get_struct_elem_type(type, 0);
	vm_stack_ptr_t   dest_file          = vm_get_struct_elem_ptr(ctx->assembly, type, dest, 0);
	struct mir_type *dest_line_type     = mir_get_struct_elem_type(type, 1);
	vm_stack_ptr_t   dest_line          = vm_get_struct_elem_ptr(ctx->assembly, type, dest, 1);
	struct mir_type *dest_function_type = mir_get_struct_elem_type(type, 2);
	vm_stack_ptr_t   dest_function      = vm_get_struct_elem_ptr(ctx->assembly, type, dest, 2);
	struct mir_type *dest_hash_type     = mir_get_struct_elem_type(type, 3);
	vm_stack_ptr_t   dest_hash          = vm_get_struct_elem_ptr(ctx->assembly, type, dest, 3);
	struct mir_type *dest_internal_type = mir_get_struct_elem_type(type, 4);
	vm_stack_ptr_t   dest_internal      = vm_get_struct_elem_ptr(ctx->assembly, type, dest, 4);

	struct location *call_location = loc->call_node->location;

	const str_t          filepath = call_location->unit->filepath;
	const struct mir_fn *owner_fn = mir_instr_owner_fn(&loc->base);
	loc->function_name            = str_empty;
	if (owner_fn) {
		loc->function_name = owner_fn->full_name;
	}

	// Generate source location hash.
	str_buf_t str_hash = get_tmp_str();
	str_buf_append_fmt(&str_hash, "{str}{u32}", filepath, (u32)call_location->line);
	const hash_t hash = strhash(str_hash);
	put_tmp_str(str_hash);

	vm_write_string(ctx->vm, dest_file_type, dest_file, filepath);
	vm_write_string(ctx->vm, dest_function_type, dest_function, loc->function_name);
	vm_write_int(dest_line_type, dest_line, (u64)call_location->line);
	vm_write_int(dest_hash_type, dest_hash, (u64)hash);
	vm_write_ptr(dest_internal_type, dest_internal, (vm_stack_ptr_t)loc->call_node);

	loc->meta_var = var;
	loc->hash     = hash;
	return_zone(PASS);
}

struct result analyze_instr_msg(struct context *ctx, struct mir_instr_msg *msg) {
	zone();
	if (!msg->expr) {
		if (sarrlenu(msg->args) != 1) {
			report_invalid_call_argument_count(ctx, msg->base.node, 1, sarrlenu(msg->args));
			return_zone(FAIL);
		}
		msg->expr = sarrpeek(msg->args, 0);
	}
	if (analyze_slot(ctx, analyze_slot_conf_basic, &msg->expr, ctx->builtin_types->t_string_literal) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}
	if (!mir_is_comptime(msg->expr)) {
		report_error(EXPECTED_COMPTIME, msg->expr->node, "Compiler error message is supposed to be compile-time known.");
		return_zone(FAIL);
	}
	vm_stack_ptr_t message_ptr = _mir_cev_read(&msg->expr->value);
	const str_t    message     = vm_read_string(ctx->vm, msg->expr->value.type, message_ptr);
	unref_instr(msg->expr);
	erase_instr_tree(msg->expr, false, false);
	switch (msg->message_kind) {
	case MIR_USER_MSG_ERROR:
		report_error(USER, msg->base.node, "" STR_FMT "", STR_ARG(message));
		return_zone(FAIL);
	case MIR_USER_MSG_WARNING:
		report_warning(msg->base.node, "" STR_FMT "", STR_ARG(message));
		return_zone(PASS);
	}
	BL_UNREACHABLE;
}

struct result analyze_instr_cond_insert(struct context *ctx, struct mir_instr_cond_insert *cond_insert) {
	zone();
	bassert(cond_insert->cond && cond_insert->then_block);
	bassert(cond_insert->cond->state == MIR_IS_COMPLETE);

	if (analyze_slot(ctx, analyze_slot_conf_default, &cond_insert->cond, ctx->builtin_types->t_bool) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	const bool is_condition_comptime = mir_is_comptime(cond_insert->cond);
	if (!is_condition_comptime) {
		report_error(EXPECTED_COMPTIME, cond_insert->cond->node, "Static if expression is supposed to be known in compile-time.");
		return_zone(FAIL);
	}

	const bool  cond       = MIR_CEV_READ_AS(bool, &cond_insert->cond->value);
	struct ast *then_block = cond ? cond_insert->then_block : cond_insert->else_block;
	if (!then_block) return_zone(PASS);

	struct mir_insertion_context insertion_context = {0};
	insertion_begin(ctx, &insertion_context, &cond_insert->base, cond_insert->codegen);
	{
		if (then_block->kind == AST_BLOCK) {
			// Unroll the block. Note we don't create a new scope!
			for (usize i = 0; i < sarrlenu(then_block->data.block.nodes); ++i) {
				struct ast *tmp = sarrpeek(then_block->data.block.nodes, i);
				ast(ctx, tmp);
			}
		} else {
			ast(ctx, then_block);
		}
	}
	insertion_end(ctx, &insertion_context);

	return_zone(PASS);
}

struct result analyze_instr_defer(struct context *ctx, struct mir_instr_defer *defer) {
	zone();
	struct mir_fn *fn = mir_instr_owner_fn(&defer->base);
	bassert(fn && "Defer statement outside of function is not supported!");
	sarrput(&fn->defer_stack, defer->code);
	return_zone(PASS);
}

struct result analyze_instr_defer_insert(struct context *ctx, struct mir_instr_defer_insert *defer_insert) {
	zone();
	bassert(defer_insert->base.node);

	if (defer_insert->base.owner_block->is_unreachable) return_zone(PASS);

	struct scope *scope = defer_insert->base.node->owner_scope;
	bassert(scope);

	struct mir_fn *fn = mir_instr_owner_fn(&defer_insert->base);
	bassert(fn);

	const s64 num = sarrlen(&fn->defer_stack);
	if (!num) return_zone(PASS);

	struct scope *break_parent_scope = defer_insert->break_parent_scope;

	// clang-format off
	struct mir_insertion_context insertion_context = {0};
	insertion_begin(ctx, &insertion_context, &defer_insert->base, defer_insert->codegen); {
		while (scope_is_local(scope))  {
			for (s32 index = num; index-- > 0;) {
				struct ast *node = sarrpeek(&fn->defer_stack, index);
				if (node->owner_scope != scope) continue;
				ast(ctx, node);
			}
			if (scope == break_parent_scope) break;
			scope = scope->parent;
		}
	} insertion_end(ctx, &insertion_context);
	// clang-format on

	return_zone(PASS);
}

struct result analyze_instr_unop(struct context *ctx, struct mir_instr_unop *unop) {
	zone();
	if (mir_is_volatile_int_type(unop->expr)) {
		mir_set_volatile_int_type(&unop->base, unop->expr->value.type);
		return_zone(SKIP);
	}

	struct mir_type          *expected_type = unop->op == UNOP_NOT ? ctx->builtin_types->t_bool : NULL;
	const analyze_stage_fn_t *conf          = unop->op == UNOP_NOT ? analyze_slot_conf_default : analyze_slot_conf_basic;

	if (analyze_slot(ctx, conf, &unop->expr, expected_type) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	bassert(unop->expr && unop->expr->state == MIR_IS_COMPLETE);

	struct mir_type *expr_type = unop->expr->value.type;
	bassert(expr_type);

	switch (unop->op) {
	case UNOP_NOT: {
		if (expr_type->kind != MIR_TYPE_BOOL) return_zone(FAIL);
		break;
	}

	case UNOP_BIT_NOT: {
		if (expr_type->kind != MIR_TYPE_INT && (expr_type->kind != MIR_TYPE_ENUM && expr_type->data.enm.is_flags)) {
			str_buf_t type_name = mir_type2str(expr_type, /* prefer_name */ true);
			report_error_after(INVALID_TYPE,
			                   unop->base.node,
			                   "Invalid operation for type '" STR_FMT "'. This operation "
			                   "is valid for integer or enum flags types only.",
			                   STR_ARG(type_name));
			put_tmp_str(type_name);
			return_zone(FAIL);
		}
		break;
	}

	case UNOP_POS:
	case UNOP_NEG: {
		if (expr_type->kind != MIR_TYPE_INT && expr_type->kind != MIR_TYPE_REAL) {
			str_buf_t type_name = mir_type2str(expr_type, /* prefer_name */ true);
			report_error_after(INVALID_TYPE,
			                   unop->base.node,
			                   "Invalid operation for type '" STR_FMT "'. This operation "
			                   "is valid for integer or real types only.",
			                   STR_ARG(type_name));
			put_tmp_str(type_name);
			return_zone(FAIL);
		}
		break;
	}

	default:
		break;
	}

	unop->base.value.type        = expr_type;
	unop->base.value.is_comptime = unop->expr->value.is_comptime;
	unop->base.value.addr_mode   = unop->expr->value.addr_mode;

	return_zone(PASS);
}

struct result analyze_instr_const(struct context UNUSED(*ctx), struct mir_instr_const *cnst) {
	zone();
	bassert(cnst->base.value.type);
	return_zone(PASS);
}

struct result analyze_instr_ret(struct context *ctx, struct mir_instr_ret *ret) {
	zone();
	// compare return value with current function type
	struct mir_instr_block *block = ret->base.owner_block;
	if (!block->terminal) block->terminal = &ret->base;

	struct mir_type *fn_type = ast_current_fn(ctx)->type;
	bassert(fn_type);
	bassert(fn_type->kind == MIR_TYPE_FN);

	if (ret->value) {
		if (analyze_slot(ctx, analyze_slot_conf_default, &ret->value, fn_type->data.fn.ret_type) != ANALYZE_PASSED) {
			return_zone(FAIL);
		}
	}

	struct mir_instr *value = ret->value;
	if (value) {
		bassert(value->state == MIR_IS_COMPLETE);
	}

	const bool expected_ret_value = !mir_type_cmp(fn_type->data.fn.ret_type, ctx->builtin_types->t_void);

	// return value is not expected, and it's not provided
	if (!expected_ret_value && !value) {
		return_zone(PASS);
	}

	// return value is expected, but it's not provided
	if (expected_ret_value && !value) {
		report_error_after(INVALID_EXPR, ret->base.node, "Expected return value.");
		return_zone(FAIL);
	}

	// return value is not expected, but it's provided
	if (!expected_ret_value && value) {
		report_error(INVALID_EXPR, value->node, "Unexpected return value.");
		return_zone(FAIL);
	}

	if (value) {
		if (mir_is_in_comptime_fn(&ret->base) && value->value.type->kind == MIR_TYPE_PTR) {
			report_warning(ret->value->node,
			               "Returning a pointer from compile-time evaluated function is not safe! Address of "
			               "allocated data on stack or heap in compile-time are not the same in runtime.");
		}
		if (ret->expected_comptime && !mir_is_comptime(value)) {
			report_error(EXPECTED_COMPTIME, value->node, "Expected compile-time known value.");
			return_zone(FAIL);
		}
	}

	return_zone(PASS);
}

struct result analyze_instr_decl_var(struct context *ctx, struct mir_instr_decl_var *decl) {
	zone();
	struct mir_var *var = decl->var;
	bassert(var);

	// Immutable declaration can be comptime, but only if it's initializer value is also
	// comptime!
	bool is_decl_comptime = isnotflag(var->iflags, MIR_VAR_MUTABLE) && decl->init && mir_is_comptime(decl->init);

	// Resolve declaration type if not set implicitly to the target variable by
	// compiler.
	if (decl->type && !var->value.type) {
		struct result result = analyze_resolve_type(ctx, decl->type, &var->value.type);
		if (result.state != ANALYZE_PASSED) return_zone(result);
	}

#if BL_ASSERT_ENABLE
	if (isflag(var->iflags, MIR_VAR_GLOBAL_INLINE_INIT)) bassert(isflag(var->iflags, MIR_VAR_GLOBAL));
#endif

	if (isflag(var->iflags, MIR_VAR_GLOBAL) && !isflag(var->iflags, MIR_VAR_STRUCT_TYPEDEF) && !isflag(var->iflags, MIR_VAR_GLOBAL_INLINE_INIT)) {
		bassert(var->linkage_name.len && "Missing variable linkage name!");
		// Un-exported globals have unique linkage name to solve potential conflicts
		// with extern symbols.
		var->linkage_name = unique_name(ctx, var->linkage_name);

		// Globals are set by initializer so we can skip all checks, rest of the
		// work is up to set initializer instruction! There is one exceptional case:
		// we use init value as temporary value for incomplete structure
		// declarations (struct can use pointer to self type inside it's body). This
		// value is later replaced by initializer instruction.
		return_zone(PASS);
	}

	if (isflag(var->flags, FLAG_THREAD_LOCAL)) {
		report_error(INVALID_DIRECTIVE, var->decl_node, "Thread local variable must be global.");
		return_zone(FAIL);
	}

	// Continue only with local variables and struct typedefs.
	bool has_initializer = decl->init;
#if BL_ASSERT_ENABLE
	if (isflag(var->iflags, MIR_VAR_GLOBAL_INLINE_INIT)) bassert(has_initializer);
#endif

	if (has_initializer) {
		// Resolve variable initializer. Here we use analyze_slot_initializer call to
		// fulfill possible array to slice cast.
		if (var->value.type) {
			if (analyze_slot_initializer(ctx, analyze_slot_conf_default, &decl->init, var->value.type) != ANALYZE_PASSED) {
				return_zone(FAIL);
			}
		} else {
			if (analyze_slot_initializer(ctx, analyze_slot_conf_basic, &decl->init, NULL) != ANALYZE_PASSED) {
				return_zone(FAIL);
			}

			// infer type
			struct mir_type *type = decl->init->value.type;
			bassert(type);
			if (type->kind == MIR_TYPE_NULL) type = type->data.null.base_type;
			var->value.type = type;
		}

		// Immutable and comptime initializer value.
		is_decl_comptime &= decl->init->value.is_comptime;
	} else if (isnotflag(var->flags, FLAG_NO_INIT)) {
		bassert(isnotflag(var->iflags, MIR_VAR_STRUCT_TYPEDEF) && "Expected initializer for structure type definition.");
		// Create default initializer for locals without explicit initialization.
		struct mir_type  *type         = var->value.type;
		struct mir_instr *default_init = create_default_value_for_type(ctx, type);
		insert_instr_before(&decl->base, default_init);
		analyze_instr_rq(ctx, default_init);
		decl->init = default_init;
	}
	// @Cleanup: Duplicate?
	decl->base.value.is_comptime = var->value.is_comptime = is_decl_comptime;

	bool do_usage_check = isnotflag(var->iflags, MIR_VAR_STRUCT_TYPEDEF);
	if (isflag(var->iflags, MIR_VAR_ARG_TMP)) {
		// @Hack: This is needed because in case the argument is referenced only from the argument
		// list of the current function, we get unused variable warning later for this variable. So
		// we disable usage checking in case the argument was referenced more than once. (The first
		// reference is actually initialization of this variable).
		bassert(var->arg_index >= 0);
		bassert(var->decl_scope && var->decl_scope->kind == SCOPE_FN_BODY);
		bassert(decl->base.owner_block);
		struct mir_fn *fn = decl->base.owner_block->owner_fn;
		bmagic_assert(fn);

		struct mir_arg *orig_arg = mir_get_fn_arg(fn->type, var->arg_index);
		assert(orig_arg);
		do_usage_check = orig_arg->ref_count < 2;
	}

	struct result state = analyze_var(ctx, decl->var, do_usage_check);
	if (state.state != ANALYZE_PASSED) return_zone(state);

	if (mir_is_comptime(&decl->base) && decl->init) {
		// @Note 2026-05-08: Initialized later during comptime evaluation?
		// initialize when known in compile-time
		var->value.data = decl->init->value.data;
		bassert(var->value.data && "Incomplete comptime var initialization.");
	}
	return_zone(PASS);
}

// =================================================================================================
// Function Polymorphism
// =================================================================================================

static void poly_type_match(struct mir_type *recipe, struct mir_type *other, struct mir_type **poly_type, struct mir_type **matching_type) {
#define push_if_valid(expr) \
	if (is_valid) { \
		sarrput(&queue, (expr)); \
	} \
	(void)0
	zone();
	mir_types_t queue = SARR_ZERO;

	bool is_valid = other != NULL;
	push_if_valid(other);
	sarrput(&queue, recipe);
	while (sarrlen(&queue)) {
		struct mir_type *current_recipe = sarrpop(&queue);
		struct mir_type *current_other  = is_valid ? sarrpop(&queue) : NULL;
		bassert(current_recipe);
		const bool is_master = current_recipe->kind == MIR_TYPE_POLY && current_recipe->data.poly.is_master;
		if (is_master) {
			*matching_type = current_other;
			*poly_type     = current_recipe;
			break;
		}

		if (current_recipe->kind == MIR_TYPE_SLICE) {
			// Handle conversion of arrays to slice.
			struct mir_type *slice_elem_type = mir_deref_type(mir_get_struct_elem_type(current_recipe, MIR_SLICE_PTR_INDEX));
			if (is_valid) {
				if (current_other->kind == MIR_TYPE_ARRAY) {
					push_if_valid(current_other->data.array.elem_type);
				} else if (current_other->kind == MIR_TYPE_DYNARR || current_other->kind == MIR_TYPE_SLICE) {
					push_if_valid(mir_deref_type(mir_get_struct_elem_type(current_other, MIR_SLICE_PTR_INDEX)));
				} else {
					is_valid = false;
				}
			}
			sarrput(&queue, slice_elem_type);
			continue;
		}
		if (current_other && current_recipe->kind != MIR_TYPE_VARGS && (current_recipe->kind != current_other->kind)) {
			is_valid = false;
		}
		switch (current_recipe->kind) {
		case MIR_TYPE_PTR:
			push_if_valid(current_other->data.ptr.expr);
			sarrput(&queue, current_recipe->data.ptr.expr);
			break;
		case MIR_TYPE_FN: {
			mir_args_t *recipe_args = current_recipe->data.fn.args;
			mir_args_t *other_args  = is_valid ? current_other->data.fn.args : NULL;
			for (usize i = 0; i < sarrlenu(recipe_args); ++i) {
				struct mir_arg *arg = sarrpeek(recipe_args, i);
				if (i < sarrlenu(other_args))
					sarrput(&queue, sarrpeek(other_args, i)->type);
				else
					is_valid = false;
				sarrput(&queue, arg->type);
			}
			break;
		}
		case MIR_TYPE_VARGS:
			push_if_valid(current_other);
			sarrput(&queue, mir_deref_type(mir_get_struct_elem_type(current_recipe, MIR_SLICE_PTR_INDEX)));

			break;
		case MIR_TYPE_DYNARR: {
			push_if_valid(mir_deref_type(mir_get_struct_elem_type(current_other, MIR_SLICE_PTR_INDEX)));
			sarrput(&queue, mir_deref_type(mir_get_struct_elem_type(current_recipe, MIR_SLICE_PTR_INDEX)));

			break;
		}
		case MIR_TYPE_ARRAY: {
			push_if_valid(current_other->data.array.elem_type);
			sarrput(&queue, current_recipe->data.array.elem_type);
			break;
		}
		case MIR_TYPE_BOOL:
		case MIR_TYPE_REAL:
		case MIR_TYPE_INT:
		case MIR_TYPE_POLY:
		case MIR_TYPE_STRING:
			break;

		default:
			is_valid = false;
		}
	}
	sarrfree(&queue);
	return_zone();
#undef push_if_valid
}

static inline void begin_poly_replacement(struct context *ctx, mir_types_t *queue, struct mir_instr_call *call) {
	ctx->instantiate.queue     = queue;
	ctx->instantiate.index     = 0;
	ctx->instantiate.call      = call;
	ctx->instantiate.is_active = true;
}

static inline void clear_poly_replacement(struct context *ctx) {
	ctx->instantiate.queue = NULL;
	ctx->instantiate.index = 0;
}

static inline void end_poly_replacement(struct context *ctx) {
	bl_zeromem(&ctx->instantiate, sizeof(ctx->instantiate));
}

// =================================================================================================
// Function call analyze pass
// =================================================================================================
struct overload_pair {
	s32            priority;
	struct mir_fn *fn;
};

static int overload_compar(const void *a, const void *b) {
	const s32 pa = ((struct overload_pair *)a)->priority;
	const s32 pb = ((struct overload_pair *)b)->priority;
	return pb - pa;
}

static struct mir_fn *group_select_overload(struct context *ctx, struct mir_instr_call *call, const struct mir_fn_group *group) {
	bmagic_assert(group);
	const mir_fns_t *variants = group->variants;
	bassert(sarrlenu(variants));

	// Use the first one as fallback.
	struct mir_fn *selected_fn            = sarrpeek(variants, 0);
	sarr_t(struct overload_pair, 32) list = SARR_ZERO;

	// Select possible candidates. We iterate over all variants and check if needed arguments are in
	// the place.
	//
	// 1) No arguments are expected
	//    - Select variants with no arguments.
	//    - Select variants with defaulted argument at the 1st position.
	//
	// 2) At least one argument is excepted
	//    - Select variants with defaulted argument at Nth position.
	//    - Select variants with matching argument count.
	for (usize i = 0; i < sarrlenu(variants); ++i) {
		struct mir_fn    *fn   = sarrpeek(variants, i);
		const mir_args_t *args = fn->type->data.fn.args;

		bool is_selected = true;
		bool is_vargs    = false;
		for (usize j = 0; j < sarrlenu(args); ++j) {
			const struct mir_arg *arg         = sarrpeek(args, j);
			const bool            is_default  = arg->default_value;
			const bool            is_provided = j < sarrlenu(call->args);

			is_vargs = arg->type->kind == MIR_TYPE_VARGS;
			if (is_provided) continue;
			if (is_default) break;
			if (is_vargs) break;
			is_selected = false;
			break;
		}
		if (is_selected && (is_vargs || sarrlenu(call->args) <= sarrlenu(args))) {
			struct overload_pair pair = (struct overload_pair){.fn = fn};
			sarrput(&list, pair);
		}
	}

	if (sarrlenu(&list) == 0) goto DONE;

	// Find the best candidate.
	for (usize i = 0; i < sarrlenu(&list); ++i) {
		struct overload_pair *pair = &sarrpeek(&list, i);
		const mir_args_t     *args = pair->fn->type->data.fn.args;
		for (usize j = 0; j < sarrlenu(call->args) && j < sarrlenu(args); ++j) {
			struct mir_instr *arg      = sarrpeek(call->args, j);
			struct mir_type  *arg_type = arg->value.type;

			if (arg->kind == MIR_INSTR_COMPOUND && arg->state == MIR_IS_PENDING) {
				report_error(INVALID_TYPE, arg->node, "Use of untyped compound expression with overloaded function is not allowed due to explicitness."
				                                      " Expression type must be specified like this 'Type.{ ... }'.");
				return NULL;
			}

			const struct mir_type *t1 = is_load_needed(arg) ? mir_deref_type(arg_type) : arg_type;
			const struct mir_type *t2 = sarrpeek(args, j)->type;
			bassert(t1 && t2);

			if (mir_type_cmp(t1, t2)) {
				// Exact type match.
				pair->priority += 3;
				continue;
			}
			if (can_impl_cast(t1, t2) || can_impl_convert_to(ctx, t1, t2)) {
				pair->priority += t2 == ctx->builtin_types->t_Any ? 1 : 2;
				continue;
			}
			if (t2->kind == MIR_TYPE_VARGS) {
				pair->priority += 1;
			}
			// TODO What about template types?
			break;
		}
	}

	// Sort by priority
	qsort(sarrdata(&list), sarrlenu(&list), sizeof(struct overload_pair), &overload_compar);

	struct overload_pair *selected = &sarrpeek(&list, 0);
	if (sarrlen(&list) > 1) {
		struct overload_pair *other = &sarrpeek(&list, 1);
		if (selected->priority == other->priority) {
			report_error(AMBIGUOUS,
			             call->base.node,
			             "Function overload is ambiguous. Cannot decide which implementation should be "
			             "used based on call-side argument list.");

			for (usize i = 0; i < sarrlenu(&list); ++i) {
				other = &sarrpeek(&list, i);
				if (other->priority != selected->priority) break;
				report_note(other->fn->decl_node, "Possible overload:");
				blog("Priority: %d", other->priority);
			}
		}
	}
	selected_fn = selected->fn;

DONE:
	sarrfree(&list);
	bassert(selected_fn);

	if (isflag(selected_fn->flags, FLAG_OBSOLETE)) {
		report_warning(call->base.node, "Function overload is marked as obsolete. " STR_FMT "", STR_ARG(selected_fn->obsolete_message));
	}

	return selected_fn;
}

static inline void replace_callee(struct mir_instr_call *call, struct mir_fn *replacement_fn) {
	bassert(replacement_fn && replacement_fn->prototype && replacement_fn->prototype->kind == MIR_INSTR_FN_PROTO);
	unref_instr(call->callee);
	erase_instr_tree(call->callee, /* keep_root */ false, /* force */ false);
	call->callee = replacement_fn->prototype;
}

static inline struct mir_type *get_called_function_type(const struct mir_instr_call *call) {
	struct mir_type *callee_type = call->callee->value.type;
	if (mir_is_pointer_type(callee_type)) {
		callee_type = mir_deref_type(callee_type);
	}
	bassert(callee_type);
	return callee_type;
}

static inline struct mir_instr *insert_default_argument_call_value_placeholder(struct context *ctx, struct mir_instr_call *call, struct ast *default_value_node) {
	bassert(call);
	// Create direct reference to default value and insert it into call
	// argument list. Here we modify call->args array!!!
	struct mir_instr *insert_location = sarrpeekor(call->args, sarrlenu(call->args) - 1, &call->base);

	struct mir_instr *call_default_arg = create_instr_const_placeholder(ctx, default_value_node);

	sarrput(call->args, call_default_arg);
	insert_instr_before(insert_location, call_default_arg);
	analyze_instr_rq(ctx, call_default_arg);
	return call_default_arg;
}

static inline struct mir_instr *replace_default_argument_placeholder(struct context *ctx, struct mir_instr_call *call, struct mir_arg *fn_arg) {
	bassert(call && fn_arg && fn_arg->default_value);
	bassert(fn_arg->index >= 0 && fn_arg->index < sarrlen(call->args) && "Argument index out of range!");

	struct mir_instr *placeholder = sarrpeek(call->args, fn_arg->index);
	bassert(mir_is_placeholder(placeholder) && placeholder->kind == MIR_INSTR_CONST);

	erase_instr(placeholder);

	struct mir_instr *insert_location = sarrpeekor(call->args, fn_arg->index - 1, &call->base);

	struct mir_instr *call_default_arg;
	if (fn_arg->default_value->kind == MIR_INSTR_CALL_LOC) {
		// Original InstrCallLoc is used only as note that we must generate real one
		// containing information about call instruction location.
		bassert(call->base.node);
		bassert(call->base.node->location);
		struct ast *orig_node = fn_arg->default_value->node;
		call_default_arg      = create_instr_call_loc(ctx, orig_node, call->base.node);
	} else {
		call_default_arg = create_instr_decl_direct_ref(ctx, NULL, fn_arg->default_value);
	}
	sarrpeek(call->args, fn_arg->index) = ref_instr(call_default_arg);
	insert_instr_before(insert_location, call_default_arg);
	analyze_instr_rq(ctx, call_default_arg);
	return call_default_arg;
}

static inline struct mir_instr *insert_default_argument_call_value(struct context *ctx, struct mir_instr_call *call, struct mir_instr *default_value) {
	bassert(call && default_value);
	// Create direct reference to default value and insert it into call
	// argument list. Here we modify call->args array!!!
	struct mir_instr *insert_location = sarrpeekor(call->args, sarrlenu(call->args) - 1, &call->base);

	struct mir_instr *call_default_arg;
	if (default_value->kind == MIR_INSTR_CALL_LOC) {
		// Original InstrCallLoc is used only as note that we must generate real one
		// containing information about call instruction location.
		bassert(call->base.node);
		bassert(call->base.node->location);
		struct ast *orig_node = default_value->node;
		call_default_arg      = ref_instr(create_instr_call_loc(ctx, orig_node, call->base.node));
	} else {
		call_default_arg = ref_instr(create_instr_decl_direct_ref(ctx, NULL, default_value));
	}

	sarrput(call->args, call_default_arg);
	insert_instr_before(insert_location, call_default_arg);
	analyze_instr_rq(ctx, call_default_arg);
	return call_default_arg;
}

// Do the validation of call argument, this function can modify the argument list and generate some
// cast/convert operations if needed. It should be called only once for each argument!
struct result analyze_call_slot(struct context *ctx, struct mir_instr_call *call, struct mir_arg *fn_arg) {
	zone();
	bassert(call && call->base.kind == MIR_INSTR_CALL);

	struct mir_instr **call_arg_instr_ref = &sarrpeek(call->args, fn_arg->index);
	if (analyze_slot(ctx, analyze_slot_conf_call_arg_prescan, call_arg_instr_ref, fn_arg ? fn_arg->type : NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	// Analyze argument instruction slot, this may modify the original instruction listed in
	// call arguments, so we have to update the local argument pointer afterwards.
	if (mir_is_placeholder(sarrpeek(call->args, fn_arg->index))) {
		if (!replace_default_argument_placeholder(ctx, call, fn_arg)) {
			return_zone(FAIL);
		}
	}

	struct mir_type *expected_arg_type = fn_arg->type;
	if (analyze_slot(ctx, analyze_slot_conf_full, call_arg_instr_ref, expected_arg_type) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}
	bassert(*call_arg_instr_ref);

	const bool comptime_required = isflag(fn_arg->flags, FLAG_COMPTIME) || mir_is_comptime(&call->base);

	// Check if the provided function argument is compile-time known in case it's required.
	if (comptime_required && !mir_is_comptime(*call_arg_instr_ref)) {
		report_error(EXPECTED_COMPTIME, (*call_arg_instr_ref)->node, "Function call argument is supposed to be compile-time known.");
		if (isflag(fn_arg->flags, FLAG_COMPTIME)) {
			report_note(fn_arg->decl_node, "Argument declared here:");
		}
		return_zone(FAIL);
	}

	return_zone(PASS);
}

static struct result analyze_call_stage_resolve_called_object(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_resolve_called_type(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_validate_called_object(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_check_arguments(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_resolve_overload(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_prescan_arguments(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_resolve_instance_type(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_instantiate(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_finalize(struct context *ctx, struct mir_instr_call *call);
static struct result analyze_call_stage_finalize_dummy_with_placeholders(struct context *ctx, struct mir_instr_call *call);

static mir_call_analyze_stage_fn_t analyze_call_default_pipeline[] = {
    &analyze_call_stage_resolve_called_object,
    &analyze_call_stage_check_arguments,
    &analyze_call_stage_validate_called_object,
    &analyze_call_stage_prescan_arguments,
    &analyze_call_stage_finalize,
    NULL,
};

static mir_call_analyze_stage_fn_t analyze_call_overload_pipeline[] = {
    &analyze_call_stage_resolve_overload,
    &analyze_call_stage_resolve_called_object,
    &analyze_call_stage_validate_called_object,
    &analyze_call_stage_prescan_arguments,
    &analyze_call_stage_finalize,
    NULL,
};

/*

INSTANTIATION

Instantiation kicks in in case called function is polymorph or contains comptime arguments. In such case, user created function is
called "recipe". Recipe does not produce any real function body until it's called, only function prototype is created. Later when
we hit call instruction pointing to recipe, instantiation starts. In multiple steps below:

*/
static mir_call_analyze_stage_fn_t analyze_call_instantiate_pipeline[] = {
    &analyze_call_stage_prescan_arguments,     // Regular argument prescan.
    &analyze_call_stage_resolve_instance_type, // Here we take call argument list and recipe argument list and generate type resolver for real function signature. At this stage all polymorph "master" types are replaced with requested types.
    &analyze_call_stage_resolve_called_type,   // We have to wait for the type resolver, once it's analyzed and evaluated real type is set to call->called_fn_type.
    &analyze_call_stage_finalize,              // We use generated type to fully analyze all input args at this stage. Full analyze is required for later instance caching to work reliably. Also things like .MY_ENUM (where enum type is inferred from the argument slot) are properly analyzed.
    &analyze_call_stage_instantiate,           // At this stage we generate function signature identity (hash containing list of all replaced polymorph argument types and serialized values of comptime arguments). The identity hash is used to lookup in instance cache. New function is generated only in case it's not found in the cache.
    &analyze_call_stage_resolve_called_object, // Final step here is to wait for replaced callee analyze.
    NULL,
};

static mir_call_analyze_stage_fn_t analyze_call_generated_with_placeholders_pipeline[] = {
    &analyze_call_stage_finalize_dummy_with_placeholders,
    NULL,
};

// Resolve callee of the function and schedule it for analyze if it's not analyzed yet.
struct result analyze_call_stage_resolve_called_object(struct context *ctx, struct mir_instr_call *call) {
	zone();
	bassert(call->callee);

	struct id *missing_any = lookup_builtins_any(ctx);
	if (missing_any) return_zone(WAIT(missing_any->hash));

	bassert(call->callee->state != MIR_IS_ERASED);
	if (call->callee->state != MIR_IS_COMPLETE) {
		// Case for directly called anonymous functions `fn (){ ... }()`.
		bassert(call->callee->kind == MIR_INSTR_FN_PROTO);
		struct mir_instr_fn_proto *fn_proto = (struct mir_instr_fn_proto *)call->callee;
		if (!fn_proto->pushed_for_analyze) {
			fn_proto->pushed_for_analyze = true;
			analyze_schedule(ctx, call->callee);
		}
		return_zone(POSTPONE);
	}
	if (analyze_slot(ctx, analyze_slot_conf_basic, &call->callee, NULL) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}
	return_zone(PASS);
}

struct result analyze_call_stage_resolve_called_type(struct context *ctx, struct mir_instr_call *call) {
	zone();
	bassert(call->instantiation.type_resolver);
	struct result result = analyze_resolve_type(ctx, call->instantiation.type_resolver, &call->called_fn_type);
	if (result.state != ANALYZE_PASSED) return_zone(result);

	bassert(call->called_fn_type);

	// Validate type.
	if (call->called_fn_type->kind != MIR_TYPE_FN) {
		report_error(EXPECTED_FUNC, call->callee->node, "Expected function or function group name.");
		return_zone(FAIL);
	}

	return_zone(PASS);
}

struct result analyze_call_stage_validate_called_object(struct context *ctx, struct mir_instr_call *call) {
	zone();
	struct mir_type *fn_type = get_called_function_type(call);

	if (fn_type->kind == MIR_TYPE_FN) {
		if (mir_is_comptime(call->callee)) {
			call->called_fn = MIR_CEV_READ_AS(struct mir_fn *, &call->callee->value);
			bmagic_assert(call->called_fn);

			if (isflag(call->called_fn->flags, FLAG_COMPTIME)) call->base.value.is_comptime = true;
			if (call->base.value.is_comptime && call->catch_block) {
				report_error(UNEXPECTED_CATCH, call->catch_block, "Catch expression cannot be used on comptime function. Call result will be converted to compile-time known constant.");
				return_zone(FAIL);
			}

			if (call->called_fn->recipe_ext) {

				// In case the call is generated as a part of function signature, we may have some of arguments which are of
				// placeholder type, such function cannot be generated because placeholder argument is basically unknown. So
				// we have to switch to a simpler analyze pipeline. This is sad because the call arguments might be invalid
				// and it will stay uncovered until true implementation of parent generated function is resolved.
				//
				// We may have to find a better solution for this, but currently I have no other ideas...
				bool is_called_with_placeholder = false;

				for (usize index = 0; index < sarrlenu(call->args); ++index) {
					struct mir_instr *call_arg_instr = sarrpeek(call->args, index);
					if (call_arg_instr->value.type && call_arg_instr->value.type->kind == MIR_TYPE_PLACEHOLDER) {
						is_called_with_placeholder = true;
						break;
					}
				}

				if (is_called_with_placeholder) {
					call->analyze_pipeline = analyze_call_generated_with_placeholders_pipeline;
				} else {
					call->analyze_pipeline = analyze_call_instantiate_pipeline;
				}
			} else {

				// @Note 2025-12-08: In case of inferred compound or enum types, we have to provide argument types as soon as possible.
				//                   Note that the same analyzer steps are visited again later when call analyze is finalized, so there
				//                   is some room for optimization.
				for (usize index = 0; index < sarrlenu(call->args); ++index) {
					struct mir_instr **call_arg_instr_ref = &sarrpeek(call->args, index);
					struct mir_arg    *fn_arg             = sarrpeekor(fn_type->data.fn.args, index, NULL);

					if (analyze_slot(ctx, analyze_slot_conf_call_arg_prescan, call_arg_instr_ref, fn_arg ? fn_arg->type : NULL) != ANALYZE_PASSED) {
						return_zone(FAIL);
					}
				}
			}

		} else {
			// Called via pointer.
			bassert(mir_is_pointer_type(call->callee->value.type));
			call->called_fn = NULL;
		}
	} else if (fn_type->kind == MIR_TYPE_FN_GROUP) {
		bassert(!mir_is_pointer_type(call->callee->value.type) && "Groups cannot be called via pointer.");
		call->analyze_pipeline = analyze_call_overload_pipeline;
	} else {
		report_error(EXPECTED_FUNC, call->callee->node, "Expected function or function group name.");
		return_zone(FAIL);
	}

	call->called_fn_type = fn_type;
	return_zone(PASS);
}

struct result analyze_call_stage_finalize_dummy_with_placeholders(struct context *ctx, struct mir_instr_call *call) {
	zone();
	// This stage is only dummy finalizer for the call analyze pass, the called object must be generated, but
	// call side provides at least one placeholder argument, so the function canot be properly generated.

	// We might can check more stuff here?
	assert(call->is_inside_recipe && "This is valid only in case the call is generated as a part of function recipe!");
	assert(!call->base.value.type && "Function type is supposed to be null and replaced by placeholder type!");
	call->base.value.type = ctx->builtin_types->t_placeholer;

	return_zone(PASS);
}

struct result analyze_call_stage_resolve_overload(struct context *ctx, struct mir_instr_call *call) {
	zone();
	bcalled_once_assert(call, resolve_overload);
	bassert(call->called_fn == NULL);
	struct mir_fn_group *group = MIR_CEV_READ_AS(struct mir_fn_group *, &call->callee->value);
	bmagic_assert(group);

	// Function group will be replaced with constant function reference. Best callee
	// candidate selection is based on call arguments not on return type! The best
	// function is selected but it could be still invalid so we have to validate it as
	// usual.
	struct mir_fn *selected_overload_fn;
	// lookup best call candidate in group
	selected_overload_fn = group_select_overload(ctx, call, group);
	if (!selected_overload_fn) {
		return_zone(FAIL);
	}

	bmagic_assert(selected_overload_fn);
	replace_callee(call, selected_overload_fn);
	return_zone(PASS);
}

struct result analyze_call_stage_resolve_instance_type(struct context *ctx, struct mir_instr_call *call) {
	zone();
	bcalled_once_assert(call, generate_proto);

	// We're calling polymorph or mixed function recipe, so we have to generate its
	// implementation first!
	bassert(call->called_fn);
	runtime_measure_begin(generated);

	struct result result = PASS;

	struct mir_fn *recipe_fn = call->called_fn;
	bmagic_assert(recipe_fn);
	bassert(recipe_fn->recipe_ext);

	struct mir_fn_recipe *recipe = recipe_fn->recipe_ext;
	bmagic_assert(recipe);

	// --------------------------------------------------------------------------------
	// PHASE 1: Resolve polymorph replacement.
	// --------------------------------------------------------------------------------
	const bool is_polymorph = isflag(recipe->flavor, MIR_FN_RECIPE_FLAVOR_POLY);
	if (is_polymorph) {
		str_buf_t debug_replacement_str = get_tmp_str();

		const struct mir_type *recipe_fn_type = recipe_fn->type;
		bassert(recipe_fn_type && recipe_fn_type->kind == MIR_TYPE_FN);

		call->instantiation.type_replacement_queue = arena_alloc(ctx->small_array_arena);
		mir_types_t *queue                         = call->instantiation.type_replacement_queue;

		// Resolve polymorph replacements only for polymorph functions.
		const usize func_argc = sarrlenu(recipe_fn_type->data.fn.args);
		const usize call_argc = sarrlenu(call->args);

		for (usize index = 0; index < MAX(func_argc, call_argc); ++index) {
			struct mir_arg   *recipe_fn_arg  = sarrpeekor(recipe_fn_type->data.fn.args, index, NULL);
			struct mir_instr *call_arg_instr = sarrpeekor(call->args, index, NULL);

			if (!recipe_fn_arg) break;

#if BL_ASSERT_ENABLE
			// @Note: Default values was resolved in previous stage. However the argument on
			// call-side still can be missing in case recipe_fn_arg is vargs, we should properly
			// report such a situation.
			if (!call_arg_instr) bassert(recipe_fn_arg->type->kind == MIR_TYPE_VARGS);
#endif

			struct mir_type *call_arg_type = call_arg_instr ? call_arg_instr->value.type : NULL;

			if (call_arg_type && is_load_needed(call_arg_instr)) {
				call_arg_type = mir_deref_type(call_arg_type);
			}

			struct mir_type *poly_type     = NULL;
			struct mir_type *matching_type = NULL;
			poly_type_match(recipe_fn_arg->type, call_arg_type, &poly_type, &matching_type);
			if (poly_type && !matching_type) {
				bassert(poly_type->user_id);

				ast_nodes_t *ast_poly_args = recipe->ast_lit_fn->data.expr_fn.type->data.type_fn.args;
				struct ast  *ast_poly_arg  = sarrpeek(ast_poly_args, index);
				struct ast  *err_node      = ast_poly_arg->data.decl.type;

				// We expect polymorph master replacement, but no matching one was found.
				if (call_arg_type) {
					str_buf_t recipe_type_name = mir_type2str(recipe_fn_arg->type, /* prefer_name */ true);
					str_buf_t arg_type_name    = mir_type2str(call_arg_type, /* prefer_name */ true);

					report_error(INVALID_POLY_MATCH,
					             err_node,
					             "Cannot deduce polymorph function argument type '" STR_FMT "'. Expected is "
					             "'%s' but call-side argument type is '%s'.",
					             STR_ARG(poly_type->user_id->str),
					             str_buf_to_c(recipe_type_name),
					             str_buf_to_c(arg_type_name));

					put_tmp_str(recipe_type_name);
					put_tmp_str(arg_type_name);
				} else {
					// Missing argument on call side required for polymorph deduction. Should be
					// reported only for vargs (see the check above).
					report_error(INVALID_POLY_MATCH, err_node, "Cannot deduce polymorph function argument type '" STR_FMT "'.", STR_ARG(poly_type->user_id->str));
				}
				report_note(call->base.node, "Called from here.");
				result = FAIL;
				goto DONE;

			} else if (poly_type && matching_type) {
				bassert(matching_type->kind != MIR_TYPE_POLY);
				bassert(poly_type->user_id);

				if (matching_type->kind == MIR_TYPE_PLACEHOLDER) {
					// We've got placeholder type from default value which is resolved later. This
					// cannot be solved right now, because the default value of the polymorph
					// argument is again polymorph, even generated placeholder variable is of
					// polymorph type. This is caused by the way the type checking of default values
					// works; the default value variable type is the same as argument type and type
					// validation is done when the variable is initialized. We have this
					// functionality to allow 'null' being a default value of pointers.

					// @Incomplete: Try to allow this in the future.
					// @Incomplete: Check this in recipe declaration not when the function is used.
					report_error(INVALID_POLY_MATCH, recipe_fn_arg->default_value->node, "Default values for polymorph master arguments are not allowed for now.");
					result = FAIL;
					goto DONE;
				}

				str_buf_t type_name = mir_type2str(matching_type, /* prefer_name */ true);
				str_buf_append_fmt(&debug_replacement_str, "{str} = {str}; ", poly_type->user_id->str, type_name);
				put_tmp_str(type_name);

				sarrput(queue, matching_type);
			}
		}

		if (debug_replacement_str.len) {
			// @Performance 2026-09-04: We actually need debug replacement only in case of user program error, also we generate it for every call and use eventually only one in case the function call is found in cache later in analyze_call_stage_instantiate.
			call->instantiation.debug_replacement = scdup2(ctx->string_cache, debug_replacement_str);
		}
		put_tmp_str(debug_replacement_str);
	}

	// --------------------------------------------------------------------------------
	// PHASE 2: Generate function signature.
	// --------------------------------------------------------------------------------

	const s32 prev_errorc = builder.errorc;

	// Prepare global state for the function generation.
	begin_poly_replacement(ctx, call->instantiation.type_replacement_queue, isflag(recipe->flavor, MIR_FN_RECIPE_FLAVOR_COMPTIME_ARGS) ? call : NULL);
	ctx->codegen->current_scope_layer        = ++recipe->scope_layer;
	const bool prev_is_inside_fn_declaration = ctx->codegen->is_inside_fn_declaration;
	ctx->codegen->is_inside_fn_declaration   = true;

	call->instantiation.type_resolver = ast_create_type_resolver_call(ctx, recipe->ast_lit_fn->data.expr_fn.type);

	// Resume state.
	end_poly_replacement(ctx);
	ctx->codegen->current_scope_layer      = SCOPE_DEFAULT_LAYER;
	ctx->codegen->is_inside_fn_declaration = prev_is_inside_fn_declaration;

	// Handle invalid AST generation.
	if (builder.errorc != prev_errorc) {
		result = FAIL;
		goto DONE;
	}

DONE:
	batomic_fetch_add_s32(&ctx->assembly->stats.polymorph_ms, runtime_measure_end(generated));
	return_zone(result);
}

struct result analyze_call_stage_instantiate(struct context *ctx, struct mir_instr_call *call) {
#define DEBUG_CACHE 0

	zone();
	bcalled_once_assert(call, generate_body);
	struct mir_type *fn_type = call->called_fn_type;
	mir_types_t     *queue   = call->instantiation.type_replacement_queue;
	bassert(fn_type && fn_type->kind == MIR_TYPE_FN);

	struct mir_fn *recipe_fn = call->called_fn;
	bmagic_assert(recipe_fn);
	bassert(recipe_fn->recipe_ext);

	struct mir_fn_recipe *recipe = recipe_fn->recipe_ext;
	bmagic_assert(recipe);

	str_buf_t identity = get_tmp_str();

	for (usize index = 0; index < sarrlenu(queue); ++index) {
		struct mir_type *replacement_type = sarrpeek(queue, index);
		str_buf_append_fmt(&identity, "{u32};", replacement_type->id.hash);
	}

	mir_args_t *args              = fn_type->data.fn.args;
	const usize type_argc         = sarrlenu(args);
	const usize call_argc         = sarrlenu(call->args);
	usize       args_comptime_num = 0;
	bassert(type_argc == call_argc);
	for (usize index = 0; index < MIN(type_argc, call_argc); ++index) {
		struct mir_instr *instr = sarrpeek(call->args, index);
		struct mir_arg   *arg   = sarrpeek(args, index);
		if (isflag(arg->flags, FLAG_COMPTIME)) {
			bassert(instr->state == MIR_IS_COMPLETE);
			vm_serialize_const_expr_value(&instr->value, &identity);
			str_buf_append(&identity, cstr(";"));
			++args_comptime_num;
		}
	}

	struct mir_fn *replacement_fn = NULL;

	const hash_t identity_hash = strhash(identity);
	const s32    index         = tbl_lookup_index_with_key(recipe->entries, identity_hash, str_buf_view(identity));
	if (index == -1) {
#if DEBUG_CACHE
		blog("NEW[%llu]:    " STR_FMT " >> " STR_FMT, call->base.id, STR_ARG(call->called_fn->linkage_name), STR_ARG(identity));
#endif

		// Create name for generated function
		const str_t original_fn_name = recipe_fn->id ? recipe_fn->id->str : IMPL_FN_NAME;

		struct mir_instr_call *generate_call = NULL;
		if (isflag(recipe->flavor, MIR_FN_RECIPE_FLAVOR_COMPTIME_ARGS)) {
			// In case the function is mixed (has comptime arguments) we must provide them.
			// i.e.: fn (v: s32 #comptime, arr: [v]s32)
			// 2025-12-16: We have to duplicate here in case the call is comptime, the call instruction is
			//             later mutated to constant and all call related information is lost. This mutation
			//             happens before new body is processed and all comptime arguments are replaced.
			generate_call = mir_is_comptime(&call->base) ? (struct mir_instr_call *)duplicate_instr(ctx, &call->base) : call;
		}

		// Prepare global state for the function generation.
		begin_poly_replacement(ctx, call->instantiation.type_replacement_queue, generate_call);
		ctx->codegen->current_scope_layer = ++recipe->scope_layer;

		const s32 prev_errorc = builder.errorc;
		// Generate new function.
		struct mir_instr *instr_fn_proto = ast_expr_lit_fn(ctx,
		                                                   .lit_fn                = recipe->ast_lit_fn,
		                                                   .decl_node             = recipe_fn->decl_node,
		                                                   .explicit_linkage_name = unique_name(ctx, original_fn_name),
		                                                   .is_global             = recipe_fn->is_global,
		                                                   .flags                 = recipe_fn->flags);

		// Resume state.
		end_poly_replacement(ctx);
		ctx->codegen->current_scope_layer = SCOPE_DEFAULT_LAYER;

		// Handle invalid AST generation.
		if (builder.errorc != prev_errorc) goto DONE;

		bassert(instr_fn_proto && instr_fn_proto->kind == MIR_INSTR_FN_PROTO);
		replacement_fn = MIR_CEV_READ_AS(struct mir_fn *, &instr_fn_proto->value);
		bmagic_assert(replacement_fn);

		bassert(!replacement_fn->instance_ext);
		replacement_fn->instance_ext = arena_alloc(&ctx->mir_arenas->fn_instance);

		replacement_fn->instance_ext->first_call_node         = call->base.node;
		replacement_fn->instance_ext->debug_replacement_types = call->instantiation.debug_replacement;
		if (!isflag(replacement_fn->flags, FLAG_NO_CACHE) && args_comptime_num == type_argc && recipe->flavor == MIR_FN_RECIPE_FLAVOR_COMPTIME_ARGS && isflag(replacement_fn->flags, FLAG_COMPTIME)) {
			replacement_fn->instance_ext->is_exec_result_cache_enabled = true;
		}

		struct recipe_entry entry = (struct recipe_entry){
		    .hash        = identity_hash,
		    .key         = scdup2(ctx->string_cache, identity),
		    .replacement = replacement_fn,
		};
		tbl_insert(recipe->entries, entry);

		batomic_fetch_add_s32(&ctx->assembly->stats.polymorph_count, 1);

	} else {
#if DEBUG_CACHE
		blog("CACHED[%llu]: " STR_FMT " >> " STR_FMT, call->base.id, STR_ARG(call->called_fn->linkage_name), STR_ARG(identity));
#endif
		replacement_fn = recipe->entries[index].replacement;
	}

DONE:
	put_tmp_str(identity);
	if (!replacement_fn) return_zone(FAIL);

	replace_callee(call, replacement_fn);
	return_zone(PASS);

#undef DEBUG_CACHE
}

// Check whether the call-side argument is of complete type, this is used in case we need to convert
// the argument to Any value -> RTTI is involved.
static inline struct result is_argumet_ready_for_type_info_generation(struct context *ctx, struct mir_instr *call_arg) {
	struct mir_type *call_arg_type = call_arg->value.type;
	if (call_arg_type->kind == MIR_TYPE_PTR && mir_deref_type(call_arg_type)->kind == MIR_TYPE_TYPE) {
		call_arg_type = *MIR_CEV_READ_AS(struct mir_type **, &call_arg->value);
		bmagic_assert(call_arg_type);
	}
	struct mir_type *incomplete_type = is_incomplete_type(ctx, call_arg_type);
	if (incomplete_type) {
		if (incomplete_type->user_id) {
			return WAIT(incomplete_type->user_id->hash);
		}
		return POSTPONE;
	}
	return PASS;
}

// Go through all call-side arguments and check whether they are of complete struct types. This is required due
// implicit cast support from child -> base structure pointers.
// 2025-09-23: Can be executed multiple times.
struct result analyze_call_stage_check_arguments(struct context *ctx, struct mir_instr_call *call) {
	zone();
	const usize call_argc = sarrlenu(call->args);
	for (usize index = 0; index < call_argc; ++index) {
		struct mir_instr *call_arg_instr = sarrpeek(call->args, index);
		struct result     result         = analyze_check_incomplete_struct_inheritance_hierarchy(call_arg_instr);
		if (result.state != ANALYZE_PASSED) return result;
	}
	return_zone(PASS);
}

// Check whether we have enough arguments to call the function and eventually insert default values
// into call argument list.
// @Note: No type checking is done here yet.
struct result analyze_call_stage_prescan_arguments(struct context *ctx, struct mir_instr_call *call) {
	zone();
	struct mir_type *fn_type = call->called_fn_type;
	bassert(fn_type && fn_type->kind == MIR_TYPE_FN);

	const usize func_argc = sarrlenu(fn_type->data.fn.args);
	const usize call_argc = sarrlenu(call->args);

	const bool is_generated = call->called_fn && call->called_fn->recipe_ext;

	for (usize index = 0; index < MAX(func_argc, call_argc); ++index) {
		struct mir_arg   *fn_arg         = sarrpeekor(fn_type->data.fn.args, index, NULL);
		struct mir_instr *call_arg_instr = sarrpeekor(call->args, index, NULL);

		if (!fn_arg) {
			// We're providing more arguments than the function has.
			goto INVALID_ARGS;
		}

		if (call_arg_instr && fn_arg->type == ctx->builtin_types->t_Any) {
			struct result result = is_argumet_ready_for_type_info_generation(ctx, call_arg_instr);
			if (result.state != ANALYZE_PASSED) return_zone(result);
		}

		// Nothing to do for vargs.
		if (fn_arg->type->kind == MIR_TYPE_VARGS) {
			bassert(!isflag(fn_arg->flags, FLAG_COMPTIME) && "Comptime vargs are not supported!");
			bassert(index + 1 == func_argc && "VArgs must be the last function argument.");
			if (is_vargs_converting_to_any(ctx, fn_arg->type)) {
				for (; index < call_argc; ++index) {
					struct mir_instr *call_arg_instr = sarrpeekor(call->args, index, NULL);
					if (!call_arg_instr) break;

					if (call_arg_instr->kind == MIR_INSTR_COMPOUND && call_arg_instr->state == MIR_IS_PENDING) {
						report_error(INVALID_TYPE, call_arg_instr->node, "Use of untyped compound expression with varargs is not allowed due to explicitness."
						                                                 " Expression type must be specified like this 'Type.{ ... }'.");
						return_zone(FAIL);
					}

					struct result result = is_argumet_ready_for_type_info_generation(ctx, call_arg_instr);
					if (result.state != ANALYZE_PASSED) return_zone(result);
				}
			}
			break;
		}

		// Missing argument on call-side!
		if (!call_arg_instr) {
			// Function expects argument which is not provided!
			if (!fn_arg->default_value) {
				// The current argument does not have default value!
				goto INVALID_ARGS;
			}
			// Provide default arguments here!
			// @Note: Call-side argument list is modified (default argument is appended).
			if (is_generated) {
				call_arg_instr = insert_default_argument_call_value_placeholder(ctx, call, fn_arg->default_value->node);
			} else {
				call_arg_instr = insert_default_argument_call_value(ctx, call, fn_arg->default_value);
			}
			if (!call_arg_instr) return_zone(FAIL);
		}
	}
	// Completeness type check can cause waiting or postpone!
	bcalled_once_assert(call, prescan_args);
	return_zone(PASS);

INVALID_ARGS:
	report_invalid_call_argument_count(ctx, call->base.node, func_argc, call_argc);
	if (call->called_fn && call->called_fn->decl_node) {
		report_note(call->called_fn->decl_node, "Function declared here:");
	}
	return_zone(FAIL);
}

struct result analyze_call_stage_finalize(struct context *ctx, struct mir_instr_call *call) {
	bcalled_once_assert(call, finalize);
	zone();

	// Direct call is call without any reference lookup, usually call to anonymous function, type
	// resolver or variable initializer. Constant value of callee instruction must contain pointer
	// to the struct mir_fn object.
	if (call->callee->kind == MIR_INSTR_FN_PROTO) {
		bmagic_assert(call->called_fn);
		// Direct call of anonymous function.
		++call->called_fn->ref_count;
	}

	// @Note 2025-12-02: The called_function is optional, might not be set for example when function is called via pointer,
	//                   we might reinvestigate this; but it will be problematic, function pointers are not known in compile
	//                   time.
	const enum ast_flags called_fn_flags = call->called_fn ? call->called_fn->flags : 0;

	struct mir_type *fn_type = call->called_fn_type;
	bassert(fn_type && fn_type->kind == MIR_TYPE_FN);
	bassert(!fn_type->data.fn.is_polymorph);

	const usize func_argc = sarrlenu(fn_type->data.fn.args);
	const usize call_argc = sarrlenu(call->args);

	struct mir_type *expected_vargs_elem_type = NULL;

	// We need to store original instruction of the last call-side argument which is used in case we need to
	// properly place the vargs. This solves situation when vargs is empty and the last call-side argument is
	// replaced by load instruction, vargs is later placed before the load which is incorrect for the interpreter
	// and causing execution stack inconsistency problems. So we store the original argument instruction (the one
	// before it's analyzed and replaced eventually).
	//
	// Note that the argument instruction can be erased after compile-time evaluation (and replaced by constant),
	// in this case we need to use the up-to date argument as an instruction location...
	//
	// We might come with a better solution I don't like it...
	struct mir_instr *last_call_arg = call_argc ? sarrpeek(call->args, call_argc - 1) : NULL;

	for (usize index = 0; index < MAX(func_argc, call_argc); ++index) {
		struct mir_arg   *fn_arg         = sarrpeekor(fn_type->data.fn.args, index, NULL);
		struct mir_instr *call_arg_instr = sarrpeekor(call->args, index, NULL);
		bassert(fn_arg);

		bool forward_vargs = false;
		if (call_arg_instr && is_load_needed(call_arg_instr)) {
			forward_vargs = mir_deref_type(call_arg_instr->value.type)->kind == MIR_TYPE_VARGS;
		}

		const bool is_vargs = fn_arg->type->kind == MIR_TYPE_VARGS;

		if (is_vargs && !forward_vargs) {
			// Handle vargs, note that the vargs argument must be the last one in the function
			// argument list (this is already checked before we reach this stage).
			// All following arguments (event 0 is supported) will be converted to the vargs array
			// and passed to the function.

			expected_vargs_elem_type = mir_get_struct_elem_type(fn_arg->type, 1);
			expected_vargs_elem_type = mir_deref_type(expected_vargs_elem_type);
			bassert(expected_vargs_elem_type);

			const s32 vargsc = (s32)(call_argc - (func_argc - 1));
			bassert(vargsc >= 0);

			mir_instrs_t *values = arena_alloc(ctx->small_array_arena);

			struct mir_instr *vargs = ref_instr(create_instr_vargs_impl(ctx, call->base.node, expected_vargs_elem_type, values));

			for (s32 i = 0; i < vargsc; ++i) {
				sarrput(values, sarrpeek(call->args, func_argc + i - 1));
			}

			if (vargsc > 0) {
				insert_instr_after(sarrpeek(call->args, func_argc - 1), vargs);
			} else if (call_argc > 0) {
				assert(last_call_arg);
				if (last_call_arg->state == MIR_IS_ERASED) {
					// The last argument was erased so we cannot use it as a valid location.
					insert_instr_before(sarrpeek(call->args, call_argc - 1), vargs);
				} else {
					insert_instr_before(last_call_arg, vargs);
				}
			} else {
				insert_instr_before(&call->base, vargs);
			}

			if (analyze_instr_vargs(ctx, (struct mir_instr_vargs *)vargs).state != ANALYZE_PASSED) {
				return_zone(FAIL);
			}
			// No evaluation here???
			vargs->state = MIR_IS_COMPLETE;

			// Erase vargs from arguments.
			sarrsetlen(call->args, func_argc - 1);

			// Replace the call-side argument last with vargs.
			sarrput(call->args, vargs);
			call_arg_instr = vargs;
		}

		bassert(call_arg_instr);

		if (isflag(fn_arg->flags, FLAG_COMPTIME) && !isflag(called_fn_flags, FLAG_EXTERN)) {
			bassert(!is_vargs && "VArgs cannot be comptime for now!");
			bassert(!expected_vargs_elem_type);

			// Compile time arguments needs to be analyzed when they are used; currently each mixed
			// function is generated and we cannot analyze call arguments while the function is not
			// generated yet, and we also want be able to use compile-time known arguments as values
			// in the function signature.
			continue;
		}

		// Analyze argument instruction slot, this may modify the original instruction listed in
		// call arguments, so we have to update the local argument pointer afterwards.
		if (analyze_call_slot(ctx, call, fn_arg).state != ANALYZE_PASSED) return_zone(FAIL);
		if (expected_vargs_elem_type) break;
	}

	bassert(sarrlenu(call->args) == sarrlenu(fn_type->data.fn.args) && "Incorrect call analyze!");

	// Set call expression type to function return type.
	call->base.value.type = fn_type->data.fn.ret_type;
	return_zone(PASS);
}

struct result analyze_instr_call(struct context *ctx, struct mir_instr_call *call) {
	zone();
	bassert(call->callee);

	if (!call->analyze_pipeline) call->analyze_pipeline = analyze_call_default_pipeline;
	while (*call->analyze_pipeline) {
		const mir_call_analyze_stage_fn_t *current_pipeline = call->analyze_pipeline;
		struct result                      result           = (*current_pipeline)(ctx, call);
		if (result.state != ANALYZE_PASSED) {
			return_zone(result);
		}
		// Pipeline may changed in one of the stages...
		if (current_pipeline == call->analyze_pipeline) ++call->analyze_pipeline;
	}

	if (call->called_fn) {
		struct mir_fn *fn = call->called_fn;
		// Erase call when the called function is disabled.
		// We do this intentionally after the call is analyzed, this keeps even "dead" code properly
		// analyzed and not breaking over time even if it's removed from the final binary.
		if (fn->is_disabled) {
			const bool remove_completely = !fn->type->data.fn.ret_type;
			call->base.state             = MIR_IS_ANALYZED;

			if (remove_completely) {
				unref_instr(&call->base);
				erase_instr_tree(&call->base, true, true);
			} else {
				// In case function is supposed to return value and is disabled, we just mutate the
				// call instruction to void constant. Invalid usage can be later reported to user.
				erase_instr_tree(&call->base, false, true);
				struct mir_instr_const *replacement = mutate_instr(&call->base, MIR_INSTR_CONST);
				replacement->base.value.type        = ctx->builtin_types->t_void;
			}
		}
	}

	return_zone(PASS);
}

struct result analyze_instr_store(struct context *ctx, struct mir_instr_store *store) {
	zone();

	struct mir_instr *dest = store->dest;

	if (!mir_is_pointer_type(dest->value.type)) {
		report_error(INVALID_EXPR, store->base.node, "Left hand side of the expression cannot be assigned.");
		return_zone(FAIL);
	}

	if (dest->value.addr_mode != MIR_VAM_LVALUE) {
		report_error(INVALID_EXPR, store->base.node, "Cannot assign to immutable constant.");
	}

	struct mir_type *dest_type = mir_deref_type(dest->value.type);
	bassert(dest_type && "Store destination has invalid base type.");

	if (mir_is_pointer_type(dest_type)) {
		struct result result = analyze_check_incomplete_struct_inheritance_hierarchy(store->src);
		if (result.state != ANALYZE_PASSED) return result;
	}

	if (analyze_slot(ctx, analyze_slot_conf_default, &store->src, dest_type) != ANALYZE_PASSED) {
		return_zone(FAIL);
	}

	return_zone(PASS);
}

struct result analyze_instr_block(struct context *ctx, struct mir_instr_block *block) {
	zone();
	bassert(block);

	struct mir_fn *fn = block->owner_fn;
	if (!fn) { // block in global scope
		return_zone(PASS);
	}

	// Append implicit return for void functions or generate error when last
	// block is not terminated

	if (!is_block_terminated(block)) {

		// Exit block and it's terminal break instruction are generated during ast
		// instruction pass and it must be already terminated. Here we generate only breaks to
		// the exit block in case analyzed block is not correctly terminated (it's pretty common
		// since instruction generation is just appending blocks).
		bassert(block != fn->exit_block && "Exit block must be terminated!");

		if (fn->type->data.fn.ret_type->kind == MIR_TYPE_VOID) {
			set_current_block(ctx, block);
			bassert(fn->exit_block && "Current function does not have exit block set or even generated!");
			// @Note 2026-01-26: This is related to the fact that we might have defer insert instruction already in place
			//                   in case it was introduced explicitly by user-defined lexical scope. Thus we check if it's
			//                   present and just change `whole_tree` in case it is. See function `ast_block()`.
			if (block->base.node) {
				if (block->last_instr && block->last_instr->kind == MIR_INSTR_DEFER_INSERT) {
					struct mir_instr_defer_insert *defer_insert = (struct mir_instr_defer_insert *)block->last_instr;
					defer_insert->break_parent_scope            = NULL;
				} else {
					append_instr_defer_insert(ctx, block->base.node, NULL);
				}
			}
			append_instr_br(ctx, NULL, fn->exit_block);
		} else if (block->is_unreachable || block->base.ref_count == 0) {
			set_current_block(ctx, block);
			append_instr_br(ctx, NULL, fn->exit_block);
		}
	}

	if (!block->entry_instr) {
		analyze_instr_block_finalize(ctx, block);
	}

	return_zone(PASS);
}

void analyze_instr_block_finalize(struct context *ctx, struct mir_instr_block *block) {
	bassert(block);
	struct mir_fn *fn = block->owner_fn;
	if (!fn) { // block in global scope
		return;
	}

	if (is_block_terminated(block)) return;
	report_error(MISSING_RETURN, fn->decl_node, "Not every path inside the function return value.");
}

enum result_state _analyze_slot(struct context *ctx, const analyze_stage_fn_t *conf, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	s32 index = 0;
	while (conf[index]) {
		enum stage_state state = conf[index++](ctx, parent_instr, input, slot_type, is_initializer);
		switch (state) {
		case ANALYZE_STAGE_BREAK:
			return ANALYZE_PASSED;
		case ANALYZE_STAGE_FAILED:
			return ANALYZE_FAILED;
		case ANALYZE_STAGE_CONTINUE:
			break;
		}
	}
	return ANALYZE_PASSED;
}

enum stage_state analyze_stage_load(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	if (is_load_needed(*input)) {
		*input = insert_instr_load(ctx, *input);

		struct result r = analyze_instr(ctx, *input);
		if (r.state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;
	}

	return ANALYZE_STAGE_CONTINUE;
}

enum stage_state analyze_stage_unroll(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	struct mir_instr_unroll *unroll = (*input)->kind == MIR_INSTR_UNROLL ? ((struct mir_instr_unroll *)*input) : NULL;
	if (!unroll) return ANALYZE_STAGE_CONTINUE;

	(*input) = unroll->src;
	unref_instr(&unroll->base);
	erase_instr_tree(&unroll->base, false, false);

	return ANALYZE_STAGE_CONTINUE;
}

enum stage_state analyze_stage_set_null(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	bassert(slot_type);
	struct mir_instr *_input = *input;

	if (_input->kind != MIR_INSTR_CONST) return ANALYZE_STAGE_CONTINUE;
	if (_input->value.type->kind != MIR_TYPE_NULL) return ANALYZE_STAGE_CONTINUE;

	if (slot_type->kind == MIR_TYPE_NULL) {
		_input->value.type = slot_type;
		return ANALYZE_STAGE_BREAK;
	}

	if (slot_type->kind == MIR_TYPE_PLACEHOLDER) {
		return ANALYZE_STAGE_BREAK;
	}

	if (mir_is_pointer_type(slot_type)) {
		_input->value.type = create_type_null(ctx, slot_type);
		return ANALYZE_STAGE_BREAK;
	}

	report_error(INVALID_TYPE, _input->node, "Invalid use of null constant.");

	return ANALYZE_STAGE_FAILED;
}

enum stage_state analyze_stage_set_auto(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	bassert(slot_type);
	if ((*input)->kind != MIR_INSTR_CAST) return ANALYZE_STAGE_CONTINUE;
	struct mir_instr_cast *cast = (struct mir_instr_cast *)*input;
	if (!cast->auto_cast) return ANALYZE_STAGE_CONTINUE;
	cast->base.value.type = slot_type;
	if (analyze_instr_cast(ctx, cast, true).state != ANALYZE_PASSED) {
		cast->base.state = MIR_IS_FAILED;
		return ANALYZE_STAGE_FAILED;
	} else {
		cast->base.state = MIR_IS_ANALYZED;
	}
	if (evaluate(ctx, &cast->base) != VM_INTERP_PASSED) {
		cast->base.state = MIR_IS_FAILED;
		return ANALYZE_STAGE_FAILED;
	}

	cast->base.state = MIR_IS_COMPLETE;
	return ANALYZE_STAGE_BREAK;
}

enum stage_state analyze_stage_toany(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	bassert(slot_type);

	// check any
	if (!is_to_any_needed(ctx, *input, slot_type)) return ANALYZE_STAGE_CONTINUE;

	struct result result;
	*input = insert_instr_toany(ctx, *input);
	result = analyze_instr(ctx, *input);
	if (result.state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;

	*input = insert_instr_load(ctx, *input);
	result = analyze_instr(ctx, *input);
	if (result.state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;

	return ANALYZE_STAGE_BREAK;
}

static void insert_and_analyze_tmp_var(struct context *ctx, struct mir_instr **input, const str_t name, const bool is_comptime) {
	struct mir_instr *tmp_var = create_instr_decl_var_impl(ctx,
	                                                       .name        = unique_name(ctx, name),
	                                                       .init        = *input,
	                                                       .is_comptime = is_comptime);
	insert_instr_after(*input, tmp_var);
	analyze_instr_rq(ctx, tmp_var);

	struct mir_instr *tmp_ref = create_instr_decl_direct_ref(ctx, NULL, tmp_var);
	insert_instr_after(tmp_var, tmp_ref);
	analyze_instr_rq(ctx, tmp_ref);
	*input = tmp_ref;
}

enum stage_state analyze_stage_toslice(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	// Cast from dynamic array to slice can be done by bitcast from pointer to dynamic array to
	// slice pointer, both structures have the same data layout of first two members.
	bassert(slot_type);

	struct mir_type *from_type = (*input)->value.type;
	bassert(from_type);

	const bool is_simple_cast = mir_is_pointer_type(from_type);
	if (is_simple_cast) from_type = mir_deref_type(from_type);

	// Validate type.
	if (from_type->kind != MIR_TYPE_STRING && from_type->kind != MIR_TYPE_DYNARR) return ANALYZE_STAGE_CONTINUE;
	if (slot_type->kind != MIR_TYPE_SLICE) return ANALYZE_STAGE_CONTINUE;
	if (!can_impl_convert_to(ctx, from_type, slot_type)) return ANALYZE_STAGE_CONTINUE;

	if (!is_simple_cast) {
		// To convert non-pointer stack value to different type, we need to create temporary
		// variable.
		insert_and_analyze_tmp_var(ctx, input, IMPL_TOSLICE_TMP, false);
	}

	// Build bitcast
	*input = insert_instr_cast(ctx, *input, create_type_ptr(ctx, slot_type));
	if (analyze_instr(ctx, *input).state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;
	// Build load
	*input = insert_instr_load(ctx, *input);
	if (analyze_instr(ctx, *input).state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;

	return ANALYZE_STAGE_BREAK;
}

enum stage_state analyze_stage_arrtoslice(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	// Produce implicit cast from array type to slice. This will create implicit compound
	// initializer representing array length and pointer to array data.
	bassert(slot_type);

	struct mir_type *from_type   = (*input)->value.type;
	const bool       is_comptime = (*input)->value.is_comptime;
	bassert(from_type);

	const bool is_reference = mir_is_pointer_type(from_type);
	if (is_reference) from_type = mir_deref_type(from_type);

	if (from_type->kind != MIR_TYPE_ARRAY) return ANALYZE_STAGE_CONTINUE;
	if (slot_type->kind != MIR_TYPE_SLICE) return ANALYZE_STAGE_CONTINUE;
	if (!can_impl_convert_to(ctx, from_type, slot_type)) return ANALYZE_STAGE_CONTINUE;

	const s64     len    = from_type->data.array.len;
	mir_instrs_t *values = arena_alloc(ctx->small_array_arena);

	if (!is_reference) {
		insert_and_analyze_tmp_var(ctx, input, IMPL_TOSLICE_TMP, is_comptime);
	}

	// Optional node to provide debug locations for generated instructions.
	struct ast *ast_node = (*input)->node;

	// Build array pointer
	struct mir_instr *instr_ptr = create_instr_member_ptr(ctx, .node = ast_node, .target_ptr = *input, .builtin_id = BUILTIN_ID_ARR_PTR);
	insert_instr_after(*input, instr_ptr);
	*input = instr_ptr;
	analyze_instr_rq(ctx, instr_ptr);

	// Build array len constant
	struct mir_instr *instr_len = create_instr_const_int(ctx, ast_node, ctx->builtin_types->t_s64, len, false);
	insert_instr_after(*input, instr_len);
	*input = instr_len;
	analyze_instr_rq(ctx, instr_len);

	// push values
	sarrput(values, instr_len);
	sarrput(values, instr_ptr);

	struct mir_instr *compound                        = create_instr_compound_impl(ctx, ast_node, slot_type, values);
	((struct mir_instr_compound *)compound)->is_naked = !is_initializer;
	ref_instr(compound);

	insert_instr_after(*input, compound);
	*input = compound;

	analyze_instr_rq(ctx, compound);

	return ANALYZE_STAGE_BREAK;
}

static struct mir_type *get_preffered_type_for_volatile_propagation(struct context *ctx, struct mir_type *current, struct mir_type *volatile_candidate) {
	bassert(volatile_candidate && volatile_candidate->kind == MIR_TYPE_INT);
	if (!current) return volatile_candidate;
	bassert(volatile_candidate->kind == current->kind);
	if (volatile_candidate->store_size_bytes > current->store_size_bytes) {
		return volatile_candidate;
	}

	return current;
}

static struct result analyze_propagate_volatile_type(struct context *ctx, struct mir_instr *root_instr, struct mir_type *type) {
	mir_instrs_t queue = SARR_ZERO;

	bassert(!type || type->kind == MIR_TYPE_INT);
	struct mir_type *target_type = type;

	//
	// Pass I. Collect all incomplete instructions.
	//
	// Note there are 3 possible cases:
	// 1) Const instruction.
	//    Simple INT constant literals, we have to execute cast operation directly, because downcasting
	//    might modify the value.
	// 2) Unop instruction.
	// 3) Binop instruction.
	//    Both sides must be volatile!
	sarrput(&queue, root_instr);
	s32 index = 0;

	while (index < sarrlen(&queue)) {
		struct mir_instr *instr = sarrpeek(&queue, index);
		++index;

		bassert(instr && instr->value.type);
		bassert(mir_is_volatile_int_type(instr));

		switch (instr->kind) {
		case MIR_INSTR_CONST:
			if (!type) target_type = get_preffered_type_for_volatile_propagation(ctx, target_type, instr->value.type);
			break;
		case MIR_INSTR_UNOP: {
			struct mir_instr_unop *unop = (struct mir_instr_unop *)instr;
			bassert(unop->base.state == MIR_IS_PENDING);
			sarrput(&queue, unop->expr);
			break;
		}
		case MIR_INSTR_BINOP: {
			struct mir_instr_binop *binop = (struct mir_instr_binop *)instr;
			bassert(binop->base.state == MIR_IS_PENDING);
			sarrput(&queue, binop->lhs);
			sarrput(&queue, binop->rhs);
			break;
		}
		default:
			bassert(false && "Unsupported instruction type for volatile type propagation.");
			break;
		}
	}

	bassert(target_type);

	//
	// Part II. Traverse tree bottom up.
	//
	struct result result = PASS;
	index                = sarrlen(&queue) - 1;
	while (index >= 0 && result.state == ANALYZE_PASSED) {
		struct mir_instr *instr = sarrpeek(&queue, index);
		--index;

		instr->value.is_type_volatile = false;

		switch (instr->kind) {
		case MIR_INSTR_CONST: {
			const enum mir_cast_op op = get_cast_op(instr->value.type, target_type);
			if (op == MIR_CAST_NONE) {
				instr->value.type = target_type;
			} else if (op != MIR_CAST_INVALID) {
				struct mir_const_expr_value *value = &instr->value;
				vm_value_t                   tmp   = {0};
				vm_do_cast((vm_stack_ptr_t)&tmp[0], value->data, target_type, value->type, op);
				memcpy(&value->_tmp[0], &tmp[0], sizeof(vm_value_t));
				instr->value.type = target_type;
			}
			break;
		}
		case MIR_INSTR_UNOP: {
			struct mir_instr_unop *unop = (struct mir_instr_unop *)instr;
			result                      = analyze_instr(ctx, &unop->base);
			break;
		}
		case MIR_INSTR_BINOP: {
			struct mir_instr_binop *binop = (struct mir_instr_binop *)instr;
			result                        = analyze_instr(ctx, &binop->base);
			break;
		}
		default:
			bassert(false && "Unsupported instruction type for volatile type propagation.");
			break;
		}
	}

	struct mir_type *root_type = root_instr->value.type;
	if (!type && root_type->kind == MIR_TYPE_INT && result.state == ANALYZE_PASSED) {
		// @Note 2025-11-24: Since negative literals are parsed as unop(N) we cannot represent correctly negative signed type limits.
		//                   Thus, here we try to find minimum type able to hold negative minimum values in case target type was not
		//                   requested explicitly.
		if (root_type->data.integer.is_signed) {
			bassert(mir_is_comptime(root_instr));
			switch (root_type->store_size_bytes) {
			case 4: {
				const s32 n = MIR_CEV_READ_AS(s32, &root_instr->value);
				if (n == SHRT_MIN) root_instr->value.type = ctx->builtin_types->t_s8;
				break;
			}
			case 8: {
				const s64 n = MIR_CEV_READ_AS(s64, &root_instr->value);
				if (n == INT_MIN) root_instr->value.type = ctx->builtin_types->t_s32;
				break;
			}
			default:
				break;
			}
		} else if (root_type->store_size_bytes == 8) {
			const u64 n = MIR_CEV_READ_AS(u64, &root_instr->value);
			if ((s64)n == LLONG_MIN) root_instr->value.type = ctx->builtin_types->t_s64;
		}
	}

	sarrfree(&queue);
	return result;
}

enum stage_state analyze_stage_propagate_volatile_type(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	if (!mir_is_volatile_int_type(*input)) return ANALYZE_STAGE_CONTINUE;
	struct mir_type *propagate_type = NULL;
	// @Note 2025-11-24: Try to find best base type for the volatile expression.
	if (slot_type) {
		switch (slot_type->kind) {
		case MIR_TYPE_INT:
			propagate_type = slot_type;
			break;
		case MIR_TYPE_PTR:
			propagate_type = ctx->builtin_types->t_s64;
			break;
		case MIR_TYPE_ENUM:
			propagate_type = slot_type->data.enm.base_type;
			bassert(propagate_type);
			break;
		default:
			break;
		}
	}

	struct result r = analyze_propagate_volatile_type(ctx, *input, propagate_type);
	if (r.state == ANALYZE_PASSED) return ANALYZE_STAGE_CONTINUE;
	return ANALYZE_STAGE_FAILED;
}

enum stage_state analyze_stage_implicit_cast(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	if (mir_type_cmp((*input)->value.type, slot_type)) return ANALYZE_STAGE_BREAK;
	if (!can_impl_cast((*input)->value.type, slot_type)) return ANALYZE_STAGE_CONTINUE;
	*input          = insert_instr_cast(ctx, *input, slot_type);
	struct result r = analyze_instr(ctx, *input);
	if (r.state != ANALYZE_PASSED) return ANALYZE_STAGE_FAILED;
	return ANALYZE_STAGE_BREAK;
}

enum stage_state analyze_stage_report_type_mismatch(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	error_types(ctx, (*input)->value.type, slot_type, (*input)->node, NULL);
	return ANALYZE_STAGE_FAILED;
}

enum stage_state analyze_stage_propagate_inferred_type(struct context *ctx, struct mir_instr *parent_instr, struct mir_instr **input, struct mir_type *slot_type, bool is_initializer) {
	struct mir_instr *instr = *input;
	if (instr->state != MIR_IS_PENDING) return ANALYZE_STAGE_CONTINUE;
	if (!mir_is_inferred_type(instr->value.type)) return ANALYZE_STAGE_CONTINUE;

	if (!slot_type || mir_is_inferred_type(slot_type)) {
		report_error(INVALID_TYPE, instr->node, INVALID_ENUM_TYPE_INFER_MESSAGE);
		return ANALYZE_STAGE_FAILED;
	}

	const struct result result = analyze_propagate_inferred_type(ctx, instr, slot_type);
	if (result.state != ANALYZE_PASSED) {
		return ANALYZE_STAGE_FAILED;
	}
	return ANALYZE_STAGE_CONTINUE;
}

struct result analyze_propagate_inferred_type(struct context *ctx, struct mir_instr *instr, struct mir_type *type) {
	bassert(instr);
	bassert(instr->state == MIR_IS_PENDING);
	bassert(mir_is_inferred_type(instr->value.type));
	bassert(!mir_is_inferred_type(type));

	switch (instr->kind) {
	case MIR_INSTR_DECL_REF: {
		struct mir_instr_decl_ref *decl_ref = (struct mir_instr_decl_ref *)instr;
		decl_ref->base.value.type           = type;
		if (type->kind == MIR_TYPE_ENUM) {
			bassert(type->data.enm.scope);
			decl_ref->scope       = type->data.enm.scope;
			decl_ref->scope_layer = type->data.enm.scope_layer;
		} else {
			report_error(INVALID_TYPE, instr->node, INVALID_ENUM_TYPE_INFER_MESSAGE);
			return FAIL;
		}
		break;
	}
	case MIR_INSTR_COMPOUND: {
		instr->value.type = type;
	}

	default:
		bassert("Unsupported instruction for type propagation.");
		break;
	}

	return analyze_instr(ctx, instr);
}

struct result analyze_check_incomplete_struct_inheritance_hierarchy(struct mir_instr *instr) {
	zone();
	bassert(instr);

	// 2025-09-24: This check is required due to possible implicit cast from child struct type pointer to
	//             base (parent) type. In such a case we need complete struct types. Regarding compounds,
	//             there is no point in checking them; these cannot be implicitly casted since they are not
	//             pointers. Also we have to explicitly skip them here, because they might be untyped
	//             (MIR_IS_PENDING) until actual type is inferred from usage (assignment or function call).
	if (instr->kind == MIR_INSTR_COMPOUND) return_zone(PASS);
	if (mir_is_volatile_int_type(instr)) return_zone(PASS);
	if (mir_is_inferred_type(instr->value.type)) return_zone(PASS);
	if (instr->state == MIR_IS_PENDING) return_zone(POSTPONE);

	// 2025-09-24: Actual struct type might be nested in pointer.
	struct mir_type *type = instr->value.type;
	for (; type && mir_is_pointer_type(type); type = mir_deref_type(type)) {
	}
	bassert(type);

	// 2025-09-24: Internally checks only struct types, otherwise NULL is returned and no hierarchy resolve
	//             is executed.
	struct mir_type *incomplete_base = is_incomplete_struct_inheritance_hierarchy(type);
	if (incomplete_base) {
		if (incomplete_base->user_id) {
			return_zone(WAIT(incomplete_base->user_id->hash));
		}
		return_zone(POSTPONE);
	}
	return_zone(PASS);
}

struct result analyze_instr(struct context *ctx, struct mir_instr *instr) {
	zone();
	if (!instr) return_zone(PASS);
	struct result state = PASS;
	if (instr->state == MIR_IS_COMPLETE) return_zone(state);
	if (instr->owner_block) set_current_block(ctx, instr->owner_block);

	enum mir_instr_state *analyze_state = &instr->state;
	bassert((*analyze_state) != MIR_IS_FAILED && "Attempt to analyze already failed instruction?!");
	bassert((*analyze_state) != MIR_IS_ERASED && "Attempt to analyze already erased instruction?!");

	if ((*analyze_state) == MIR_IS_PENDING) {
		BL_TRACY_MESSAGE("ANALYZE", "[%llu] %s", instr->id, mir_instr_name(instr));

		switch (instr->kind) {
		case MIR_INSTR_VARGS:
		case MIR_INSTR_INVALID:
			break;

		case MIR_INSTR_BLOCK:
			state = analyze_instr_block(ctx, (struct mir_instr_block *)instr);
			break;
		case MIR_INSTR_FN_PROTO:
			state = analyze_instr_fn_proto(ctx, (struct mir_instr_fn_proto *)instr);
			break;
		case MIR_INSTR_FN_GROUP:
			state = analyze_instr_fn_group(ctx, (struct mir_instr_fn_group *)instr);
			break;
		case MIR_INSTR_DECL_VAR:
			state = analyze_instr_decl_var(ctx, (struct mir_instr_decl_var *)instr);
			break;
		case MIR_INSTR_DECL_MEMBER:
			state = analyze_instr_decl_member(ctx, (struct mir_instr_decl_member *)instr);
			break;
		case MIR_INSTR_DECL_VARIANT:
			state = analyze_instr_decl_variant(ctx, (struct mir_instr_decl_variant *)instr);
			break;
		case MIR_INSTR_DECL_ARG:
			state = analyze_instr_decl_arg(ctx, (struct mir_instr_decl_arg *)instr);
			break;
		case MIR_INSTR_CALL:
			state = analyze_instr_call(ctx, (struct mir_instr_call *)instr);
			break;
		case MIR_INSTR_MSG:
			state = analyze_instr_msg(ctx, (struct mir_instr_msg *)instr);
			break;
		case MIR_INSTR_CONST:
			state = analyze_instr_const(ctx, (struct mir_instr_const *)instr);
			break;
		case MIR_INSTR_RET:
			state = analyze_instr_ret(ctx, (struct mir_instr_ret *)instr);
			break;
		case MIR_INSTR_STORE:
			state = analyze_instr_store(ctx, (struct mir_instr_store *)instr);
			break;
		case MIR_INSTR_DECL_REF:
			state = analyze_instr_decl_ref(ctx, (struct mir_instr_decl_ref *)instr);
			break;
		case MIR_INSTR_BINOP:
			state = analyze_instr_binop(ctx, (struct mir_instr_binop *)instr);
			break;
		case MIR_INSTR_TYPE_FN:
			state = analyze_instr_type_fn(ctx, (struct mir_instr_type_fn *)instr);
			break;
		case MIR_INSTR_TYPE_FN_GROUP:
			state = analyze_instr_type_fn_group(ctx, (struct mir_instr_type_fn_group *)instr);
			break;
		case MIR_INSTR_TYPE_STRUCT:
			state = analyze_instr_type_struct(ctx, (struct mir_instr_type_struct *)instr);
			break;
		case MIR_INSTR_TYPE_SLICE:
			state = analyze_instr_type_slice(ctx, (struct mir_instr_type_slice *)instr);
			break;
		case MIR_INSTR_TYPE_DYNARR:
			state = analyze_instr_type_dynarr(ctx, (struct mir_instr_type_dyn_arr *)instr);
			break;
		case MIR_INSTR_TYPE_VARGS:
			state = analyze_instr_type_vargs(ctx, (struct mir_instr_type_vargs *)instr);
			break;
		case MIR_INSTR_TYPE_ARRAY:
			state = analyze_instr_type_array(ctx, (struct mir_instr_type_array *)instr);
			break;
		case MIR_INSTR_TYPE_PTR:
			state = analyze_instr_type_ptr(ctx, (struct mir_instr_type_ptr *)instr);
			break;
		case MIR_INSTR_TYPE_ENUM:
			state = analyze_instr_type_enum(ctx, (struct mir_instr_type_enum *)instr);
			break;
		case MIR_INSTR_TYPE_POLY:
			state = analyze_instr_type_poly(ctx, (struct mir_instr_type_poly *)instr);
			break;
		case MIR_INSTR_LOAD:
			state = analyze_instr_load(ctx, (struct mir_instr_load *)instr);
			break;
		case MIR_INSTR_COMPOUND:
			state = analyze_instr_compound(ctx, (struct mir_instr_compound *)instr);
			break;
		case MIR_INSTR_DESIGNATOR:
			state = analyze_instr_designator(ctx, (struct mir_instr_designator *)instr);
		case MIR_INSTR_BR:
			state = analyze_instr_br(ctx, (struct mir_instr_br *)instr);
			break;
		case MIR_INSTR_COND_BR:
			state = analyze_instr_cond_br(ctx, (struct mir_instr_cond_br *)instr);
			break;
		case MIR_INSTR_DEFER:
			analyze_instr_defer(ctx, (struct mir_instr_defer *)instr);
			break;
		case MIR_INSTR_DEFER_INSERT:
			analyze_instr_defer_insert(ctx, (struct mir_instr_defer_insert *)instr);
			break;
		case MIR_INSTR_COND_INSERT:
			state = analyze_instr_cond_insert(ctx, (struct mir_instr_cond_insert *)instr);
			break;
		case MIR_INSTR_UNOP:
			state = analyze_instr_unop(ctx, (struct mir_instr_unop *)instr);
			break;
		case MIR_INSTR_UNREACHABLE:
			state = analyze_instr_unreachable(ctx, (struct mir_instr_unreachable *)instr);
			break;
		case MIR_INSTR_DEBUGBREAK:
			state = analyze_instr_debugbreak(ctx, (struct mir_instr_debugbreak *)instr);
			break;
		case MIR_INSTR_ARG:
			state = analyze_instr_arg(ctx, (struct mir_instr_arg *)instr);
			break;
		case MIR_INSTR_ELEM_PTR:
			state = analyze_instr_elem_ptr(ctx, (struct mir_instr_elem_ptr *)instr);
			break;
		case MIR_INSTR_MEMBER_PTR:
			state = analyze_instr_member_ptr(ctx, (struct mir_instr_member_ptr *)instr);
			break;
		case MIR_INSTR_ADDROF:
			state = analyze_instr_addrof(ctx, (struct mir_instr_addrof *)instr);
			break;
		case MIR_INSTR_CAST:
			state = analyze_instr_cast(ctx, (struct mir_instr_cast *)instr, false);
			break;
		case MIR_INSTR_SIZEOF:
			state = analyze_instr_sizeof(ctx, (struct mir_instr_sizeof *)instr);
			break;
		case MIR_INSTR_ALIGNOF:
			state = analyze_instr_alignof(ctx, (struct mir_instr_alignof *)instr);
			break;
		case MIR_INSTR_TYPE_INFO:
			state = analyze_instr_type_info(ctx, (struct mir_instr_type_info *)instr);
			break;
		case MIR_INSTR_TYPEOF:
			state = analyze_instr_typeof(ctx, (struct mir_instr_typeof *)instr);
			break;
		case MIR_INSTR_PHI:
			state = analyze_instr_phi(ctx, (struct mir_instr_phi *)instr);
			break;
		case MIR_INSTR_TOANY:
			state = analyze_instr_toany(ctx, (struct mir_instr_to_any *)instr);
			break;
		case MIR_INSTR_DECL_DIRECT_REF:
			state = analyze_instr_decl_direct_ref(ctx, (struct mir_instr_decl_direct_ref *)instr);
			break;
		case MIR_INSTR_SWITCH:
			state = analyze_instr_switch(ctx, (struct mir_instr_switch *)instr);
			break;
		case MIR_INSTR_SET_INITIALIZER:
			state = analyze_instr_set_initializer(ctx, (struct mir_instr_set_initializer *)instr);
			break;
		case MIR_INSTR_TEST_CASES:
			state = analyze_instr_test_cases(ctx, (struct mir_instr_test_case *)instr);
			break;
		case MIR_INSTR_CALL_LOC:
			state = analyze_instr_call_loc(ctx, (struct mir_instr_call_loc *)instr);
			break;
		case MIR_INSTR_UNROLL:
			state = analyze_instr_unroll(ctx, (struct mir_instr_unroll *)instr);
			break;
		case MIR_INSTR_USING:
			state = analyze_instr_using(ctx, (struct mir_instr_using *)instr);
			break;
		default:
			babort("Missing analyze of instruction!");
		}

		if ((*analyze_state) == MIR_IS_ERASED) {
			// Instruction was erased completely so we return here.
			bassert(state.state == ANALYZE_PASSED);
			return_zone(state);
		}

		if (state.state == ANALYZE_PASSED) {
			(*analyze_state) = MIR_IS_ANALYZED;
			switch (instr->kind) {
			case MIR_INSTR_COMPOUND:
			case MIR_INSTR_BINOP:
			case MIR_INSTR_UNOP:
			case MIR_INSTR_DECL_REF:
				tbl_erase(ctx->analyze->skipped_instructions, instr);
				break;
			default:
				break;
			}
		} else if (state.state == ANALYZE_FAILED) {
			(*analyze_state) = MIR_IS_FAILED;
#if BL_DEBUG_ENABLE
			fprintf(stdout, "Last instruction being analyzed:\n");
			mir_print_instr(stdout, ctx->assembly, instr);
			fprintf(stdout, "\n\n");
#endif
		} else if (state.state == ANALYZE_SKIP) {
#if BL_ASSERT_ENABLE
			bassert(is_one_of(instr->kind, MIR_INSTR_COMPOUND, MIR_INSTR_BINOP, MIR_INSTR_UNOP, MIR_INSTR_DECL_REF) && "ANALYZE_SKIP is supported only for limited set of instructions!");
			const s32 index = tbl_lookup_index(ctx->analyze->skipped_instructions, instr);
			bassert(index == -1);
#endif
			struct skipped_instr_entry entry = (struct skipped_instr_entry){.hash = instr};
			tbl_insert(ctx->analyze->skipped_instructions, entry);
		}
	} // PENDING

	if ((*analyze_state) == MIR_IS_ANALYZED) {
		bassert(state.state == ANALYZE_PASSED);

		if (instr->kind == MIR_INSTR_CAST && ((struct mir_instr_cast *)instr)->auto_cast) {
			// An auto cast cannot be directly evaluated because it's destination type
			// could change based on usage.
			(*analyze_state) = MIR_IS_COMPLETE;
			return_zone(state);
		} else if (instr->kind == MIR_INSTR_COND_INSERT) {
			(*analyze_state) = MIR_IS_COMPLETE;
			return_zone(state);
		}

		const enum vm_interp_state eval_state = evaluate(ctx, instr);
		switch (eval_state) {
		case VM_INTERP_POSTPONE:
			state = POSTPONE;
			break;
		case VM_INTERP_PASSED: {
			(*analyze_state) = MIR_IS_COMPLETE;
			break;
		}
		case VM_INTERP_ABORT: {
			(*analyze_state) = MIR_IS_FAILED;
			state            = FAIL;
			break;
		}
		}
	}

	if ((*analyze_state) == MIR_IS_FAILED) {
		// Report generated function information here in case of analyze failure.
		report_poly(instr);
	}

	return_zone(state);
}

static inline struct mir_instr *analyze_try_get_next(struct mir_instr *instr) {
	if (!instr) return NULL;
	if (instr->kind == MIR_INSTR_BLOCK) {
		struct mir_instr_block *block = (struct mir_instr_block *)instr;
		return block->entry_instr;
	}

	// Instruction can be the last instruction inside block, but block may not
	// be the last block inside function, we try to get following one.
	struct mir_instr_block *owner_block = instr->owner_block;
	if (owner_block && instr == owner_block->last_instr) {
		if (owner_block->base.next == NULL && owner_block->owner_fn) {
			// Instruction is last instruction of the function body, so the
			// function can be executed in compile time if needed, we need to
			// set flag with this information here.
			owner_block->owner_fn->is_fully_analyzed = true;
		}

		// Return following block.
		return owner_block->base.next;
	}

	return instr->next;
}

static inline struct mir_instr *analyze_get_next_instr(struct context *ctx, struct mir_instr *curr_instr, usize *index, usize *stack_index, bool skip) {
	if (!skip) {
		struct mir_instr *next = analyze_try_get_next(curr_instr);
		if (next) return next;
	}

	if (*index >= arrlenu(ctx->analyze->stack[*stack_index])) {
		arrsetlen(ctx->analyze->stack[*stack_index], 0);
		*index       = 0;
		*stack_index = analyze_swap(ctx);
		if (arrlenu(ctx->analyze->stack[*stack_index]) == 0)
			return NULL;
	}

	return ctx->analyze->stack[*stack_index][(*index)++];
}

static inline void analyze_enque_waiting(struct context *ctx, struct mir_instr *curr_instr, struct result result) {
	instrs_t    *wait_queue = NULL;
	const hash_t hash       = result.waiting_for;
	s32          index      = tbl_lookup_index(ctx->analyze->waiting, hash);
	if (index == -1) {
		struct waiting_entry entry = (struct waiting_entry){.hash = hash, .value = ((instrs_t)SARR_ZERO)};
		tbl_insert(ctx->analyze->waiting, entry);

		index = (s32)tbl_len(ctx->analyze->waiting) - 1; // New item is the last in the array.
		bassert(index >= -1);

		wait_queue = &ctx->analyze->waiting[index].value;
	} else {
		wait_queue = &ctx->analyze->waiting[index].value;
	}

	bassert(wait_queue);
	sarrput(wait_queue, curr_instr);
}

static inline bool can_erase_instr(struct mir_instr *instr) {
	return instr->state == MIR_IS_COMPLETE && instr->ref_count == 0;
}

void analyze(struct context *ctx) {
	zone();
	bcheck_main_thread();

	struct result     result;
	usize             pending_count = 0, index = 0, stack_index = analyze_swap(ctx);
	struct mir_instr *curr_instr = NULL, *prev_instr = NULL;
	bool              skip = false;

	while (true) {

		// Remove unused instructions here!
		if (prev_instr && can_erase_instr(prev_instr)) {
			erase_instr_tree(prev_instr, false, false);
		}

		prev_instr = curr_instr;
		curr_instr = analyze_get_next_instr(ctx, curr_instr, &index, &stack_index, skip);
		skip       = false;

		if (!curr_instr) break;
		bmagic_assert(curr_instr);

		result = analyze_instr(ctx, curr_instr);
		if (is_last_instr_in_block(curr_instr)) {
			analyze_instr_block_finalize(ctx, curr_instr->owner_block);
		}

		switch (result.state) {
		case ANALYZE_PASSED:
		case ANALYZE_SKIP:
			pending_count = 0;
			break;

		case ANALYZE_FAILED:
			pending_count = 0;
			skip          = true;
			break;

		case ANALYZE_POSTPONE:
			// This is preventing analyze endless looping in case one or more instructions are
			// postponed every time. We do not reschedule analyze of the instruction when
			// postpone count reach total instruction pending count (analyze stack contains only
			// postponed instructions).
			if (pending_count++ <= analyze_pending_count(ctx)) analyze_schedule(ctx, curr_instr);
			skip = true;
			break;

		case ANALYZE_WAIT:
			analyze_enque_waiting(ctx, curr_instr, result);
			pending_count = 0;
			skip          = true;
			break;
		}
	}
	return_zone();
}

// @Performance 2025-02-17: This might be expensive, we search throught all waiting references looking
//                          for cycles. Luckily, we call this only in case the compilation failed...
static bool analyze_detect_cyclic_deps(struct context *ctx, struct mir_instr_decl_ref *root_ref) {
	bool result = false;

	array(struct mir_instr_decl_ref *) queue = NULL;
	arrput(queue, root_ref);

	while (arrlen(queue)) {
		struct mir_instr_decl_ref *ref = arrpop(queue);

		const struct ast *parent_decl = ref->base.node ? ref->base.node->data.ref.used_in_decl : NULL;
		if (!parent_decl) break;

		bassert(parent_decl->kind == AST_DECL_ENTITY);

		struct ast *ast_names = parent_decl->data.decl.name;
		bassert(ast_names->kind == AST_LIST);

		ast_nodes_small_t *names = &ast_names->data.list.items;

		for (usize i = 0; i < sarrlenu(names); ++i) {
			struct ast *name = sarrpeek(names, i);
			bassert(name->kind == AST_IDENT);

			if (name == root_ref->scope_entry->node) {
				blog("Loop detected!");
				result = true;
				break;
			}

			const s32 waiting_group_index = tbl_lookup_index(ctx->analyze->waiting, name->data.ident.id.hash);
			if (waiting_group_index == -1) {
				continue;
			}

			instrs_t *wq = &ctx->analyze->waiting[waiting_group_index].value;
			bassert(wq);
			for (usize j = 0; j < sarrlenu(wq); ++j) {
				struct mir_instr *instr = sarrpeek(wq, j);
				bassert(instr);

				if (instr->kind != MIR_INSTR_DECL_REF) continue;
				struct mir_instr_decl_ref *ref = (struct mir_instr_decl_ref *)instr;
				if (!ref->scope) continue;
				if (!ref->rid) continue;

				arrput(queue, ref);
			}
		}
	}

	arrfree(queue);
	return result;
}

void analyze_report_unresolved(struct context *ctx) {
	s32 reported = 0;

	for (u32 i = 0; i < tbl_len(ctx->analyze->waiting); ++i) {
		instrs_t *wq = &ctx->analyze->waiting[i].value;
		bassert(wq);
		for (usize j = 0; j < sarrlenu(wq); ++j) {
			struct mir_instr *instr = sarrpeek(wq, j);
			bassert(instr);

			str_t sym_name = str_empty;
			switch (instr->kind) {
			case MIR_INSTR_DECL_REF: {
				struct mir_instr_decl_ref *ref = (struct mir_instr_decl_ref *)instr;
				if (!ref->scope) continue;
				if (!ref->rid) continue;

				sym_name = ref->rid->str;

				if (ref->scope_entry) {
					if (analyze_detect_cyclic_deps(ctx, ref)) {
						report_error(UNKNOWN_SYMBOL, instr->node, "Cyclic dependency introduced by '" STR_FMT "'. Entity declaration refers to itself in the initialization expression.", STR_ARG(sym_name));
						report_note(ref->scope_entry->node, "Entity declared here:");
						++reported;
						continue;
					}
				}
				break;
			}
			default:
				blog("Waiting instruction: %%%llu %s", instr->id, mir_instr_name(instr));
				continue;
			}

			bassert(sym_name.len && "Invalid unresolved symbol name!");
			report_error(UNKNOWN_SYMBOL, instr->node, "Unknown symbol '" STR_FMT "'.", STR_ARG(sym_name));
			report_poly(instr);

			if (str_match(sym_name, builtin_ids[BUILTIN_ID_MAIN].str)) {
				report_note(NULL, "Executable requires 'main' entry point function: \n\n\tmain :: fn () s32 {\n\t\treturn 0;\n\t}\n");
			}

			++reported;
		}
	}
	if (tbl_len(ctx->analyze->waiting) && !reported) {
#if BL_DEBUG_ENABLE
		for (u32 i = 0; i < tbl_len(ctx->analyze->waiting); ++i) {
			instrs_t *wq = &ctx->analyze->waiting[i].value;
			for (usize j = 0; j < sarrlenu(wq); ++j) {
				struct mir_instr *instr = sarrpeek(wq, j);
				blog("Waiting instruction: %%%llu %s", instr->id, mir_instr_name(instr));
			}
		}
#endif

		report_error(UNKNOWN_SYMBOL, NULL, "Unknown symbol/s detected but not correctly reported, this is compiler bug!");
	}
}

void analyze_report_unused(struct context *ctx) {
	for (usize i = 0; i < arrlenu(ctx->analyze->usage_check_arr); ++i) {
		struct scope_entry *entry = ctx->analyze->usage_check_arr[i];
		if (entry->ref_count > 0) continue;
		if (!entry->node || !entry->id) continue;
		bassert(entry->node->location);
		const str_t name = entry->id->str;

		switch (entry->node->owner_scope->kind) {
		case SCOPE_GLOBAL:
		case SCOPE_PRIVATE: {
			report_warning(entry->node, "Unused symbol '" STR_FMT "'. Mark the symbol as '#maybe_unused' if it's intentional.", STR_ARG(name));
			break;
		}
		default: {
			report_warning(entry->node,
			               "Unused symbol '" STR_FMT "'. Use blank identifier '_' if it's "
			               "intentional, or mark the symbol as '#maybe_unused'. If it's used only "
			               "in some conditional or generated code.",
			               STR_ARG(name));
		}
		}
	}
}

void analyze_report_skipped(struct context *ctx) {
	for (u32 i = 0; i < tbl_len(ctx->analyze->skipped_instructions); ++i) {
		struct mir_instr *instr = ctx->analyze->skipped_instructions[i].hash;
		switch (instr->kind) {
		case MIR_INSTR_COMPOUND:
			report_error(INVALID_TYPE, instr->node, INVALID_COMPOUND_TYPE_INFER_MESSAGE);
			break;
		case MIR_INSTR_DECL_REF:
			report_error(INVALID_TYPE, instr->node, INVALID_ENUM_TYPE_INFER_MESSAGE);
			break;
		default:
			blog("Skip: %llu", instr->id);
			break;
		}
	}
}

struct mir_var *testing_gen_meta(struct context *ctx) {
	const s32 len = ctx->assembly->testing.expected_test_count;
	if (len == 0) return NULL;
	if (ctx->assembly->testing.meta_var) return ctx->assembly->testing.meta_var;
	struct mir_type *type = create_type_array(ctx, NULL, ctx->builtin_types->t_TestCase, len);
	struct mir_var  *var  = create_var_impl(ctx,
                                          &(create_var_impl_args_t){
	                                            .name        = IMPL_TESTCASES_TMP,
	                                            .alloc_type  = type,
	                                            .is_global   = true,
	                                            .is_comptime = true,
                                          });
	vm_alloc_global(ctx->vm, ctx->assembly, var);
	ctx->assembly->testing.meta_var = var;
	return var;
}

inline void testing_add_test_case(struct context *ctx, struct mir_fn *fn) {
	struct mir_var *var = testing_gen_meta(ctx);
	bassert(var);
	bassert(var->value.data);

	arrput(ctx->assembly->testing.cases, fn);
	const usize i = arrlenu(ctx->assembly->testing.cases) - 1;

	vm_stack_ptr_t   var_ptr  = vm_read_var(ctx->vm, var);
	struct mir_type *var_type = var->value.type;
	bassert(var_type->kind == MIR_TYPE_ARRAY);
	struct mir_type *elem_type = var_type->data.array.elem_type;
	const ptrdiff_t  offset    = vm_get_array_elem_offset(var_type, (u32)i);

	struct mir_type *func_type = mir_get_struct_elem_type(elem_type, 0);
	struct mir_type *name_type = mir_get_struct_elem_type(elem_type, 1);
	struct mir_type *file_type = mir_get_struct_elem_type(elem_type, 2);
	struct mir_type *line_type = mir_get_struct_elem_type(elem_type, 3);

	vm_stack_ptr_t func_ptr = vm_get_struct_elem_ptr(ctx->assembly, elem_type, var_ptr + offset, 0);
	vm_stack_ptr_t name_ptr = vm_get_struct_elem_ptr(ctx->assembly, elem_type, var_ptr + offset, 1);
	vm_stack_ptr_t file_ptr = vm_get_struct_elem_ptr(ctx->assembly, elem_type, var_ptr + offset, 2);
	vm_stack_ptr_t line_ptr = vm_get_struct_elem_ptr(ctx->assembly, elem_type, var_ptr + offset, 3);

	bassert(fn->id);

	const str_t filename = fn->decl_node ? fn->decl_node->location->unit->filename : cstr("UNKNOWN");
	const s32   line     = fn->decl_node ? fn->decl_node->location->line : 0;

	vm_write_ptr(func_type, func_ptr, (vm_stack_ptr_t)fn);
	vm_write_string(ctx->vm, name_type, name_ptr, fn->id->str);
	vm_write_string(ctx->vm, file_type, file_ptr, filename);
	vm_write_int(line_type, line_ptr, line);
}

// Top-level rtti generation.
inline struct mir_var *rtti_gen(struct context *ctx, struct mir_type *type) {
	struct mir_var *tmp     = _rtti_gen(ctx, type);
	mir_rttis_t    *pending = &ctx->analyze->incomplete_rtti;
	while (sarrlenu(pending)) {
		struct mir_rtti_incomplete incomplete = sarrpop(pending);
		rtti_satisfy_incomplete(ctx, &incomplete);
	}
	sarrclear(pending);
	return tmp;
}

void rtti_satisfy_incomplete(struct context *ctx, struct mir_rtti_incomplete *incomplete) {
	struct mir_type *type     = incomplete->type;
	struct mir_var  *rtti_var = incomplete->var;

	bassert(type->kind == MIR_TYPE_PTR);
	rtti_gen_ptr(ctx, type, rtti_var);
}

struct mir_var *get_rtti_no_lock(struct assembly *assembly, struct mir_type *type) {
	bassert(type);
	const s32 i = tbl_lookup_index(assembly->mir.rtti_table, (u64)type);
	if (i < 0) return NULL;
	struct mir_var *result = assembly->mir.rtti_table[i].value;
	bassert(result);
	return result;
}

struct mir_var *_rtti_gen(struct context *ctx, struct mir_type *type) {
	bassert(type);
	struct mir_var *rtti_var = mir_get_rtti(ctx->assembly, type);
	if (rtti_var) return rtti_var;

	switch (type->kind) {
	case MIR_TYPE_INT:
		rtti_var = rtti_gen_integer(ctx, type);
		break;

	case MIR_TYPE_ENUM:
		rtti_var = rtti_gen_enum(ctx, type);
		break;

	case MIR_TYPE_REAL:
		rtti_var = rtti_gen_real(ctx, type);
		break;

	case MIR_TYPE_BOOL:
		rtti_var = rtti_gen_empty(ctx, type, ctx->builtin_types->t_TypeInfoBool);
		break;

	case MIR_TYPE_TYPE:
		rtti_var = rtti_gen_empty(ctx, type, ctx->builtin_types->t_TypeInfoType);
		break;

	case MIR_TYPE_VOID:
		rtti_var = rtti_gen_empty(ctx, type, ctx->builtin_types->t_TypeInfoVoid);
		break;

	case MIR_TYPE_NULL:
		rtti_var = rtti_gen_empty(ctx, type, ctx->builtin_types->t_TypeInfoNull);
		break;

	case MIR_TYPE_STRING:
		rtti_var = rtti_gen_empty(ctx, type, ctx->builtin_types->t_TypeInfoString);
		break;

	case MIR_TYPE_PTR:
		// We generate dummy pointer RTTI when incomplete is enabled and complete
		// this in second pass to prove endless looping.
		rtti_var = rtti_gen_ptr(ctx, ctx->builtin_types->t_u8_ptr, NULL);
		sarrput(&ctx->analyze->incomplete_rtti, ((struct mir_rtti_incomplete){.var = rtti_var, .type = type}));
		break;

	case MIR_TYPE_ARRAY:
		rtti_var = rtti_gen_array(ctx, type);
		break;

	case MIR_TYPE_DYNARR:
	case MIR_TYPE_SLICE:
	case MIR_TYPE_VARGS:
	case MIR_TYPE_STRUCT:
		rtti_var = rtti_gen_struct(ctx, type);
		break;

	case MIR_TYPE_FN:
		rtti_var = rtti_gen_fn(ctx, type);
		break;

	case MIR_TYPE_FN_GROUP:
		rtti_var = rtti_gen_fn_group(ctx, type);
		break;

	default: {
		str_buf_t type_name = mir_type2str(type, /* prefer_name */ true);
		babort("missing RTTI generation for type '%s'", str_buf_to_c(type_name));
	}
	}

	bassert(rtti_var);
	bassert(type->id.hash && "Invalid type hash!");

	spl_lock(&ctx->mir->rtti_table_lock);
	bassert(get_rtti_no_lock(ctx->assembly, type) == NULL && "RTTI variable already added for the type!");
	struct rtti_table_entry entry = (struct rtti_table_entry){
	    .hash  = (u64)type,
	    .value = rtti_var,
	};
	tbl_insert(ctx->mir->rtti_table, entry);
	spl_unlock(&ctx->mir->rtti_table_lock);

	batomic_fetch_add_s32(&ctx->assembly->stats.type_info_generated, 1);

	return rtti_var;
}

inline struct mir_var *rtti_create_and_alloc_var(struct context *ctx, struct mir_type *type) {
	struct mir_var *var = create_var_impl(ctx,
	                                      &(create_var_impl_args_t){
	                                          .name        = IMPL_RTTI_ENTRY,
	                                          .alloc_type  = type,
	                                          .is_global   = true,
	                                          .is_comptime = true,
	                                      });

	vm_alloc_global(ctx->vm, ctx->assembly, var);
	return var;
}

static inline void rtti_gen_base(struct context *ctx, vm_stack_ptr_t dest, u8 kind, usize size_bytes, s8 alignment) {
	struct mir_type *rtti_type      = ctx->builtin_types->t_TypeInfo;
	struct mir_type *dest_kind_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_kind      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);

	struct mir_type *dest_size_bytes_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_size_bytes      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	struct mir_type *dest_alignment_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_alignment      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);

	vm_write_int(dest_kind_type, dest_kind, (u64)kind);
	vm_write_int(dest_size_bytes_type, dest_size_bytes, (u64)size_bytes);
	vm_write_int(dest_alignment_type, dest_alignment, (u64)alignment);
}

struct mir_var *rtti_gen_integer(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoInt;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	struct mir_type *dest_bit_count_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_bit_count      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	struct mir_type *dest_is_signed_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_is_signed      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);

	vm_write_int(dest_bit_count_type, dest_bit_count, (u64)type->data.integer.bitcount);
	vm_write_int(dest_is_signed_type, dest_is_signed, (u64)type->data.integer.is_signed);

	return rtti_var;
}

struct mir_var *rtti_gen_real(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoReal;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	struct mir_type *dest_bit_count_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_bit_count      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	vm_write_int(dest_bit_count_type, dest_bit_count, (u64)type->data.real.bitcount);
	return rtti_var;
}

struct mir_var *rtti_gen_ptr(struct context *ctx, struct mir_type *type, struct mir_var *incomplete) {
	struct mir_var *rtti_var = incomplete ? incomplete : rtti_create_and_alloc_var(ctx, ctx->builtin_types->t_TypeInfoPtr);

	vm_stack_ptr_t dest = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	struct mir_type *dest_pointee_type = mir_get_struct_elem_type(ctx->builtin_types->t_TypeInfoPtr, 1);
	vm_stack_ptr_t   dest_pointee      = vm_get_struct_elem_ptr(ctx->assembly, ctx->builtin_types->t_TypeInfoPtr, dest, 1);

	struct mir_var *pointee = _rtti_gen(ctx, type->data.ptr.expr);
	vm_write_ptr(dest_pointee_type, dest_pointee, vm_read_var(ctx->vm, pointee));

	return rtti_var;
}

struct mir_var *rtti_gen_array(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoArray;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	// name
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	const str_t      name           = type->user_id ? type->user_id->str : type->id.str;

	vm_write_string(ctx->vm, dest_name_type, dest_name, name);

	// elem_type
	struct mir_type *dest_elem_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_elem      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);

	struct mir_var *elem = _rtti_gen(ctx, type->data.array.elem_type);
	vm_write_ptr(dest_elem_type, dest_elem, vm_read_var(ctx->vm, elem));

	// len
	struct mir_type *dest_len_type = mir_get_struct_elem_type(rtti_type, 3);
	vm_stack_ptr_t   dest_len      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 3);

	vm_write_int(dest_len_type, dest_len, (u64)type->data.array.len);

	return rtti_var;
}

struct mir_var *rtti_gen_empty(struct context *ctx, struct mir_type *type, struct mir_type *rtti_type) {
	struct mir_var *rtti_var = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t  dest     = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);
	return rtti_var;
}

void rtti_gen_enum_variant(struct context *ctx, vm_stack_ptr_t dest, struct mir_variant *variant) {
	struct mir_type *rtti_type      = ctx->builtin_types->t_TypeInfoEnumVariant;
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);

	struct mir_type *dest_value_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_value      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	bassert(variant->value_type);
	bassert(variant->value_type->kind == MIR_TYPE_ENUM);
	struct mir_type *base_enum_type = variant->value_type->data.enm.base_type;

	vm_write_string(ctx->vm, dest_name_type, dest_name, variant->id->str);
	if (mir_type_cmp(dest_value_type, base_enum_type)) {
		vm_write_int(dest_value_type, dest_value, variant->value);
	} else {
		vm_do_cast(dest_value, (vm_stack_ptr_t)&variant->value, dest_value_type, base_enum_type, MIR_CAST_SEXT);
	}
}

vm_stack_ptr_t rtti_gen_enum_variants_array(struct context *ctx, mir_variants_t *variants) {
	struct mir_type *rtti_type    = ctx->builtin_types->t_TypeInfoEnumVariant;
	struct mir_type *arr_tmp_type = create_type_array(ctx, NULL, rtti_type, sarrlen(variants));
	vm_stack_ptr_t   dest_arr_tmp = vm_alloc_raw(ctx->vm, ctx->assembly, arr_tmp_type);
	for (usize i = 0; i < sarrlenu(variants); ++i) {
		struct mir_variant *it                = sarrpeek(variants, i);
		vm_stack_ptr_t      dest_arr_tmp_elem = vm_get_array_elem_ptr(arr_tmp_type, dest_arr_tmp, (u32)i);
		rtti_gen_enum_variant(ctx, dest_arr_tmp_elem, it);
	}
	return dest_arr_tmp;
}

void rtti_gen_enum_variants_slice(struct context *ctx, vm_stack_ptr_t dest, mir_variants_t *variants) {
	struct mir_type *rtti_type     = ctx->builtin_types->t_TypeInfoEnumVariants_slice;
	struct mir_type *dest_len_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_len      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);
	struct mir_type *dest_ptr_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_ptr      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	vm_stack_ptr_t   variants_ptr  = rtti_gen_enum_variants_array(ctx, variants);
	vm_write_int(dest_len_type, dest_len, sarrlenu(variants));
	vm_write_ptr(dest_ptr_type, dest_ptr, variants_ptr);
}

struct mir_var *rtti_gen_enum(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoEnum;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	// name
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	const str_t      name           = type->user_id ? type->user_id->str : type->id.str;
	vm_write_string(ctx->vm, dest_name_type, dest_name, name);

	// base_type
	struct mir_type *dest_base_type_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_base_type      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);
	struct mir_var  *base_type           = _rtti_gen(ctx, type->data.enm.base_type);
	vm_write_ptr(dest_base_type_type, dest_base_type, vm_read_var(ctx->vm, base_type));

	// variants
	vm_stack_ptr_t dest_variants = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 3);
	rtti_gen_enum_variants_slice(ctx, dest_variants, type->data.enm.variants);

	// is_flags
	struct mir_type *dest_is_flags_type = mir_get_struct_elem_type(rtti_type, 4);
	vm_stack_ptr_t   dest_is_flags      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 4);
	vm_write_int(dest_is_flags_type, dest_is_flags, (u64)type->data.enm.is_flags);

	return rtti_var;
}

void rtti_gen_struct_member(struct context *ctx, vm_stack_ptr_t dest, struct mir_member *member) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoStructMember;

	// name
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);
	vm_write_string(ctx->vm, dest_name_type, dest_name, member->id->str);

	// base_type
	struct mir_type *dest_base_type_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_base_type      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	struct mir_var  *base_type           = _rtti_gen(ctx, member->type);
	vm_write_ptr(dest_base_type_type, dest_base_type, vm_read_var(ctx->vm, base_type));

	// offset_bytes
	struct mir_type *dest_offset_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_offset      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);
	vm_write_int(dest_offset_type, dest_offset, (u64)member->offset_bytes);

	// index
	struct mir_type *dest_index_type = mir_get_struct_elem_type(rtti_type, 3);
	vm_stack_ptr_t   dest_index      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 3);
	vm_write_int(dest_index_type, dest_index, (u64)member->index);

	// tag
	struct mir_type *dest_tags_type = mir_get_struct_elem_type(rtti_type, 4);
	vm_stack_ptr_t   dest_tags      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 4);
	vm_write_int(dest_tags_type, dest_tags, member->tag);

	// is_base
	struct mir_type *dest_is_base_type = mir_get_struct_elem_type(rtti_type, 5);
	vm_stack_ptr_t   dest_is_base      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 5);
	vm_write_int(dest_is_base_type, dest_is_base, (u64)member->is_base);
}

vm_stack_ptr_t rtti_gen_struct_members_array(struct context *ctx, mir_members_t *members) {
	struct mir_type *rtti_type    = ctx->builtin_types->t_TypeInfoStructMember;
	struct mir_type *arr_tmp_type = create_type_array(ctx, NULL, rtti_type, sarrlen(members));
	vm_stack_ptr_t   dest_arr_tmp = vm_alloc_raw(ctx->vm, ctx->assembly, arr_tmp_type);
	for (usize i = 0; i < sarrlenu(members); ++i) {
		struct mir_member *it                = sarrpeek(members, i);
		vm_stack_ptr_t     dest_arr_tmp_elem = vm_get_array_elem_ptr(arr_tmp_type, dest_arr_tmp, (u32)i);
		rtti_gen_struct_member(ctx, dest_arr_tmp_elem, it);
	}
	return dest_arr_tmp;
}

void rtti_gen_struct_members_slice(struct context *ctx, vm_stack_ptr_t dest, mir_members_t *members) {
	struct mir_type *rtti_type     = ctx->builtin_types->t_TypeInfoStructMembers_slice;
	struct mir_type *dest_len_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_len      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);

	struct mir_type *dest_ptr_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_ptr      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	vm_stack_ptr_t members_ptr = rtti_gen_struct_members_array(ctx, members);

	vm_write_int(dest_len_type, dest_len, sarrlenu(members));
	vm_write_ptr(dest_ptr_type, dest_ptr, members_ptr);
}

struct mir_var *rtti_gen_struct(struct context *ctx, struct mir_type *type) {
	bassert(!is_incomplete_struct_type(type) && "Attempt to generate RTTI for incomplete struct type!");
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoStruct;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, MIR_TYPE_STRUCT, type->store_size_bytes, type->alignment);

	// name
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	const str_t      name           = type->user_id ? type->user_id->str : type->id.str;
	vm_write_string(ctx->vm, dest_name_type, dest_name, name);

	// members
	vm_stack_ptr_t dest_members = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);
	rtti_gen_struct_members_slice(ctx, dest_members, type->data.strct.members);

	// is_slice
	struct mir_type *dest_is_slice_type = mir_get_struct_elem_type(rtti_type, 3);
	vm_stack_ptr_t   dest_is_slice      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 3);
	const bool       is_slice           = type->kind == MIR_TYPE_SLICE || type->kind == MIR_TYPE_VARGS;
	vm_write_int(dest_is_slice_type, dest_is_slice, (u64)is_slice);

	// is_union
	struct mir_type *dest_is_union_type = mir_get_struct_elem_type(rtti_type, 4);
	vm_stack_ptr_t   dest_is_union      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 4);
	vm_write_int(dest_is_union_type, dest_is_union, (u64)type->data.strct.is_union);

	// is_dynamic_array
	struct mir_type *dest_is_da_type = mir_get_struct_elem_type(rtti_type, 5);
	vm_stack_ptr_t   dest_is_da      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 5);
	const bool       is_da           = type->kind == MIR_TYPE_DYNARR;
	vm_write_int(dest_is_da_type, dest_is_da, (u64)is_da);

	return rtti_var;
}

void rtti_gen_fn_arg(struct context *ctx, vm_stack_ptr_t dest, struct mir_arg *arg) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoFnArg;

	// name
	struct mir_type *dest_name_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_name      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);
	const str_t      arg_name       = arg->id ? arg->id->str : str_empty;
	vm_write_string(ctx->vm, dest_name_type, dest_name, arg_name);

	// base_type
	struct mir_type *dest_base_type_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_base_type      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	struct mir_var  *base_type           = _rtti_gen(ctx, arg->type);
	vm_write_ptr(dest_base_type_type, dest_base_type, base_type->value.data);
}

vm_stack_ptr_t rtti_gen_fn_args_array(struct context *ctx, mir_args_t *args) {
	struct mir_type *rtti_type    = ctx->builtin_types->t_TypeInfoFnArg;
	struct mir_type *arr_tmp_type = create_type_array(ctx, NULL, rtti_type, (s64)sarrlenu(args));

	vm_stack_ptr_t dest_arr_tmp = vm_alloc_raw(ctx->vm, ctx->assembly, arr_tmp_type);

	for (usize i = 0; i < sarrlenu(args); ++i) {
		struct mir_arg *it                = sarrpeek(args, i);
		vm_stack_ptr_t  dest_arr_tmp_elem = vm_get_array_elem_ptr(arr_tmp_type, dest_arr_tmp, (u32)i);
		rtti_gen_fn_arg(ctx, dest_arr_tmp_elem, it);
	}

	return dest_arr_tmp;
}

vm_stack_ptr_t rtti_gen_fns_array(struct context *ctx, mir_types_t *fns) {
	struct mir_type *rtti_type    = ctx->builtin_types->t_TypeInfoFn_ptr;
	struct mir_type *arr_tmp_type = create_type_array(ctx, NULL, rtti_type, sarrlen(fns));
	vm_stack_ptr_t   dest_arr_tmp = vm_alloc_raw(ctx->vm, ctx->assembly, arr_tmp_type);
	for (usize i = 0; i < sarrlenu(fns); ++i) {
		struct mir_type *it                = sarrpeek(fns, i);
		vm_stack_ptr_t   dest_arr_tmp_elem = vm_get_array_elem_ptr(arr_tmp_type, dest_arr_tmp, (u32)i);
		struct mir_var  *fn                = _rtti_gen(ctx, it);
		vm_write_ptr(rtti_type, dest_arr_tmp_elem, vm_read_var(ctx->vm, fn));
	}
	return dest_arr_tmp;
}

void rtti_gen_fn_args_slice(struct context *ctx, vm_stack_ptr_t dest, mir_args_t *args) {
	struct mir_type *rtti_type     = ctx->builtin_types->t_TypeInfoFnArgs_slice;
	struct mir_type *dest_len_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_len      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);

	struct mir_type *dest_ptr_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_ptr      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	const usize    argc     = sarrlenu(args);
	vm_stack_ptr_t args_ptr = argc ? rtti_gen_fn_args_array(ctx, args) : NULL;

	vm_write_int(dest_len_type, dest_len, argc);
	vm_write_ptr(dest_ptr_type, dest_ptr, args_ptr);
}

void rtti_gen_fn_slice(struct context *ctx, vm_stack_ptr_t dest, mir_types_t *fns) {
	struct mir_type *rtti_type     = ctx->builtin_types->t_TypeInfoFn_ptr_slice;
	struct mir_type *dest_len_type = mir_get_struct_elem_type(rtti_type, 0);
	vm_stack_ptr_t   dest_len      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 0);

	struct mir_type *dest_ptr_type = mir_get_struct_elem_type(rtti_type, 1);
	vm_stack_ptr_t   dest_ptr      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);

	const usize    fnc     = sarrlenu(fns);
	vm_stack_ptr_t fns_ptr = fnc ? fns_ptr = rtti_gen_fns_array(ctx, fns) : NULL;

	vm_write_int(dest_len_type, dest_len, fnc);
	vm_write_ptr(dest_ptr_type, dest_ptr, fns_ptr);
}

struct mir_var *rtti_gen_fn(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoFn;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	// args
	vm_stack_ptr_t dest_args = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	rtti_gen_fn_args_slice(ctx, dest_args, type->data.fn.args);

	// ret_type
	struct mir_type *dest_ret_type_type = mir_get_struct_elem_type(rtti_type, 2);
	vm_stack_ptr_t   dest_ret_type      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 2);
	struct mir_var  *ret_type           = _rtti_gen(ctx, type->data.fn.ret_type);
	vm_write_ptr(dest_ret_type_type, dest_ret_type, ret_type->value.data);

	// is_vargs
	struct mir_type *dest_is_vargs_type = mir_get_struct_elem_type(rtti_type, 3);
	vm_stack_ptr_t   dest_is_vargs      = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 3);
	const bool       is_vargs           = type->data.fn.is_vargs;
	vm_write_int(dest_is_vargs_type, dest_is_vargs, (u64)is_vargs);

	return rtti_var;
}

struct mir_var *rtti_gen_fn_group(struct context *ctx, struct mir_type *type) {
	struct mir_type *rtti_type = ctx->builtin_types->t_TypeInfoFnGroup;
	struct mir_var  *rtti_var  = rtti_create_and_alloc_var(ctx, rtti_type);
	vm_stack_ptr_t   dest      = vm_read_var(ctx->vm, rtti_var);
	rtti_gen_base(ctx, dest, type->kind, type->store_size_bytes, type->alignment);

	// variants
	vm_stack_ptr_t dest_args = vm_get_struct_elem_ptr(ctx->assembly, rtti_type, dest, 1);
	rtti_gen_fn_slice(ctx, dest_args, type->data.fn_group.variants);

	return rtti_var;
}

void ast_ublock(struct context *ctx, struct ast *ublock) {
	for (usize i = 0; i < arrlenu(ublock->data.ublock.nodes); ++i) {
		ast(ctx, ublock->data.ublock.nodes[i]);
	}
}

void ast_block(struct context *ctx, struct ast *ast_block) {
	struct scope *block_scope = NULL;
	for (usize i = 0; i < sarrlenu(ast_block->data.block.nodes); ++i) {
		struct ast *tmp = sarrpeek(ast_block->data.block.nodes, i);
		ast(ctx, tmp);

		if (!block_scope) block_scope = tmp->owner_scope;
	}

	if (ast_block->data.block.has_return || is_current_block_terminated(ctx)) return;
	if (!block_scope) {
		bassert(sarrlenu(ast_block->data.block.nodes) == 0);
		return; // Block is empty, thus we have nothing to defer.
	}

	// @Note 2026-01-26: Handle situation when explicit lexical block was introduced by user.
	append_instr_defer_insert(ctx, ast_block, block_scope);
}

void ast_unreachable(struct context *ctx, struct ast *unr) {
	append_instr_unreachable(ctx, unr);
}

void ast_debugbreak(struct context *ctx, struct ast *debug_break) {
	append_instr_debugbreak(ctx, debug_break);
}

struct mir_instr *ast_stmt_if(struct context *ctx, struct ast *stmt_if) {
	struct ast *ast_condition = stmt_if->data.stmt_if.test;
	struct ast *ast_then      = stmt_if->data.stmt_if.true_stmt;
	struct ast *ast_else      = stmt_if->data.stmt_if.false_stmt;
	bassert(ast_condition && ast_then);

	struct mir_instr *cond      = ast(ctx, ast_condition);
	const bool        is_static = stmt_if->data.stmt_if.is_static;

	if (is_static) {
		return append_instr_cond_insert(ctx, stmt_if, cond, ast_then, ast_else);
	}

	struct mir_instr_phi *ternary_phi = NULL;
	if (stmt_if->data.stmt_if.is_expression) {
		ternary_phi = (struct mir_instr_phi *)create_instr_phi(ctx, stmt_if);
	}

	struct mir_instr_block *root_block      = ast_current_block(ctx);
	struct mir_instr_block *then_block      = NULL;
	struct mir_instr_block *else_block      = NULL;
	struct mir_instr_block *continue_block  = NULL;
	struct mir_instr_block *last_then_block = NULL;
	struct mir_instr_block *last_else_block = NULL;

	const bool is_unreachable = root_block->is_unreachable;

	struct mir_fn *fn = ast_current_fn(ctx);
	bassert(fn);

	{ // then block
		then_block = append_block(ctx, ast_then, fn, cstr("if_then"), is_unreachable);
		set_current_block(ctx, then_block);
		struct mir_instr *maybe_then_expression = ast(ctx, ast_then);
		last_then_block                         = ast_current_block(ctx);

		if (ternary_phi) {
			if (!maybe_then_expression) {
				report_error(EXPECTED_EXPR, ast_then, "Expected expression.");
			} else {
				add_phi_income(ternary_phi, maybe_then_expression, last_then_block);
			}
		}
	}

	if (ast_else) { // else block
		else_block = append_block(ctx, ast_else, fn, cstr("if_else"), is_unreachable);
		set_current_block(ctx, else_block);
		struct mir_instr *maybe_else_expression = ast(ctx, ast_else);
		last_else_block                         = ast_current_block(ctx);

		if (ternary_phi) {
			if (!maybe_else_expression) {
				report_error(EXPECTED_EXPR, ast_then, "Expected expression.");
			} else {
				add_phi_income(ternary_phi, maybe_else_expression, last_else_block);
			}
		}
	}

	// continue block
	continue_block = append_block(ctx, stmt_if, fn, cstr("if_continue"), is_unreachable);

	bassert(root_block && then_block);
	set_current_block(ctx, root_block);
	struct mir_instr *br = append_instr_cond_br(ctx, stmt_if, cond, then_block, else_block ? else_block : continue_block, is_static);
	if (ternary_phi) ternary_phi->origin_br = br;

	// Terminate all previous blocks
	if (!is_block_terminated(last_then_block)) {
		set_current_block(ctx, last_then_block);
		append_instr_br(ctx, get_last_instruction_node(last_then_block), continue_block);
	}

	if (last_else_block && !is_block_terminated(last_else_block)) {
		set_current_block(ctx, last_else_block);
		append_instr_br(ctx, get_last_instruction_node(last_else_block), continue_block);
	}

	set_current_block(ctx, continue_block);
	if (!ternary_phi) return NULL;

	append_current_block(ctx, &ternary_phi->base);
	return &ternary_phi->base;
}

void ast_stmt_loop(struct context *ctx, struct ast *loop) {
	struct ast *ast_block     = loop->data.stmt_loop.block;
	struct ast *ast_condition = loop->data.stmt_loop.condition;
	struct ast *ast_increment = loop->data.stmt_loop.increment;
	struct ast *ast_init      = loop->data.stmt_loop.init;
	bassert(ast_block);

	struct mir_fn *fn = ast_current_fn(ctx);
	bassert(fn);

	struct mir_instr_block *root_block     = ast_current_block(ctx);
	const bool              is_unreachable = root_block->is_unreachable;

	// prepare all blocks
	struct mir_instr_block *tmp_block           = NULL;
	struct mir_instr_block *increment_block     = ast_increment ? append_block(ctx, NULL, fn, cstr("loop_increment"), is_unreachable) : NULL;
	struct mir_instr_block *decide_block        = append_block(ctx, NULL, fn, cstr("loop_decide"), is_unreachable);
	struct mir_instr_block *body_block          = append_block(ctx, NULL, fn, cstr("loop_body"), is_unreachable);
	struct mir_instr_block *continue_block      = append_block(ctx, NULL, fn, cstr("loop_continue"), is_unreachable);
	struct mir_instr_block *prev_break_block    = ctx->codegen->break_block;
	struct mir_instr_block *prev_continue_block = ctx->codegen->continue_block;
	struct scope           *prev_loop_scope     = ctx->codegen->current_loop_scope;

	// Update state.
	ctx->codegen->break_block        = continue_block;
	ctx->codegen->continue_block     = ast_increment ? increment_block : decide_block;
	ctx->codegen->current_loop_scope = ast_block->owner_scope;

	// generate initialization if there is one
	if (ast_init) ast(ctx, ast_init);

	// decide block
	append_instr_br(ctx, ast_condition, decide_block);
	set_current_block(ctx, decide_block);
	struct mir_instr *condition = ast_condition ? ast(ctx, ast_condition) : append_instr_const_bool(ctx, NULL, true);
	append_instr_cond_br(ctx, ast_condition, condition, body_block, continue_block, false);

	// loop body
	set_current_block(ctx, body_block);
	ast(ctx, ast_block);
	tmp_block = ast_current_block(ctx);
	if (!is_block_terminated(tmp_block)) {
		append_instr_br(ctx, ast_block, ast_increment ? increment_block : decide_block);
	}

	// increment if there is one
	if (ast_increment) {
		set_current_block(ctx, increment_block);
		ast(ctx, ast_increment);
		append_instr_br(ctx, ast_increment, decide_block);
	}

	// Restore state
	ctx->codegen->current_loop_scope = prev_loop_scope;
	ctx->codegen->break_block        = prev_break_block;
	ctx->codegen->continue_block     = prev_continue_block;
	set_current_block(ctx, continue_block);
}

void ast_stmt_break(struct context *ctx, struct ast *br) {
	bassert(ctx->codegen->break_block && "Break statement outside the loop.");

	struct scope *loop_scope = ctx->codegen->current_loop_scope;
	bassert(loop_scope);

	append_instr_defer_insert(ctx, br, loop_scope);
	append_instr_br(ctx, br, ctx->codegen->break_block);
}

void ast_stmt_continue(struct context *ctx, struct ast *cont) {
	bassert(ctx->codegen->continue_block && "Continue statement outside the loop.");

	struct scope *loop_scope = ctx->codegen->current_loop_scope;
	bassert(loop_scope);

	append_instr_defer_insert(ctx, cont, loop_scope);
	append_instr_br(ctx, cont, ctx->codegen->continue_block);
}

void ast_stmt_switch(struct context *ctx, struct ast *stmt_switch) {
	ast_nodes_t *ast_cases = stmt_switch->data.stmt_switch.cases;
	bassert(ast_cases);

	mir_switch_cases_t *cases = arena_alloc(ctx->small_array_arena);

	struct mir_fn *fn = ast_current_fn(ctx);
	bassert(fn);

	struct mir_instr_block *root_block     = ast_current_block(ctx);
	const bool              is_unreachable = root_block->is_unreachable;

	struct mir_instr_block *cont_block           = append_block(ctx, NULL, fn, cstr("switch_continue"), is_unreachable);
	struct mir_instr_block *default_block        = cont_block;
	bool                    user_defined_default = false;

	for (usize i = sarrlenu(ast_cases); i-- > 0;) {
		struct ast *ast_case   = sarrpeek(ast_cases, i);
		const bool  is_default = ast_case->data.stmt_case.is_default;

		struct mir_instr_block *case_block = NULL;

		if (ast_case->data.stmt_case.block) {
			case_block                 = append_block(ctx, NULL, fn, is_default ? cstr("switch_default") : cstr("switch_case"), is_unreachable);
			case_block->is_unreachable = is_unreachable;

			set_current_block(ctx, case_block);
			ast(ctx, ast_case->data.stmt_case.block);

			struct mir_instr_block *curr_block = ast_current_block(ctx);
			if (!is_block_terminated(curr_block)) {
				struct mir_instr *last_instr = curr_block->last_instr;
				struct ast       *node       = last_instr ? last_instr->node : ast_case;
				append_instr_br(ctx, node, cont_block);
			}
		} else {
			// Handle empty cases.
			case_block = cont_block;
		}

		if (is_default) {
			default_block        = case_block;
			user_defined_default = true;
			continue;
		}

		ast_nodes_t *ast_exprs = ast_case->data.stmt_case.exprs;

		for (usize i2 = sarrlenu(ast_exprs); i2-- > 0;) {
			struct ast *ast_expr = sarrpeek(ast_exprs, i2);

			set_current_block(ctx, root_block);
			struct mir_switch_case c = {.on_value = ast(ctx, ast_expr), .block = case_block};
			sarrput(cases, c);
		}
	}

	// Generate instructions for switch value and create switch itself.
	set_current_block(ctx, root_block);
	struct mir_instr *value = ast(ctx, stmt_switch->data.stmt_switch.expr);
	append_instr_switch(ctx, stmt_switch, value, default_block, user_defined_default, cases);
	set_current_block(ctx, cont_block);
}

void ast_stmt_using(struct context *ctx, struct ast *using) {
	struct ast *ast_scope = using->data.stmt_using.scope_expr;
	bassert(ast_scope);
	append_instr_using(ctx, using, using->owner_scope, ast(ctx, ast_scope));
}

static inline void ast_append_compound_assignment_operation(struct context *ctx, struct ast *assign, enum binop_kind op) {
	struct ast *ast_lhs = assign->data.stmt_assign.lhs;
	struct ast *ast_rhs = assign->data.stmt_assign.rhs;

	bassert(ast_lhs->kind == AST_LIST);
	bassert(sarrlen(&ast_lhs->data.list.items) == 1);
	ast_lhs = sarrpeek(&ast_lhs->data.list.items, 0);

	struct mir_instr *rhs = ast(ctx, ast_rhs);
	struct mir_instr *lhs = ast(ctx, ast_lhs);
	struct mir_instr *tmp = append_instr_binop(ctx, assign, lhs, rhs, op);
	lhs                   = ast(ctx, ast_lhs);

	append_instr_store(ctx, assign, tmp, lhs);
}

void ast_stmt_assign(struct context *ctx, struct ast *assign) {
	bassert(assign->data.stmt_assign.lhs && assign->data.stmt_assign.rhs);
	switch (assign->data.stmt_assign.kind) {
	case ASSIGN: {
		struct ast *ast_lhs = assign->data.stmt_assign.lhs;
		struct ast *ast_rhs = assign->data.stmt_assign.rhs;

		bassert(ast_lhs->kind == AST_LIST);

		ast_nodes_small_t *lhs_exprs = &ast_lhs->data.list.items;
		bassert(sarrlen(lhs_exprs) > 0);
		const bool use_unroll = ast_rhs->kind == AST_EXPR_CALL || ast_rhs->kind == AST_EXPR_CATCH || sarrlen(lhs_exprs) > 1;

		u32 ignored_num = 0;

		// Generate rhs.
		struct mir_instr *rhs = ast(ctx, ast_rhs);

		for (u32 index = 0; index < sarrlenu(lhs_exprs); ++index) {
			ast_lhs = sarrpeek(lhs_exprs, index);

			struct ast *ident = ast_lhs->kind == AST_REF ? ast_lhs->data.ref.ident : NULL;
			if (ident && is_ignored_id(&ident->data.ident.id)) {
				++ignored_num;
				continue;
			}

			struct mir_instr *current_rhs = rhs;
			if (use_unroll) {
				current_rhs = append_instr_unroll(ctx, ast_lhs, current_rhs, index, true);
			}

			struct mir_instr *lhs = ast(ctx, ast_lhs);

			// In case right hand side expression is compound initializer, we don't need
			// temp storage for it, we can just copy compound content directly into
			// variable, so we set it here as non-naked.
			set_compound_naked(rhs, false);
			append_instr_store(ctx, assign, current_rhs, lhs);
		}

		if (ignored_num == sarrlenu(lhs_exprs)) {
			report_warning(assign, "All values ignored, assignment might be removed.");
		}

		break;
	}

	case ASSIGN_ADD:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_ADD);
		break;
	case ASSIGN_SUB:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_SUB);
		break;
	case ASSIGN_MUL:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_MUL);
		break;
	case ASSIGN_DIV:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_DIV);
		break;
	case ASSIGN_MOD:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_MOD);
		break;
	case ASSIGN_AND:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_AND);
		break;
	case ASSIGN_OR:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_OR);
		break;
	case ASSIGN_XOR:
		ast_append_compound_assignment_operation(ctx, assign, BINOP_XOR);
		break;
	default:
		babort("Invalid assign operation.");
	}
}

void ast_stmt_return(struct context *ctx, struct ast *ret) {
	// Return statement produce only setup of .ret temporary and break into the exit
	// block of the function.
	ast_nodes_t      *ast_values     = ret->data.stmt_return.exprs;
	const bool        is_multireturn = sarrlenu(ast_values) > 1;
	struct mir_instr *value          = NULL;

	if (is_multireturn) {
		// Generate multi-return compound expression to group all values into single one.
		const usize   valc   = sarrlenu(ast_values);
		mir_instrs_t *values = arena_alloc(ctx->small_array_arena);
		sarrsetlen(values, valc);
		struct ast *ast_value = NULL;
		for (usize i = valc; i-- > 0;) {
			ast_value = sarrpeek(ast_values, i);
			value     = ast(ctx, ast_value);
			bassert(value);
			sarrpeek(values, i) = value;
			set_compound_naked(value, false);
		}
		bassert(ast_value);
		value = append_instr_compound(ctx, ast_value, NULL, values, true);
	} else if (sarrlenu(ast_values) > 0) {
		struct ast *ast_value = sarrpeek(ast_values, 0);
		bassert(ast_value && "Expected at least one return value when return expression array is not NULL.");
		value = ast(ctx, ast_value);
	}

	struct mir_fn *fn = ast_current_fn(ctx);
	if (!is_current_block_terminated(ctx)) {
		bassert(fn);
		if (fn->ret_tmp) {
			if (!value) {
				report_error_after(EXPECTED_EXPR, ret, "Expected return value.");
				return;
			}
			struct mir_instr *ref = append_instr_decl_direct_ref(ctx, NULL, fn->ret_tmp);
			append_instr_store(ctx, ret, value, ref);
		} else if (value) {
			report_error(UNEXPECTED_EXPR, value->node, "Unexpected return value.");
		}
	}

	struct mir_instr_block *exit_block = fn->exit_block;
	bassert(exit_block);
	append_instr_defer_insert(ctx, ret, NULL);
	append_instr_br(ctx, ret, exit_block);
}

struct mir_instr *ast_stmt_defer(struct context *ctx, struct ast *defer) {
	return append_instr_defer(ctx, defer, defer->data.stmt_defer.expr);
}

struct mir_instr *ast_call_loc(struct context *ctx, struct ast *loc) {
	return append_instr_call_loc(ctx, loc);
}

struct mir_instr *ast_tag(struct context *ctx, struct ast *tag) {
	bassert(tag->data.tag.expr);
	return ast(ctx, tag->data.tag.expr);
}

static bool is_array_size_inferred(struct ast *node) {
	if (!node || node->kind != AST_EXPR_TYPE) return false;
	node = node->data.expr_type.type;
	if (!node || node->kind != AST_TYPE_ARR) return false;
	return node->data.type_arr.is_len_inferred_from_compound;
}

struct mir_instr *ast_expr_compound(struct context *ctx, struct ast *cmp) {
	ast_nodes_t      *ast_values = cmp->data.expr_compound.values;
	struct ast       *ast_type   = cmp->data.expr_compound.type;
	struct mir_instr *type       = NULL;

	const usize valc = ast_values ? sarrlenu(ast_values) : 0;

	// Check if type is array type with inferred count of elements [_]T.
	if (is_array_size_inferred(ast_type)) {
		bassert(ast_type->kind == AST_EXPR_TYPE);
		type = ast_type_arr(ctx, ast_type->data.expr_type.type, (s64)valc);
	} else {
		type = ast(ctx, ast_type);
	}

	if (!ast_values) return append_instr_compound(ctx, cmp, type, NULL, false);

	mir_instrs_t *values = arena_alloc(ctx->small_array_arena);
	sarrsetlen(values, valc);
	struct ast       *ast_value;
	struct mir_instr *value;
	// Values must be appended in reverse order.
	for (usize i = valc; i-- > 0;) {
		ast_value = sarrpeek(ast_values, i);
		if (ast_value->kind == AST_STMT_ASSIGN && ast_value->data.stmt_assign.kind == ASSIGN) {
			// In case the compound initializer value is written as <name> = <value> we use compound
			// initializer designator as a placeholder here. This instruction is later replaced
			// during analyze pass when the index of initialized value is found in the type scope.
			// Currently we support only this simple way without any access to sub-members.
			struct ast *ast_designator = ast_value->data.stmt_assign.lhs;
			struct ast *ast_init_value = ast_value->data.stmt_assign.rhs;
			struct ast *ast_id         = NULL;
			// Validate designator
			if (ast_designator->kind != AST_REF) {
				report_error(INVALID_INITIALIZER, ast_designator, "Compound expression designator is expected to be reference to struct member.");
			} else if (ast_designator->data.ref.next) {
				report_error(INVALID_INITIALIZER, ast_designator, "Nested member designator is not supported.");
			} else {
				ast_id = ast_designator->data.ref.ident;
				bassert(ast_id);
			}
			value = ast(ctx, ast_init_value);
			set_compound_naked(value, false);
			value = append_instr_designator(ctx, ast_value, ast_id, value);
		} else {
			value = ast(ctx, ast_value);
			set_compound_naked(value, false);
		}
		bassert(value);
		sarrpeek(values, i) = value;
	}
	return append_instr_compound(ctx, cmp, type, values, false);
}

struct mir_instr *ast_expr_addrof(struct context *ctx, struct ast *addrof) {
	struct mir_instr *src = ast(ctx, addrof->data.expr_addrof.next);
	bassert(src);

	return append_instr_addrof(ctx, addrof, src);
}

struct mir_instr *ast_expr_cast(struct context *ctx, struct ast *cast) {
	const bool  auto_cast = cast->data.expr_cast.auto_cast;
	struct ast *ast_type  = cast->data.expr_cast.type;
	struct ast *ast_next  = cast->data.expr_cast.next;
	bassert(ast_next);

	// INCOMPLETE: const type!!!
	struct mir_instr *type = NULL;
	if (!auto_cast) {
		bassert(ast_type);
		type = ast_create_type_resolver_call(ctx, ast_type);
	}
	struct mir_instr *next = ast(ctx, ast_next);
	return append_instr_cast(ctx, cast, type, next);
}

struct mir_instr *ast_expr_test_cases(struct context *ctx, struct ast *test_cases) {
	return append_instr_test_cases(ctx, test_cases);
}

struct mir_instr *ast_expr_deref(struct context *ctx, struct ast *deref) {
	struct mir_instr *next = ast(ctx, deref->data.expr_deref.next);
	bassert(next);
	struct mir_instr_load *load = (struct mir_instr_load *)append_instr_load(ctx, deref, next, true);
	return &load->base;
}

struct mir_instr *ast_expr_lit_int(struct context *ctx, struct ast *expr) {
	u64 val = expr->data.expr_integer.val;

	struct mir_type *type         = NULL;
	const int        desired_bits = count_bits(val);

	// Here we choose best type for const integer literal: s32, s64 or u64. When u64 is
	// selected, this number cannot be negative.
	if (desired_bits < 32) {
		type = ctx->builtin_types->t_s32;
	} else if (desired_bits < 64) {
		type = ctx->builtin_types->t_s64;
	} else {
		type = ctx->builtin_types->t_u64;
	}

	return append_instr_const_int(ctx, expr, type, val, true);
}

struct mir_instr *ast_expr_lit_float(struct context *ctx, struct ast *expr) {
	return append_instr_const_float(ctx, expr, expr->data.expr_float.val);
}

struct mir_instr *ast_expr_lit_double(struct context *ctx, struct ast *expr) {
	return append_instr_const_double(ctx, expr, expr->data.expr_double.val);
}

struct mir_instr *ast_expr_lit_bool(struct context *ctx, struct ast *expr) {
	return append_instr_const_bool(ctx, expr, expr->data.expr_boolean.val);
}

struct mir_instr *ast_expr_lit_char(struct context *ctx, struct ast *expr) {
	return append_instr_const_char(ctx, expr, (s8)expr->data.expr_character.val);
}

struct mir_instr *ast_expr_null(struct context *ctx, struct ast *nl) {
	return append_instr_const_null(ctx, nl);
}

struct mir_instr *ast_expr_import(struct context *ctx, struct ast *import) {
	if (!import->data.import.module) return NULL; // @Cleanup 2024-12-22: This should be assert.
	if (!import->data.import.is_expression) return NULL;

	struct scope *scope = import->data.import.module->scope;
	bassert(scope);
	return append_instr_const_scope(ctx, import, scope);
}

struct mir_instr *ast_expr_call(struct context *ctx, struct ast *call) {
	struct ast  *ast_callee = call->data.expr_call.ref;
	ast_nodes_t *ast_args   = call->data.expr_call.args;
	struct ast  *ident      = NULL;
	bassert(ast_callee);

	if (ast_callee->kind == AST_REF) {
		ident = ast_callee->data.ref.ident;
		bassert(ident->kind == AST_IDENT);
		if (is_builtin(ident, BUILTIN_ID_ASSERT_FN)) {
			// Assert call should be removed based on configuration.
			const bool remove_assert = !is_assert_enabled(ctx->assembly);
			if (remove_assert) {
				return append_instr_const_void(ctx, call);
			}
		}
	}

	mir_instrs_t *args = arena_alloc(ctx->small_array_arena);

	// arguments need to be generated into reverse order due to bytecode call
	// conventions
	if (ast_args) {
		const s64 argc = sarrlenu(ast_args);
		sarrsetlen(args, argc);
		struct mir_instr *arg;
		struct ast       *ast_arg;
		for (usize i = argc; i-- > 0;) {
			ast_arg           = sarrpeek(ast_args, i);
			arg               = ast(ctx, ast_arg);
			sarrpeek(args, i) = arg;
		}
	}
	if (ident) {
		// Handle calls to compiler builtin functions.
		if (is_builtin(ident, BUILTIN_ID_SIZEOF)) {
			return append_instr_sizeof(ctx, call, args);
		} else if (is_builtin(ident, BUILTIN_ID_ALIGNOF)) {
			return append_instr_alignof(ctx, call, args);
		} else if (is_builtin(ident, BUILTIN_ID_TYPEOF)) {
			return append_instr_typeof(ctx, call, args);
		} else if (is_builtin(ident, BUILTIN_ID_TYPEINFO)) {
			return append_instr_type_info(ctx, call, args);
		} else if (is_builtin(ident, BUILTIN_ID_COMPILER_ERROR)) {
			return append_instr_msg(ctx, call, args, MIR_USER_MSG_ERROR);
		} else if (is_builtin(ident, BUILTIN_ID_COMPILER_WARNING)) {
			return append_instr_msg(ctx, call, args, MIR_USER_MSG_WARNING);
		}
	}

	return append_instr_call(ctx,
	                         .node             = call,
	                         .callee           = ast(ctx, ast_callee),
	                         .args             = args,
	                         .is_comptime      = call->data.expr_call.is_comptime,
	                         .is_inside_recipe = ctx->codegen->is_inside_recipe);
}

struct mir_instr *ast_expr_catch(struct context *ctx, struct ast *catch) {
	struct ast *ast_call                = catch->data.expr_catch.call;
	struct ast *ast_catch_block_or_expr = catch->data.expr_catch.block_or_expr;
	bassert(ast_call);
	bassert(ast_catch_block_or_expr);

	struct mir_fn          *fn         = ast_current_fn(ctx);
	struct mir_instr_block *root_block = ast_current_block(ctx);
	bassert(fn);

	const bool is_unreachable = root_block->is_unreachable;

	struct mir_instr_call *call = (struct mir_instr_call *)ast(ctx, ast_call);
	bassert(call && call->base.kind == MIR_INSTR_CALL);
	call->catch_block = catch;

	struct mir_instr_call *prev_catched_call = ctx->codegen->current_catched_call;
	ctx->codegen->current_catched_call       = call;

	// Optional custom condition.
	struct mir_instr *cond = append_instr_unroll(ctx, catch, &call->base, UNROLL_LAST_INDEX, true);

	struct mir_instr_block *catch_block    = append_block(ctx, NULL, fn, cstr("catch"), is_unreachable);
	struct mir_instr_block *continue_block = append_block(ctx, NULL, fn, cstr("catch_continue"), is_unreachable);

	struct mir_instr_cond_br *br = (struct mir_instr_cond_br *)append_instr_cond_br(ctx, catch, cond, catch_block, continue_block, false);
	br->is_catch                 = true;

	// catch block
	set_current_block(ctx, catch_block);
	ast(ctx, ast_catch_block_or_expr);
	struct mir_instr_block *last_block = ast_current_block(ctx);

	if (!is_block_terminated(last_block)) {
		set_current_block(ctx, last_block);
		append_instr_br(ctx, get_last_instruction_node(last_block), continue_block);
	}

	set_current_block(ctx, continue_block);
	ctx->codegen->current_catched_call = prev_catched_call;

	return &call->base;
}

struct mir_instr *ast_expr_err(struct context *ctx, struct ast *err) {
	struct mir_instr_call *catched_call = ctx->codegen->current_catched_call;
	if (!catched_call) {
		report_error(INVALID_EXPR, err, "Error capture cannot be used outside of error handling block or expression introduced by 'catch' statement.");
		return NULL;
	}
	return append_instr_unroll(ctx, err, &catched_call->base, UNROLL_LAST_INDEX, true);
}

struct mir_instr *ast_expr_elem(struct context *ctx, struct ast *elem) {
	struct ast *ast_arr   = elem->data.expr_elem.next;
	struct ast *ast_index = elem->data.expr_elem.index;
	bassert(ast_arr && ast_index);

	struct mir_instr *arr_ptr = ast(ctx, ast_arr);
	struct mir_instr *index   = ast(ctx, ast_index);

	return append_instr_elem_ptr(ctx, elem, arr_ptr, index);
}

struct mir_instr *_ast_expr_lit_fn(struct context *ctx, ast_expr_lit_fn_args_t *args) {
	struct ast *ast_body      = args->lit_fn->data.expr_fn.block;
	struct ast *ast_type      = args->lit_fn->data.expr_fn.type;
	struct ast *ast_enable_if = args->lit_fn->data.expr_fn.enable_if;

	struct mir_instr_block *prev_block = ast_current_block(ctx);
	struct ast             *err_node   = args->decl_node ? args->decl_node : args->lit_fn;

	// --------------------------------------------------------------------------------
	// PHASE 1: Function prototype
	// --------------------------------------------------------------------------------

	// Convert type flavor to function flavor here.
	enum mir_fn_recipe_flavor recipe_flavor = MIR_FN_RECIPE_FLAVOR_NONE;
	if (!ctx->instantiate.is_active) {
		const enum ast_type_fn_flavor function_type_flavor = ast_type->data.type_fn.flavor;
		if (isflag(function_type_flavor, AST_TYPE_FN_FLAVOR_POLYMORPH)) {
			setflag(recipe_flavor, MIR_FN_RECIPE_FLAVOR_POLY);
		}
		// @Note 2025-12-01: Disable function generation for extern mixed functions, such a function has no body
		//                   thus there is nothing to be generated. We use this for comptime compiler builtin functions
		//                   mainly taking 'type' in arguments.
		if (isflag(function_type_flavor, AST_TYPE_FN_FLAVOR_MIXED) && !isflag(args->flags, FLAG_EXTERN)) {
			setflag(recipe_flavor, MIR_FN_RECIPE_FLAVOR_COMPTIME_ARGS);
		}
	}

	const bool is_recipe = recipe_flavor != 0;

	// The function literal itself does not have any information about the function name currently
	// generated, the idea is to support also anonymous functions. The decl_node is used for error
	// reporting (in case it's a symbol declaration identificator we want to highlight the name,
	// otherwise we highlight the function literal itself). The same information is reused also to
	// resolve the function name, but keep in mind it's possible only in case the function is not
	// anonymous (has a name), so the decl_node must be s AST_IDENT.
	struct id *id = (args->decl_node && args->decl_node->kind == AST_IDENT) ? &args->decl_node->data.ident.id : NULL;
	bassert(ast_type->kind == AST_TYPE_FN);

	const bool prev_is_inside_fn_declaration = ctx->codegen->is_inside_fn_declaration;
	ctx->codegen->is_inside_fn_declaration   = true;
	ctx->codegen->is_inside_recipe           = is_recipe;

	struct mir_instr_fn_proto *fn_proto = (struct mir_instr_fn_proto *)append_instr_fn_proto(ctx, args->lit_fn, NULL, NULL, true);

	// Generate type resolver for function type.
	fn_proto->type = ast_create_type_resolver_call(ctx, ast_type);
	bassert(fn_proto->type);

	// Generate enable-if condition resolver if any.
	fn_proto->enable_if = ast_create_expr_resolver_call(ctx, RESOLVE_EXPR_FN_NAME, ctx->builtin_types->t_resolve_bool_expr_fn, ast_enable_if);

	ctx->codegen->is_inside_recipe         = false;
	ctx->codegen->is_inside_fn_declaration = prev_is_inside_fn_declaration;

	struct mir_fn *fn = create_fn(ctx,
	                              .decl_node    = args->decl_node ? args->decl_node : args->lit_fn,
	                              .id           = id,
	                              .linkage_name = args->explicit_linkage_name,
	                              .flags        = args->flags,
	                              .prototype    = fn_proto,
	                              .is_global    = args->is_global,
	                              .builtin_id   = args->builtin_id);

	if (is_recipe) {
		// Add recipe extension to the function.
		fn->recipe_ext = create_fn_recipe(ctx, args->lit_fn, recipe_flavor);
	}

	MIR_CEV_WRITE_AS(struct mir_fn *, &fn_proto->base.value, fn);

	if (isflag(fn->flags, FLAG_OBSOLETE)) {
		struct ast *ast_optional_message = args->lit_fn->data.expr_fn.obsolete_warning_message;
		if (ast_optional_message) {
			bassert(ast_optional_message->kind == AST_EXPR_LIT_STRING);
			fn->obsolete_message = ast_optional_message->data.expr_string.val;
		}
	}

	if ((isflag(fn->flags, FLAG_EXTERN) || isflag(fn->flags, FLAG_INTRINSIC) || isflag(fn->flags, FLAG_EXPORT)) && is_recipe) {
		report_error(INVALID_CALL_CONVENTION, err_node, "External, exported or intrinsic functions must follow C call conventions and cannot be polymorph or having compile-time known arguments (those features are BL specific).");
		goto FINISH;
	}

	// --------------------------------------------------------------------------------
	// PHASE 2: Function body
	// --------------------------------------------------------------------------------

	// External or intrinsic function declaration has no body so we can skip body generation.
	if (isflag(args->flags, FLAG_EXTERN) || isflag(args->flags, FLAG_INTRINSIC)) {
		if (ast_body) {
			report_error(UNEXPECTED_FUNCTION_BODY, err_node, "Unexpected body for %s function.", isflag(args->flags, FLAG_EXTERN) ? "external" : "intrinsic");
		}
		goto FINISH;
	}

	if (!ast_body) {
		report_error(EXPECTED_BODY, err_node, "Missing function body.");
		goto FINISH;
	}

	if (is_recipe) {
		// Skipping here, recipe function is actually supposed to have a body, we just don't generate it until recipe is instantiated.
		goto FINISH;
	}

	// Set body scope for DI.
	bassert(ast_body->owner_scope && ast_body->owner_scope->kind == SCOPE_FN_BODY);
	fn->body_scope = ast_body->owner_scope;

	// create block for initialization locals and arguments
	struct mir_instr_block *entry_block = append_block(ctx, ast_body, fn, cstr("entry"), false);
	entry_block->base.ref_count         = MIR_NO_REF_COUNTING;

	// Every user generated function must contain exit block; this block is invoked last
	// in every function eventually can return .ret value stored in temporary storage.
	// When ast parser hit user defined 'return' statement it sets up .ret temporary if
	// there is one and produce break into exit block. This approach is needed due to
	// defer statement, because we need to call defer blocks after return value
	// evaluation and before terminal instruction of the function. Last defer block
	// always breaks into the exit block.
	struct mir_instr_block *exit_block = append_block(ctx, ast_body, fn, cstr("exit"), false);
	fn->exit_block                     = (struct mir_instr_block *)ref_instr(&exit_block->base); // Exit block is always referenced

	if (ast_type->data.type_fn.ret_type) {
		set_current_block(ctx, entry_block);
		fn->ret_tmp = append_instr_decl_var_impl(ctx,
		                                         .name                = unique_name(ctx, IMPL_RET_TMP),
		                                         .is_mutable          = true,
		                                         .is_return_temporary = true);
		set_current_block(ctx, exit_block);
		struct mir_instr *ret_init = append_instr_decl_direct_ref(ctx, ast_body, fn->ret_tmp);
		append_instr_ret(ctx, ast_body, ret_init, false);
	} else {
		set_current_block(ctx, exit_block);
		append_instr_ret(ctx, ast_body, NULL, false);
	}
	set_current_block(ctx, entry_block);

	// build MIR for fn arguments
	ast_nodes_t *ast_args = ast_type->data.type_fn.args;
	if (ast_args) {
		struct ast *ast_arg;
		struct ast *ast_arg_name;
		for (usize i = 0; i < sarrlenu(ast_args); ++i) {
			ast_arg = sarrpeek(ast_args, i);
			bassert(ast_arg->kind == AST_DECL_ARG);
			ast_arg_name = ast_arg->data.decl.name;
			bassert(ast_arg_name);
			bassert(ast_arg_name->kind == AST_IDENT && "Expected identifer.");
			struct id           *arg_id = &ast_arg_name->data.ident.id;
			const enum ast_flags flags  = ast_arg->data.decl.flags;

			struct mir_instr *arg = append_instr_arg(ctx, ast_arg, (u32)i);

			// create tmp declaration for arg variable
			struct mir_instr_decl_var *decl_var = (struct mir_instr_decl_var *)append_instr_decl_var(ctx,
			                                                                                         .node             = ast_arg_name,
			                                                                                         .id               = arg_id,
			                                                                                         .scope            = fn->body_scope,
			                                                                                         .init             = arg,
			                                                                                         .is_mutable       = false, // All arguments are forced to be immutable!
			                                                                                         .builtin_id       = BUILTIN_ID_NONE,
			                                                                                         .flags            = flags,
			                                                                                         .is_arg_temporary = true,
			                                                                                         .arg_index        = (s32)i);

			decl_var->var->entry = register_symbol(ctx, ast_arg_name, arg_id, fn->body_scope, false);
		}
	}

	if (isflag(fn->flags, FLAG_TEST_FN)) {
		++ctx->assembly->testing.expected_test_count;
	}

	// generate body instructions
	ast(ctx, ast_body);

FINISH:
	set_current_block(ctx, prev_block);
	return &fn_proto->base;
}

struct mir_instr *ast_expr_lit_fn_group(struct context *ctx, struct ast *group) {
	ast_nodes_t *ast_variants = group->data.expr_fn_group.variants;
	bassert(ast_variants);
	bassert(sarrlenu(ast_variants));
	mir_instrs_t *variants = arena_alloc(ctx->small_array_arena);
	sarrsetlen(variants, sarrlenu(ast_variants));
	for (usize i = 0; i < sarrlenu(ast_variants); ++i) {
		struct ast       *it = sarrpeek(ast_variants, i);
		struct mir_instr *variant;
		if (it->kind == AST_EXPR_LIT_FN) {
			variant = ast_expr_lit_fn(ctx, .lit_fn = it, .is_global = true);
		} else {
			variant = ast(ctx, it);
		}
		sarrpeek(variants, i) = variant;
	}
	return append_instr_fn_group(ctx, group, variants);
}

struct mir_instr *ast_expr_lit_string(struct context *ctx, struct ast *lit_string) {
	str_t str = lit_string->data.expr_string.val;
	bassert(str.ptr);
	return append_instr_const_string(ctx, lit_string, str);
}

struct mir_instr *ast_expr_binop(struct context *ctx, struct ast *binop) {
	struct ast *ast_lhs = binop->data.expr_binop.lhs;
	struct ast *ast_rhs = binop->data.expr_binop.rhs;
	bassert(ast_lhs && ast_rhs);

	const enum binop_kind op = binop->data.expr_binop.kind;

	switch (op) {
	case BINOP_LOGIC_AND:
	case BINOP_LOGIC_OR: {
		struct mir_fn *fn = ast_current_fn(ctx);

		// lhs
		struct mir_instr       *lhs                = ast(ctx, ast_lhs);
		struct mir_instr_block *lhs_continue_block = ast_current_block(ctx);
		const bool              is_unreachable     = lhs_continue_block->is_unreachable;

		// rhs
		struct mir_instr_block *rhs_block = append_block(ctx, NULL, fn, cstr("rhs_block"), is_unreachable);
		set_current_block(ctx, rhs_block);
		struct mir_instr       *rhs                = ast(ctx, ast_rhs);
		struct mir_instr_block *rhs_continue_block = ast_current_block(ctx);

		struct mir_instr_block *continue_block = append_block(ctx, NULL, fn, cstr("continue_block"), is_unreachable);

		// Terminate lhs
		set_current_block(ctx, lhs_continue_block);
		bassert(!is_current_block_terminated(ctx));
		struct mir_instr *origin_br = NULL;
		if (op == BINOP_LOGIC_OR) {
			origin_br = append_instr_cond_br(ctx, NULL, lhs, continue_block, rhs_block, false);
		} else {
			origin_br = append_instr_cond_br(ctx, NULL, lhs, rhs_block, continue_block, false);
		}

		// Terminate rhs
		set_current_block(ctx, rhs_continue_block);
		bassert(!is_current_block_terminated(ctx));
		append_instr_br(ctx, NULL, continue_block);

		set_current_block(ctx, continue_block);

		struct mir_instr     *const_v = append_instr_const_bool(ctx, NULL, op == BINOP_LOGIC_OR);
		struct mir_instr_phi *phi     = (struct mir_instr_phi *)append_instr_phi(ctx, NULL);

		add_phi_income(phi, const_v, lhs_continue_block);
		add_phi_income(phi, rhs, rhs_continue_block);

		phi->origin_br = origin_br;

		return &phi->base;
	}

	default: {
		struct mir_instr *rhs = ast(ctx, ast_rhs);
		struct mir_instr *lhs = ast(ctx, ast_lhs);
		return append_instr_binop(ctx, binop, lhs, rhs, op);
	}
	}
}

struct mir_instr *ast_expr_unary(struct context *ctx, struct ast *unop) {
	struct ast *ast_next = unop->data.expr_unary.next;
	bassert(ast_next);

	struct mir_instr *next = ast(ctx, ast_next);
	bassert(next);

	return append_instr_unop(ctx, unop, next, unop->data.expr_unary.kind);
}

struct mir_instr *ast_expr_type(struct context *ctx, struct ast *type) {
	struct ast *next_type = type->data.expr_type.type;
	bassert(next_type);
	return ast(ctx, next_type);
}

static inline enum builtin_id_kind check_symbol_marked_compiler(struct context *ctx, struct ast *ident) {
	// Check builtin ids for symbols marked as compiler.
	enum builtin_id_kind builtin_id = get_builtin_kind(ident);
	if (builtin_id == BUILTIN_ID_NONE) {
		report_error(UNKNOWN_SYMBOL, ident, "Symbol marked as #compiler is not known compiler internal.");
	}
	return builtin_id;
}

void report_invalid_call_argument_count(struct context *ctx, struct ast *node, usize expected, usize got) {
	report_error(INVALID_ARG_COUNT, node, "Expected %u %s, but called with %u.", expected, expected == 1 ? "argument" : "arguments", got);
}

void report_poly(struct mir_instr *instr) {
	if (!instr) return;
	struct mir_fn *owner_fn = mir_instr_owner_fn(instr);
	if (!owner_fn) return;
	if (!owner_fn->instance_ext) return;
	if (!owner_fn->instance_ext->first_call_node) return;
	if (!owner_fn->instance_ext->first_call_node->location) return;
	const str_t debug_replacement = owner_fn->instance_ext->debug_replacement_types;
	if (debug_replacement.len) {
		builder_msg(MSG_ERR_NOTE, 0, owner_fn->decl_node->location, CARET_WORD, "In polymorphic function with substitution: " STR_FMT "", STR_ARG(debug_replacement));
	} else {
		builder_msg(MSG_ERR_NOTE, 0, owner_fn->decl_node->location, CARET_WORD, "In function:");
	}
	builder_msg(MSG_ERR_NOTE, 0, owner_fn->instance_ext->first_call_node->location, CARET_WORD, "First called here:");
}

// Helper for function declaration generation.
static void ast_decl_fn(struct context *ctx, struct ast *ast_fn) {
	struct ast *ast_names = ast_fn->data.decl.name;
	struct ast *ast_type  = ast_fn->data.decl.type;
	struct ast *ast_value = ast_fn->data.decl_entity.value;

	bassert(ast_names->kind == AST_LIST);
	ast_nodes_small_t *names = &ast_names->data.list.items;
	bassert(sarrlen(names) > 0);

	bassert(ast_value->kind == AST_EXPR_LIT_FN);

	struct ast *ast_name = sarrpeek(names, 0);
	bassert(ast_name->kind == AST_IDENT);

	if (sarrlen(names) > 1) {
		report_error(INVALID_NAME, ast_name, "Functions cannot be multi-declared.");
	}

	// recognized named function declaration
	const enum ast_flags flags                     = ast_fn->data.decl.flags;
	struct ast          *ast_explicit_linkage_name = ast_fn->data.decl_entity.explicit_linkage_name;
	const bool           is_mutable                = ast_fn->data.decl_entity.mut;
	const bool           generate_entry            = ctx->assembly->target->kind == ASSEMBLY_EXECUTABLE;
	if (!generate_entry && isflag(flags, FLAG_ENTRY)) {
		// Generate entry function only in case we are compiling executable binary, otherwise
		// it's not needed, and main should be also optional.
		return;
	}
	if (is_mutable) {
		report_error(INVALID_MUTABILITY, ast_name, "Function declaration is expected to be immutable.");
	}

	enum builtin_id_kind builtin_id  = BUILTIN_ID_NONE;
	const bool           is_compiler = isflag(flags, FLAG_COMPILER);

	if (is_compiler) builtin_id = check_symbol_marked_compiler(ctx, ast_name);

	const bool  is_global                      = ast_fn->data.decl_entity.is_global;
	const str_t optional_explicit_linkage_name = ast_explicit_linkage_name ? ast_explicit_linkage_name->data.ident.id.str : str_empty;

	struct mir_instr *value = ast_expr_lit_fn(ctx,
	                                          .lit_fn                = ast_value,
	                                          .decl_node             = ast_name,
	                                          .explicit_linkage_name = optional_explicit_linkage_name,
	                                          .is_global             = is_global,
	                                          .flags                 = flags,
	                                          .builtin_id            = builtin_id);
	bassert(value);

	if (ast_type) {
		((struct mir_instr_fn_proto *)value)->user_type = ast_create_type_resolver_call(ctx, ast_type);
	}

	bassert(value);
	struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, &value->value);
	bmagic_assert(fn);

	// check main
	if (is_builtin(ast_name, BUILTIN_ID_MAIN)) {
		// This is reported as an error.
		ctx->assembly->vm_run.entry = fn;
		if (scope_is_subtree_of_kind(ast_name->owner_scope, SCOPE_PRIVATE)) {
			report_error(UNEXPECTED_DIRECTIVE, ast_name, "Main function cannot be declared in private scope.");
		}
	}

	if (isflag(flags, FLAG_EXPORT) && scope_is_subtree_of_kind(ast_name->owner_scope, SCOPE_PRIVATE)) {
		report_error(UNEXPECTED_DIRECTIVE, ast_name, "Exported function cannot be declared in private scope.");
	}

	struct id    *id    = &ast_name->data.ident.id;
	struct scope *scope = ast_name->owner_scope;
	fn->scope_entry     = register_symbol(ctx, ast_name, id, scope, is_compiler);
}

// Helper for local variable declaration generation.
static void ast_decl_var_local(struct context *ctx, struct ast *ast_local) {
	struct ast *ast_names = ast_local->data.decl.name;
	struct ast *ast_type  = ast_local->data.decl.type;
	struct ast *ast_value = ast_local->data.decl_entity.value;

	bassert(ast_names->kind == AST_LIST);

	// Create type resolver if there is explicitly defined type mentioned by user in
	// declaration.
	struct mir_instr *type        = ast_type ? ast_create_type_resolver_call(ctx, ast_type) : NULL;
	struct mir_instr *value       = ast(ctx, ast_value);
	struct scope     *scope       = ast_names->owner_scope;
	const bool        is_compiler = isflag(ast_local->data.decl.flags, FLAG_COMPILER);
	const bool        is_mutable  = ast_local->data.decl_entity.mut;
	const bool        force_tmp   = ast_value && ast_value->kind == AST_EXPR_CATCH;
	const bool        use_unroll  = ast_value && (ast_value->kind == AST_EXPR_CALL || ast_value->kind == AST_EXPR_CATCH);

	ast_nodes_small_t *names = &ast_names->data.list.items;

	struct mir_instr *prev = NULL;

	for (usize i = 0; i < sarrlenu(names); ++i) {
		struct ast *ast_name = sarrpeek(names, i);
		bassert(ast_name->kind == AST_IDENT);

		struct mir_instr *init = value;

		enum builtin_id_kind builtin_id = BUILTIN_ID_NONE;
		if (is_compiler) builtin_id = check_symbol_marked_compiler(ctx, ast_name);

		if (use_unroll) {
			init = append_instr_unroll(ctx, ast_name, init, (u32)i, force_tmp);
		} else if (prev) {
			bassert(!force_tmp);
			// Generated as cascade a, b, c :: 10 -> a :: 10; b :: a; c :: b;
			init = append_instr_decl_direct_ref(ctx, ast_name, prev);
		}

		struct id        *id  = &ast_name->data.ident.id;
		struct mir_instr *var = append_instr_decl_var(ctx,
		                                              .node       = ast_name,
		                                              .id         = id,
		                                              .scope      = scope,
		                                              .type       = type,
		                                              .init       = init,
		                                              .is_mutable = is_mutable,
		                                              .flags      = ast_local->data.decl.flags,
		                                              .builtin_id = builtin_id);

		((struct mir_instr_decl_var *)var)->var->entry = register_symbol(ctx, ast_name, id, scope, is_compiler);
		prev                                           = var;
	}
}

static void ast_decl_var_struct(struct context *ctx, struct ast *ast_global) {
	struct ast *ast_names = ast_global->data.decl.name;
	struct ast *ast_type  = ast_global->data.decl.type;
	struct ast *ast_value = ast_global->data.decl_entity.value;

	bassert(ast_names->kind == AST_LIST);
	ast_nodes_small_t *names = &ast_names->data.list.items;
	bassert(sarrlen(names) > 0);

	struct ast *ast_name = sarrpeek(names, 0);
	bassert(ast_name->kind == AST_IDENT);

	if (sarrlen(names) > 1) {
		report_error(INVALID_NAME, ast_name, "Multi-declaration is not allowed for types.");
		return;
	}

	// Create type resolver if there is explicitly defined type mentioned by user in declaration.
	struct mir_instr *type        = ast_type ? ast_create_type_resolver_call(ctx, ast_type) : NULL;
	const bool        is_mutable  = ast_global->data.decl_entity.mut;
	const bool        is_compiler = isflag(ast_global->data.decl.flags, FLAG_COMPILER);

	struct scope *scope = ast_names->owner_scope;

	// 2025-12-17: Note regarding struct type naming: only structs used directly as entity declaration value are
	//             named. Otherwise the name is generated. Due to possible recursive struct use, we create structs
	//             as forward declared prototypes which are completed later. The name is provided during incomplete
	//             struct creation (here) and kept when struct is later completed during analyze pass.

	struct ast *ast_struct_type = ast_value->data.expr_type.type;
	bassert(ast_struct_type && ast_struct_type->kind == AST_TYPE_STRUCT);

	const bool has_base = ast_struct_type->data.type_strct.base_type_expr;

	// Set to const type fwd decl
	struct id       *user_id       = &ast_name->data.ident.id;
	struct mir_type *fwd_decl_type = create_type_struct_incomplete(ctx, user_id, has_base);

	struct mir_instr *fwd_decl = create_instr_const_type(ctx, ast_value, fwd_decl_type);
	analyze_instr_rq(ctx, fwd_decl);

	// Set current fwd decl
	ctx->codegen->current_fwd_struct_decl = fwd_decl;

	struct mir_instr_block *init_block;
	struct mir_instr_block *prev_block = ast_initializer_block_begin(ctx, &init_block);

	// Generate initialization value in scope of init block.
	struct mir_instr *init = ast(ctx, ast_value);
	set_current_block(ctx, prev_block);

	enum builtin_id_kind builtin_id = BUILTIN_ID_NONE;
	if (is_compiler) builtin_id = check_symbol_marked_compiler(ctx, ast_name);

	struct id        *id   = &ast_name->data.ident.id;
	struct mir_instr *decl = append_instr_decl_var(ctx,
	                                               .node              = ast_name,
	                                               .id                = id,
	                                               .scope             = scope,
	                                               .type              = type,
	                                               .init              = fwd_decl,
	                                               .is_mutable        = is_mutable,
	                                               .flags             = ast_global->data.decl.flags,
	                                               .builtin_id        = builtin_id,
	                                               .is_struct_typedef = true);

	struct mir_var *var = ((struct mir_instr_decl_var *)decl)->var;
	var->entry          = register_symbol(ctx, ast_name, id, scope, is_compiler);

	// Append initializer into the init block.
	set_current_block(ctx, init_block);
	append_instr_set_initializer(ctx, ast_name, decl, init);
	ast_initializer_block_end(ctx, prev_block);

	// Struct decl cleanup.
	ctx->codegen->current_fwd_struct_decl = NULL;
}

static void ast_decl_var_global(struct context *ctx, struct ast *ast_global) {
	struct ast *ast_names = ast_global->data.decl.name;
	struct ast *ast_type  = ast_global->data.decl.type;
	struct ast *ast_value = ast_global->data.decl_entity.value;

	bassert(ast_names->kind == AST_LIST);
	ast_nodes_small_t *names = &ast_names->data.list.items;
	bassert(sarrlen(names) > 0);

	// Create type resolver if there is explicitly defined type mentioned by user in
	// declaration.
	struct mir_instr *type        = ast_type ? ast_create_type_resolver_call(ctx, ast_type) : NULL;
	const bool        is_mutable  = ast_global->data.decl_entity.mut;
	const bool        is_compiler = isflag(ast_global->data.decl.flags, FLAG_COMPILER);
	const bool        use_unroll  = ast_value && (ast_value->kind == AST_EXPR_CALL || ast_value->kind == AST_EXPR_CATCH);

	struct scope *scope = ast_names->owner_scope;

	struct mir_instr_block *init_block;
	struct mir_instr_block *prev_block = ast_initializer_block_begin(ctx, &init_block);

	// Generate is scope of initializer block.
	struct mir_instr *value = ast(ctx, ast_value);

	for (usize i = 0; i < sarrlenu(names); ++i) {
		struct ast *ast_name = sarrpeek(names, i);
		bassert(ast_name->kind == AST_IDENT);

		struct mir_instr *init = value;

		set_current_block(ctx, prev_block);
		enum builtin_id_kind builtin_id = BUILTIN_ID_NONE;
		if (is_compiler) builtin_id = check_symbol_marked_compiler(ctx, ast_name);

		struct id        *id   = &ast_name->data.ident.id;
		struct mir_instr *decl = append_instr_decl_var(ctx,
		                                               .node       = ast_name,
		                                               .id         = id,
		                                               .scope      = scope,
		                                               .type       = type,
		                                               .is_mutable = is_mutable,
		                                               .flags      = ast_global->data.decl.flags,
		                                               .builtin_id = builtin_id);

		struct mir_var *var = ((struct mir_instr_decl_var *)decl)->var;
		var->entry          = register_symbol(ctx, ast_name, id, scope, is_compiler);

		// Append initializer into the init block.
		set_current_block(ctx, init_block);

		if (use_unroll) {
			init = append_instr_unroll(ctx, ast_name, init, (u32)i, false);
		}

		append_instr_set_initializer(ctx, ast_name, decl, init);
	}

	ast_initializer_block_end(ctx, prev_block);
}

struct mir_instr *ast_decl_entity(struct context *ctx, struct ast *entity) {
	struct ast *ast_value      = entity->data.decl_entity.value;
	const bool  is_fn_decl     = ast_value && ast_value->kind == AST_EXPR_LIT_FN;
	const bool  is_global      = entity->data.decl_entity.is_global;
	const bool  is_struct_decl = ast_value && ast_value->kind == AST_EXPR_TYPE && ast_value->data.expr_type.type->kind == AST_TYPE_STRUCT;

	if (is_fn_decl) {
		ast_decl_fn(ctx, entity);
	} else {
		if (is_struct_decl) {
			ast_decl_var_struct(ctx, entity);
		} else if (is_global) {
			ast_decl_var_global(ctx, entity);
		} else {
			ast_decl_var_local(ctx, entity);
		}
	}
	return NULL;
}

struct mir_instr *ast_decl_arg(struct context *ctx, struct ast *arg) {
	struct ast          *ast_value = arg->data.decl_arg.value;
	struct ast          *ast_name  = arg->data.decl.name;
	struct ast          *ast_type  = arg->data.decl.type;
	const enum ast_flags flags     = arg->data.decl.flags;
	struct mir_instr    *value     = NULL;

	struct mir_instr *type = NULL;
	if (ast_value) {
		// We have default argument value!

		type = ast_create_type_resolver_call(ctx, ast_type);
		// Main idea here is create implicit global constant to hold default value, since
		// value can be more complex compound with references, we need to use same solution
		// like we already use for globals. This approach is also more effective than
		// reinserting of whole MIR generated by expression on call side.
		//
		// Note: #call_location node must be created on caller side as constant so we don't
		// generate global container.
		if (ast_value->kind == AST_CALL_LOC) {
			value = ast(ctx, ast_value);
		} else {
			value = append_instr_decl_var_impl(ctx,
			                                   .node      = ast_value,
			                                   .name      = IMPL_ARG_DEFAULT,
			                                   .type      = type,
			                                   .is_global = true);

			// Generate initializer block.
			struct mir_instr_block *prev_block = ast_initializer_block_begin(ctx, NULL);
			{
				struct mir_instr *src = ast(ctx, ast_value);
				append_instr_set_initializer(ctx, ast_value, value, src);
			}
			ast_initializer_block_end(ctx, prev_block);
		}
	} else {
		bassert(ast_type && "Function argument must have explicit type when no default "
		                    "value is specified!");
		type = ast_create_type_resolver_call(ctx, ast_type);
	}

	struct id          *id    = NULL;
	struct scope_entry *entry = NULL;

	if (ast_name && !is_ignored_id(&ast_name->data.ident.id)) {
		struct scope *scope = ast_name->owner_scope;
		bassert(scope && "Missing scope for function argument registration!");
		bassert(scope->kind == SCOPE_FN && "Expected function scope!");

		// Arguments may be unnamed.
		id    = &ast_name->data.ident.id;
		entry = register_symbol(ctx, ast_name, id, scope, false);
	}

	return append_instr_decl_arg(ctx,
	                             &(append_instr_decl_arg_args_t){
	                                 .node                  = ast_name,
	                                 .id                    = id,
	                                 .type                  = type,
	                                 .value                 = value,
	                                 .flags                 = flags,
	                                 .index                 = arg->data.decl_arg.index,
	                                 .entry                 = entry,
	                                 .generation_call       = ctx->instantiate.call,
	                                 .is_inside_declaration = ctx->codegen->is_inside_fn_declaration,
	                                 .is_inside_recipe      = ctx->codegen->is_inside_recipe,
	                             });
}

struct mir_instr *ast_decl_member(struct context *ctx, struct ast *arg) {
	struct ast *ast_type = arg->data.decl.type;
	struct ast *ast_name = arg->data.decl.name;
	struct ast *ast_tag  = arg->data.decl.tag;
	bassert(ast_name);
	bassert(ast_type);

	struct mir_instr *tag = NULL;
	if (ast_tag) tag = ast(ctx, ast_tag);

	struct mir_instr *result = ast(ctx, ast_type);
	bassert(ast_name->kind == AST_IDENT);
	result = append_instr_decl_member(ctx,
	                                  &(append_instr_decl_member_args_t){
	                                      .node = ast_name,
	                                      .type = result,
	                                      .tag  = tag,
	                                  });

	struct scope *scope = ast_name->owner_scope;
	bassert(scope->kind == SCOPE_TYPE_STRUCT);

	((struct mir_instr_decl_member *)result)->member->entry = register_symbol(ctx, ast_name, &ast_name->data.ident.id, scope, false);

	bassert(result);
	return result;
}

struct mir_instr *ast_decl_variant(struct context *ctx, struct ast *variant, struct mir_instr *base_type, struct mir_variant *prev_variant, bool is_flags) {
	struct ast *ast_name  = variant->data.decl.name;
	struct ast *ast_value = variant->data.decl_variant.value;
	bassert(ast_name && "Missing enum variant name!");
	struct mir_instr              *value         = ast(ctx, ast_value);
	struct mir_instr_decl_variant *variant_instr = (struct mir_instr_decl_variant *)append_instr_decl_variant(ctx, ast_name, ref_instr(value), base_type, prev_variant, is_flags);
	variant_instr->variant->entry                = register_symbol(ctx, ast_name, &ast_name->data.ident.id, ast_name->owner_scope, false);
	return (struct mir_instr *)variant_instr;
}

struct mir_instr *ast_ref(struct context *ctx, struct ast *ref) {
	struct ast *ident = ref->data.ref.ident;
	struct ast *next  = ref->data.ref.next;
	if (!ident) return NULL;

	const hash_t scope_layer = ctx->codegen->current_scope_layer;

	if (next) {
		bassert(ident);

		struct mir_instr *target = ast(ctx, next);
		if (!target) {
			struct unit *unit = ident->location->unit;
			bassert(unit);
			// @Note 2025-12-07: Situation with enum '.FOO' syntax, ths scope must be provided later when enum type is known
			//                   from the context in analyze pass.
			return append_instr_decl_ref(ctx,
			                             .node        = ident,
			                             .parent_unit = unit,
			                             .rid         = &ident->data.ident.id,
			                             .scope_layer = scope_layer);
		}

		return append_instr_member_ptr(ctx, .node = ref, .target_ptr = target, .ident = ident);
	}

	struct scope *scope = ident->owner_scope;
	struct unit  *unit  = ident->location->unit;
	bassert(unit);
	bassert(scope);

	return append_instr_decl_ref(ctx, .node = ref, .parent_unit = unit, .rid = &ident->data.ident.id, .scope = scope, .scope_layer = scope_layer);
}

struct mir_instr *ast_type_fn(struct context *ctx, struct ast *type_fn) {
	bassert(type_fn->kind == AST_TYPE_FN);
	struct ast  *ast_ret_type  = type_fn->data.type_fn.ret_type;
	ast_nodes_t *ast_arg_types = type_fn->data.type_fn.args;
	const bool   is_polymorph  = isflag(type_fn->data.type_fn.flavor, AST_TYPE_FN_FLAVOR_POLYMORPH) && !ctx->instantiate.is_active;

	mir_instrs_t *args = NULL;
	const usize   argc = sarrlenu(ast_arg_types);
	if (argc) {
		args = arena_alloc(ctx->small_array_arena);
		sarrsetlen(args, argc);

		// Argument types are appended in original order (in general it does not matter, they
		// are not evaluated by the interpreter -> not event pushed on the stack, however
		// previous version used the reverse order to keep general byte code conventions).
		//
		// The original ordering is kept because we want to provide compile-time arguments into
		// function argument scope; all compile time argument values are accessible in the
		// function signature. i.e.: 'fn (T: type #comptime) T'
		//
		// Also the return type goes last.
		struct ast       *ast_arg_type;
		struct mir_instr *arg;
		for (usize i = 0; i < argc; ++i) {
			ast_arg_type = sarrpeek(ast_arg_types, i);
			arg          = ast(ctx, ast_arg_type);
			ref_instr(arg);
			sarrpeek(args, i) = arg;
		}
	}

	// return type
	struct mir_instr *ret_type = NULL;
	if (ast_ret_type) {
		ret_type = ast(ctx, ast_ret_type);
		ref_instr(ret_type);
	}

	return append_instr_type_fn(ctx, type_fn, ret_type, args, is_polymorph, ctx->codegen->is_inside_fn_declaration);
}

struct mir_instr *ast_type_fn_group(struct context *ctx, struct ast *group) {
	ast_nodes_t *ast_variants = group->data.type_fn_group.variants;
	bassert(ast_variants);
	mir_instrs_t *variants = arena_alloc(ctx->small_array_arena);
	sarrsetlen(variants, sarrlenu(ast_variants));

	for (usize i = 0; i < sarrlenu(ast_variants); ++i) {
		struct ast *it        = sarrpeek(ast_variants, i);
		sarrpeek(variants, i) = ast(ctx, it);
	}
	// Consume declaration identifier.
	struct id *id = group->data.type_fn_group.user_id;
	return append_instr_type_fn_group(ctx, group, id, variants);
}

struct mir_instr *ast_type_arr(struct context *ctx, struct ast *type_arr, s64 override_len) {
	bassert(type_arr && type_arr->kind == AST_TYPE_ARR);

	struct ast *ast_elem_type = type_arr->data.type_arr.elem_type;
	struct ast *ast_len       = type_arr->data.type_arr.len;
	bassert(ast_elem_type && ast_len);

	struct mir_instr *len;
	if (override_len == -1) {
		if (type_arr->data.type_arr.is_len_inferred_from_compound) {
			report_error(INVALID_ARR_SIZE, ast_len, "Automatic array length detection can be used only in compound array initializers "
			                                        "where count of elements is explicitly specified.");
		}
		len = ast(ctx, ast_len);
	} else {
		bassert(override_len >= 0);
		len = append_instr_const_int(ctx, ast_len, ctx->builtin_types->t_s64, (u64)override_len, false);
	}

	struct mir_instr *elem_type = ast(ctx, ast_elem_type);
	struct id        *id        = type_arr->data.type_arr.user_id;
	return append_instr_type_array(ctx, type_arr, id, elem_type, len);
}

struct mir_instr *ast_type_slice(struct context *ctx, struct ast *type_slice) {
	struct ast *ast_elem_type = type_slice->data.type_slice.elem_type;
	bassert(ast_elem_type);

	struct mir_instr *elem_type = ast(ctx, ast_elem_type);
	return append_instr_type_slice(ctx, type_slice, elem_type);
}

struct mir_instr *ast_type_dynarr(struct context *ctx, struct ast *type_dynarr) {
	struct ast *ast_elem_type = type_dynarr->data.type_dynarr.elem_type;
	bassert(ast_elem_type);

	struct mir_instr *elem_type = ast(ctx, ast_elem_type);
	return append_instr_type_dynarr(ctx, type_dynarr, elem_type);
}

struct mir_instr *ast_type_ptr(struct context *ctx, struct ast *type_ptr) {
	struct ast *ast_type = type_ptr->data.type_ptr.type;
	bassert(ast_type && "invalid pointee type");
	struct mir_instr *type = ast(ctx, ast_type);
	bassert(type);

	if (type->kind == MIR_INSTR_DECL_REF) {
		// Enable incomplete types for pointers to declarations.
		((struct mir_instr_decl_ref *)type)->accept_incomplete_type = true;
	}

	return append_instr_type_ptr(ctx, type_ptr, type);
}

struct mir_instr *ast_type_vargs(struct context *ctx, struct ast *type_vargs) {
	// type is optional (Any will be used when no type was specified)
	struct ast       *ast_type = type_vargs->data.type_vargs.type;
	struct mir_instr *type     = ast(ctx, ast_type);
	return append_instr_type_vargs(ctx, type_vargs, type);
}

struct mir_instr *ast_type_enum(struct context *ctx, struct ast *type_enum) {
	ast_nodes_t *ast_variants  = type_enum->data.type_enm.variants;
	struct ast  *ast_base_type = type_enum->data.type_enm.type;
	const bool   is_flags      = type_enum->data.type_enm.is_flags;
	bassert(ast_variants);

	if (!sarrlenu(ast_variants)) {
		report_error(EMPTY_ENUM, type_enum, "Empty enumerator.");
		return NULL;
	}

	struct mir_instr *base_type = ast_base_type ? ast_create_type_resolver_call(ctx, ast_base_type) : NULL;

	struct scope *scope    = type_enum->data.type_enm.scope;
	mir_instrs_t *variants = arena_alloc(ctx->small_array_arena);

	// Build variant instructions
	struct mir_instr   *variant;
	struct mir_variant *prev_variant = NULL;
	for (usize i = 0; i < sarrlenu(ast_variants); ++i) {
		struct ast *ast_variant = sarrpeek(ast_variants, i);
		bassert(ast_variant->kind == AST_DECL_VARIANT);
		variant = ast_decl_variant(ctx, ast_variant, base_type, prev_variant, is_flags);
		bassert(variant);
		sarrput(variants, variant);
		prev_variant = ((struct mir_instr_decl_variant *)variant)->variant;
	}
	// Consume declaration identifier.
	struct id *id = type_enum->data.type_enm.user_id;
	return append_instr_type_enum(ctx,
	                              .node        = type_enum,
	                              .id          = id,
	                              .scope       = scope,
	                              .scope_layer = ctx->codegen->current_scope_layer,
	                              .variants    = variants,
	                              .base_type   = base_type,
	                              .is_flags    = is_flags);
}

struct mir_instr *ast_type_struct(struct context *ctx, struct ast *type_struct) {
	// Consume current struct fwd decl.
	struct mir_instr *fwd_decl            = ctx->codegen->current_fwd_struct_decl;
	ctx->codegen->current_fwd_struct_decl = NULL;

	ast_nodes_t *ast_members    = type_struct->data.type_strct.members;
	const bool   is_union       = type_struct->data.type_strct.is_union;
	const bool   is_multi_value = type_struct->data.type_strct.is_multi_value;
	const bool   is_packed      = type_struct->data.type_strct.is_packed;

	bassert(ast_members);
	struct ast *ast_base_type = type_struct->data.type_strct.base_type_expr;

	mir_instrs_t *members = arena_alloc(ctx->small_array_arena);
	struct scope *scope   = type_struct->data.type_strct.scope;
	bassert(scope);

	if (ast_base_type) {
		// Structure has base type, in such case we generate implicit first member
		// 'base'.
		struct mir_instr *base_type = ast(ctx, ast_base_type);
		struct id        *id2       = &builtin_ids[BUILTIN_ID_STRUCT_BASE];
		base_type                   = append_instr_decl_member_impl(ctx, &(append_instr_decl_member_args_t){.node = ast_base_type, .id = id2, .type = base_type});

		struct mir_member *base_member = ((struct mir_instr_decl_member *)base_type)->member;
		base_member->is_base           = true;
		// @Note 2026-01-22: Base member is commited later when struct type is analyzed.
		provide_builtin_member(ctx, scope, base_member, false);

		sarrput(members, base_type);
	}

	struct mir_instr *tmp = NULL;
	for (usize i = 0; i < sarrlenu(ast_members); ++i) {
		struct ast *ast_member = sarrpeek(ast_members, i);
		bassert(ast_member->kind == AST_DECL_MEMBER || ast_member->kind == AST_STMT_USING);
		if ((tmp = ast(ctx, ast_member))) {
			bassert(ast_member->kind == AST_DECL_MEMBER);
			sarrput(members, tmp);
		}
	}

	if (sarrlenu(members) == 0) {
		report_error(EMPTY_STRUCT, type_struct, "Empty structure.");
		return NULL;
	}

	return append_instr_type_struct(ctx,
	                                .node           = type_struct,
	                                .fwd_decl       = fwd_decl,
	                                .scope          = scope,
	                                .scope_layer    = ctx->codegen->current_scope_layer,
	                                .members        = members,
	                                .is_union       = is_union,
	                                .is_packed      = is_packed,
	                                .is_multi_value = is_multi_value);
}

struct mir_instr *ast_type_poly(struct context *ctx, struct ast *poly) {
	struct ast   *ast_ident = poly->data.type_poly.ident;
	struct scope *scope     = poly->owner_scope;
	bassert(ast_ident);

	mir_types_t *queue       = ctx->instantiate.queue;
	s32         *queue_index = &ctx->instantiate.index;
	bassert((*queue_index) <= sarrlen(queue));

	struct id          *T_id        = &ast_ident->data.ident.id;
	struct scope_entry *scope_entry = register_symbol(ctx, ast_ident, T_id, scope, false);
	if (!scope_entry) goto USE_DUMMY;
	if (ctx->instantiate.is_active) {
		if (sarrlen(queue) == (*queue_index)) {
			// Use s32 as dummy when polymorph replacement fails.
			goto USE_DUMMY;
		} else {
			// We are generating function specification -> we have replacement for polymorph
			// types.
			struct mir_type *replacement_type = sarrpeek(queue, *queue_index);
			(*queue_index) += 1;
			bmagic_assert(replacement_type);

			scope_entry->kind    = SCOPE_ENTRY_TYPE;
			scope_entry->as.type = replacement_type;
			return append_instr_const_type(ctx, poly, replacement_type);
		}
	}

	// We directly create polymorphic type here, because we want all references to T available
	// anywhere inside function argument list declaration; even before ?T appears in
	// declaration. So polymorphic type is completed right after this function ends and no
	// additional analyze is needed.

	// @Incomplete: this might be cached but it cause test failiure, in case we'll decide to not
	// reuse types here, we can remove it from builtin types.
	/* struct mir_type *master_type = ctx->builtin_types->t_poly_master; */
	/* struct mir_type *slave_type  = ctx->builtin_types->t_poly_slave; */
	struct mir_type *master_type = create_type_poly(ctx, scope_entry->id, true);
	struct mir_type *slave_type  = create_type_poly(ctx, scope_entry->id, false);
	scope_entry->kind            = SCOPE_ENTRY_TYPE;
	scope_entry->as.type         = slave_type;

	struct mir_instr *instr_poly = append_instr_type_poly(ctx, poly, scope_entry->id);
	MIR_CEV_WRITE_AS(struct mir_type *, &instr_poly->value, master_type);
	return instr_poly;

USE_DUMMY:
	clear_poly_replacement(ctx);
	return append_instr_const_type(ctx, poly, ctx->builtin_types->t_s32);
}

// Returns previous active block.
struct mir_instr_block *ast_initializer_block_begin(struct context *ctx, struct mir_instr_block **out_init_block) {
	struct mir_instr_block *prev_block = ast_current_block(ctx);
	struct mir_instr_block *block      = append_global_block(ctx, INIT_VALUE_FN_NAME);
	set_current_block(ctx, block);

	if (out_init_block) *out_init_block = block;
	return prev_block;
}

void ast_initializer_block_end(struct context *ctx, struct mir_instr_block *prev_block) {
	struct mir_instr_block *block = ast_current_block(ctx);
	if (!is_block_terminated(block)) terminate_block(block, block->last_instr);
	set_current_block(ctx, prev_block);
}

struct mir_instr *ast_create_type_resolver_call(struct context *ctx, struct ast *ast_type) {
	if (!ast_type) return NULL;
	return ast_create_expr_resolver_call(ctx, RESOLVE_TYPE_FN_NAME, ctx->builtin_types->t_resolve_type_fn, ast_type);
}

struct mir_instr *ast_create_expr_resolver_call(struct context *ctx, str_t fn_name, struct mir_type *fn_type, struct ast *ast_expr) {
	if (!ast_expr) return NULL;
	struct mir_instr_block *prev_block = ast_current_block(ctx);
	struct mir_instr       *fn_proto   = append_instr_fn_proto(ctx, NULL, NULL, NULL, false);
	fn_proto->value.type               = fn_type;

	struct mir_fn *fn = create_fn(ctx,
	                              .linkage_name = fn_name,
	                              .prototype    = (struct mir_instr_fn_proto *)fn_proto,
	                              .is_global    = true);

	MIR_CEV_WRITE_AS(struct mir_fn *, &fn_proto->value, fn);

	fn->type                      = fn_type;
	struct mir_instr_block *entry = append_block(ctx, NULL, fn, cstr("entry"), false);
	entry->base.ref_count         = MIR_NO_REF_COUNTING;
	set_current_block(ctx, entry);
	struct mir_instr *result = ast(ctx, ast_expr);
	append_instr_ret(ctx, ast_expr, result, true);
	set_current_block(ctx, prev_block);
	struct mir_instr *call = create_instr_call(ctx, .node = ast_expr, .callee = fn_proto, .is_comptime = true);

	return call;
}

struct mir_instr *ast(struct context *ctx, struct ast *node) {
	if (!node) return NULL;
	switch (node->kind) {
	case AST_UBLOCK:
		ast_ublock(ctx, node);
		break;
	case AST_BLOCK:
		ast_block(ctx, node);
		break;
	case AST_UNREACHABLE:
		ast_unreachable(ctx, node);
		break;
	case AST_DEBUGBREAK:
		ast_debugbreak(ctx, node);
		break;
	case AST_STMT_DEFER:
		ast_stmt_defer(ctx, node);
		break;
	case AST_STMT_RETURN:
		ast_stmt_return(ctx, node);
		break;
	case AST_STMT_USING:
		ast_stmt_using(ctx, node);
		break;
	case AST_STMT_LOOP:
		ast_stmt_loop(ctx, node);
		break;
	case AST_STMT_BREAK:
		ast_stmt_break(ctx, node);
		break;
	case AST_STMT_CONTINUE:
		ast_stmt_continue(ctx, node);
		break;
	case AST_STMT_IF:
		return ast_stmt_if(ctx, node);
	case AST_STMT_SWITCH:
		ast_stmt_switch(ctx, node);
		break;
	case AST_STMT_ASSIGN:
		ast_stmt_assign(ctx, node);
		break;
	case AST_DECL_ENTITY:
		return ast_decl_entity(ctx, node);
	case AST_DECL_ARG:
		return ast_decl_arg(ctx, node);
	case AST_DECL_MEMBER:
		return ast_decl_member(ctx, node);
	case AST_DECL_VARIANT:
		BL_UNIMPLEMENTED;
	case AST_REF:
		return ast_ref(ctx, node);
	case AST_TYPE_STRUCT:
		return ast_type_struct(ctx, node);
	case AST_TYPE_FN:
		return ast_type_fn(ctx, node);
	case AST_TYPE_FN_GROUP:
		return ast_type_fn_group(ctx, node);
	case AST_TYPE_ARR:
		return ast_type_arr(ctx, node, -1);
	case AST_TYPE_SLICE:
		return ast_type_slice(ctx, node);
	case AST_TYPE_DYNARR:
		return ast_type_dynarr(ctx, node);
	case AST_TYPE_PTR:
		return ast_type_ptr(ctx, node);
	case AST_TYPE_VARGS:
		return ast_type_vargs(ctx, node);
	case AST_TYPE_ENUM:
		return ast_type_enum(ctx, node);
	case AST_TYPE_POLY:
		return ast_type_poly(ctx, node);
	case AST_EXPR_ADDROF:
		return ast_expr_addrof(ctx, node);
	case AST_EXPR_CAST:
		return ast_expr_cast(ctx, node);
	case AST_EXPR_DEREF:
		return ast_expr_deref(ctx, node);
	case AST_EXPR_LIT_INT:
		return ast_expr_lit_int(ctx, node);
	case AST_EXPR_LIT_FLOAT:
		return ast_expr_lit_float(ctx, node);
	case AST_EXPR_LIT_DOUBLE:
		return ast_expr_lit_double(ctx, node);
	case AST_EXPR_LIT_BOOL:
		return ast_expr_lit_bool(ctx, node);
	case AST_EXPR_LIT_FN:
		return ast_expr_lit_fn(ctx, .lit_fn = node);
	case AST_EXPR_LIT_FN_GROUP:
		return ast_expr_lit_fn_group(ctx, node);
	case AST_EXPR_LIT_STRING:
		return ast_expr_lit_string(ctx, node);
	case AST_EXPR_LIT_CHAR:
		return ast_expr_lit_char(ctx, node);
	case AST_EXPR_BINOP:
		return ast_expr_binop(ctx, node);
	case AST_EXPR_UNARY:
		return ast_expr_unary(ctx, node);
	case AST_EXPR_CALL:
		return ast_expr_call(ctx, node);
	case AST_EXPR_CATCH:
		return ast_expr_catch(ctx, node);
	case AST_EXPR_ERR:
		return ast_expr_err(ctx, node);
	case AST_EXPR_ELEM:
		return ast_expr_elem(ctx, node);
	case AST_EXPR_NULL:
		return ast_expr_null(ctx, node);
	case AST_EXPR_TYPE:
		return ast_expr_type(ctx, node);
	case AST_EXPR_COMPOUND:
		return ast_expr_compound(ctx, node);
	case AST_EXPR_TEST_CASES:
		return ast_expr_test_cases(ctx, node);
	case AST_CALL_LOC:
		return ast_call_loc(ctx, node);
	case AST_TAG:
		return ast_tag(ctx, node);
	case AST_IMPORT:
		return ast_expr_import(ctx, node);

	case AST_LOAD:
	case AST_LINK:
	case AST_PRIVATE:
	case AST_MODULE_PRIVATE:
	case AST_PUBLIC:
		break;
	default:
		babort("invalid node %s", ast_get_name(node));
	}

	return NULL;
}

const char *mir_instr_name(const struct mir_instr *instr) {
	if (!instr) return "unknown";
	switch (instr->kind) {
	case MIR_INSTR_INVALID:
		return "InstrInvalid";
	case MIR_INSTR_DEBUGBREAK:
		return "InstrDebugBreak";
	case MIR_INSTR_MSG:
		return "InstrMsg";
	case MIR_INSTR_BLOCK:
		return "InstrBlock";
	case MIR_INSTR_DECL_VAR:
		return "InstrDeclVar";
	case MIR_INSTR_DECL_MEMBER:
		return "InstrDeclMember";
	case MIR_INSTR_DECL_ARG:
		return "InstrDeclArg";
	case MIR_INSTR_CONST:
		return "InstrConst";
	case MIR_INSTR_LOAD:
		return "InstrLoad";
	case MIR_INSTR_STORE:
		return "InstrStore";
	case MIR_INSTR_BINOP:
		return "InstrBinop";
	case MIR_INSTR_RET:
		return "InstrRet";
	case MIR_INSTR_FN_PROTO:
		return "InstrFnProto";
	case MIR_INSTR_FN_GROUP:
		return "InstrFnGroup";
	case MIR_INSTR_CALL:
		return "InstrCall";
	case MIR_INSTR_DECL_REF:
		return "InstrDeclRef";
	case MIR_INSTR_DECL_DIRECT_REF:
		return "InstrDeclDirectRef";
	case MIR_INSTR_UNREACHABLE:
		return "InstrUnreachable";
	case MIR_INSTR_TYPE_FN:
		return "InstrTypeFn";
	case MIR_INSTR_TYPE_FN_GROUP:
		return "InstrTypeFnGroup";
	case MIR_INSTR_TYPE_STRUCT: {
		const struct mir_instr_type_struct *is = (struct mir_instr_type_struct *)instr;
		return is->is_union ? "InstrTypeUnion" : "InstrTypeStruct";
	}
	case MIR_INSTR_TYPE_ARRAY:
		return "InstrTypeArray";
	case MIR_INSTR_TYPE_SLICE:
		return "InstrTypeSlice";
	case MIR_INSTR_TYPE_DYNARR:
		return "InstrTypeDynArr";
	case MIR_INSTR_TYPE_VARGS:
		return "InstrTypeVArgs";
	case MIR_INSTR_COND_BR:
		return "InstrCondBr";
	case MIR_INSTR_BR:
		return "InstrBr";
	case MIR_INSTR_UNOP:
		return "InstrUnop";
	case MIR_INSTR_ARG:
		return "InstrArg";
	case MIR_INSTR_ELEM_PTR:
		return "InstrElemPtr";
	case MIR_INSTR_TYPE_PTR:
		return "InstrTypePtr";
	case MIR_INSTR_TYPE_POLY:
		return "InstrTypePoly";
	case MIR_INSTR_ADDROF:
		return "InstrAddrOf";
	case MIR_INSTR_MEMBER_PTR:
		return "InstrMemberPtr";
	case MIR_INSTR_CAST:
		return "InstrCast";
	case MIR_INSTR_SIZEOF:
		return "InstrSizeof";
	case MIR_INSTR_ALIGNOF:
		return "InstrAlignof";
	case MIR_INSTR_COMPOUND:
		return "InstrCompound";
	case MIR_INSTR_VARGS:
		return "InstrVArgs";
	case MIR_INSTR_TYPE_INFO:
		return "InstrTypeInfo";
	case MIR_INSTR_TYPEOF:
		return "InstrTypeOf";
	case MIR_INSTR_PHI:
		return "InstrPhi";
	case MIR_INSTR_TYPE_ENUM:
		return "InstrTypeEnum";
	case MIR_INSTR_DECL_VARIANT:
		return "InstrDeclVariant";
	case MIR_INSTR_TOANY:
		return "InstrToAny";
	case MIR_INSTR_SWITCH:
		return "InstrSwitch";
	case MIR_INSTR_SET_INITIALIZER:
		return "InstrSetInitializer";
	case MIR_INSTR_TEST_CASES:
		return "InstrTestCases";
	case MIR_INSTR_CALL_LOC:
		return "InstrCallLoc";
	case MIR_INSTR_UNROLL:
		return "InstrUnroll";
	case MIR_INSTR_USING:
		return "InstrUsing";
	case MIR_INSTR_DESIGNATOR:
		return "InstrDesignator";
	case MIR_INSTR_COND_INSERT:
		return "CondInsert";
	case MIR_INSTR_DEFER_INSERT:
		return "DeferInsert";
	case MIR_INSTR_DEFER:
		return "Defer";
	}

	return "UNKNOWN";
}

// =================================================================================================
// public
// =================================================================================================

struct id builtin_ids[_BUILTIN_ID_COUNT] = {
#define GEN_BUILTIN_IDS
#include "builtin.def"
#undef GEN_BUILTIN_IDS
};

bool mir_is_in_comptime_fn(struct mir_instr *instr) {
	struct mir_fn *owner_fn = mir_instr_owner_fn(instr);
	return owner_fn ? isflag(owner_fn->flags, FLAG_COMPTIME) : false;
}

str_t mir_get_fn_readable_name(struct mir_fn *fn) {
	bassert(fn);
	if (fn->id) {
		return fn->id->str;
	}
	return fn->linkage_name;
}

struct mir_fn *mir_get_callee(const struct mir_instr_call *call) {
	struct mir_const_expr_value *val = &call->callee->value;
	bassert(val->type && val->type->kind == MIR_TYPE_FN);
	struct mir_fn *fn = MIR_CEV_READ_AS(struct mir_fn *, val);
	bmagic_assert(fn);
	return fn;
}

static void _type2str(str_buf_t *buf, const struct mir_type *type, bool prefer_name) {
	if (!type) {
		str_buf_append(buf, cstr("<unknown>"));
		return;
	}

	if (type->user_id && prefer_name) {
		str_buf_append(buf, type->user_id->str);
		return;
	}

	switch (type->kind) {
	case MIR_TYPE_TYPE:
		str_buf_append(buf, cstr("type"));
		break;

	case MIR_TYPE_PLACEHOLDER:
		str_buf_append(buf, cstr("@placeholder"));
		break;

	case MIR_TYPE_SLICE: {
		const bool has_members = type->data.strct.members;
		str_buf_append(buf, cstr("[]"));

		if (has_members) {
			struct mir_type *tmp = mir_get_struct_elem_type(type, MIR_SLICE_PTR_INDEX);
			tmp                  = mir_deref_type(tmp);
			_type2str(buf, tmp, true);
		}
		break;
	}

	case MIR_TYPE_DYNARR: {
		const bool has_members = type->data.strct.members;
		str_buf_append(buf, cstr("[..]"));

		if (has_members) {
			struct mir_type *tmp = mir_get_struct_elem_type(type, MIR_SLICE_PTR_INDEX);
			tmp                  = mir_deref_type(tmp);
			_type2str(buf, tmp, true);
		}
		break;
	}

	case MIR_TYPE_VARGS: {
		const bool has_members = type->data.strct.members;
		str_buf_append(buf, cstr("..."));

		if (has_members) {
			struct mir_type *tmp = mir_get_struct_elem_type(type, MIR_SLICE_PTR_INDEX);
			tmp                  = mir_deref_type(tmp);
			_type2str(buf, tmp, true);
		}
		break;
	}

	case MIR_TYPE_STRUCT: {
		mir_members_t *members = type->data.strct.members;
		if (type->data.strct.is_union) {
			str_buf_append(buf, cstr("union{"));
		} else {
			str_buf_append(buf, cstr("struct{"));
		}
		for (usize i = 0; i < sarrlenu(members); ++i) {
			struct mir_member *member = sarrpeek(members, i);
			_type2str(buf, member->type, true);
			if (i < sarrlenu(members) - 1) str_buf_append(buf, cstr(", "));
		}
		str_buf_append(buf, cstr("}"));
		break;
	}

	case MIR_TYPE_ENUM: {
		mir_variants_t *variants = type->data.enm.variants;
		str_buf_append(buf, cstr("enum{"));
		for (usize i = 0; i < sarrlenu(variants); ++i) {
			struct mir_variant *variant = sarrpeek(variants, i);
			const str_t         name    = variant->id->str;
			str_buf_append_fmt(buf, "{str} :: {s64}", name, variant->value);
			if (i < sarrlenu(variants) - 1) str_buf_append(buf, cstr(", "));
		}
		str_buf_append(buf, cstr("}"));
		break;
	}

	case MIR_TYPE_FN: {
		str_buf_append(buf, cstr("fn("));
		mir_args_t *args = type->data.fn.args;
		for (usize i = 0; i < sarrlenu(args); ++i) {
			struct mir_arg *arg = sarrpeek(args, i);
			_type2str(buf, arg->type, true);
			if (i < sarrlenu(args) - 1) str_buf_append(buf, cstr(", "));
		}
		str_buf_append(buf, cstr(") "));
		_type2str(buf, type->data.fn.ret_type, true);
		break;
	}

	case MIR_TYPE_FN_GROUP: {
		str_buf_append(buf, cstr("fn{"));
		mir_types_t *variants = type->data.fn_group.variants;
		for (usize i = 0; i < sarrlenu(variants); ++i) {
			struct mir_type *it = sarrpeek(variants, i);
			_type2str(buf, it, true);
			if (i < sarrlenu(variants) - 1) str_buf_append(buf, cstr("; "));
		}
		str_buf_append(buf, cstr("} "));
		break;
	}

	case MIR_TYPE_PTR: {
		str_buf_append(buf, cstr("*"));
		_type2str(buf, mir_deref_type(type), prefer_name);
		break;
	}

	case MIR_TYPE_ARRAY: {
		str_buf_append_fmt(buf, "[{u64}]", (u64)type->data.array.len);
		_type2str(buf, type->data.array.elem_type, true);
		break;
	}

	default: {
		const str_t name = type->user_id ? type->user_id->str : cstr("<INVALID>");
		str_buf_append(buf, name);
	}
	}
}

#if BL_ASSERT_ENABLE
vm_stack_ptr_t _mir_cev_read(struct mir_const_expr_value *value) {
	bassert(value && "Attempt to read null value!");
	bassert(value->is_comptime && "Attempt to read non-comptime value!");
	bassert(value->data && "Invalid const expression data!");
	return value->data;
}
#endif

str_buf_t mir_type2str(const struct mir_type *type, bool prefer_name) {
	str_buf_t buf = get_tmp_str();
	_type2str(&buf, type, prefer_name);
	return buf;
}

static void provide_builtin_arch(struct context *ctx) {
	struct builtin_types *bt       = ctx->builtin_types;
	struct scope         *scope    = scope_create(ctx->scope_thread_local, SCOPE_TYPE_ENUM, ctx->assembly->gscope, NULL);
	mir_variants_t       *variants = arena_alloc(ctx->small_array_arena);
	static struct id      ids[static_arrlenu(arch_names)];
	for (usize i = 0; i < static_arrlenu(arch_names); ++i) {
		str_t name = make_str_from_c(arch_names[i]);
		name       = scdup2(ctx->string_cache, name);
		name       = str_toupper(name);

		struct mir_variant *variant = create_variant(ctx, id_init(&ids[i], name), bt->t_s32, i);
		sarrput(variants, variant);
		provide_builtin_variant(ctx, scope, variant);
	}

	struct mir_type *t_arch = create_type_enum(ctx,
	                                           .user_id   = &builtin_ids[BUILTIN_ID_ARCH_ENUM],
	                                           .scope     = scope,
	                                           .base_type = bt->t_s32,
	                                           .variants  = variants);

	provide_builtin_type(ctx, t_arch);
	add_builtin_global_int(ctx, &builtin_ids[BUILTIN_ID_ARCH], false, t_arch, ctx->assembly->target->triple.arch);
}

static void provide_builtin_os(struct context *ctx) {
	struct builtin_types *bt       = ctx->builtin_types;
	struct scope         *scope    = scope_create(ctx->scope_thread_local, SCOPE_TYPE_ENUM, ctx->assembly->gscope, NULL);
	mir_variants_t       *variants = arena_alloc(ctx->small_array_arena);
	static struct id      ids[static_arrlenu(os_names)];
	for (usize i = 0; i < static_arrlenu(os_names); ++i) {
		str_t name = make_str_from_c(os_names[i]);
		name       = scdup2(ctx->string_cache, name);
		name       = str_toupper(name);

		struct mir_variant *variant = create_variant(ctx, id_init(&ids[i], name), bt->t_s32, i);
		sarrput(variants, variant);
		provide_builtin_variant(ctx, scope, variant);
	}

	struct mir_type *t_os = create_type_enum(ctx,
	                                         .user_id   = &builtin_ids[BUILTIN_ID_PLATFORM_ENUM],
	                                         .scope     = scope,
	                                         .base_type = bt->t_s32,
	                                         .variants  = variants);

	provide_builtin_type(ctx, t_os);
	add_builtin_global_int(ctx, &builtin_ids[BUILTIN_ID_PLATFORM], false, t_os, ctx->assembly->target->triple.os);
}

static void provide_builtin_env(struct context *ctx) {
	struct builtin_types *bt       = ctx->builtin_types;
	struct scope         *scope    = scope_create(ctx->scope_thread_local, SCOPE_TYPE_ENUM, ctx->assembly->gscope, NULL);
	mir_variants_t       *variants = arena_alloc(ctx->small_array_arena);
	static struct id      ids[static_arrlenu(env_names)];
	for (usize i = 0; i < static_arrlenu(env_names); ++i) {
		str_t name = make_str_from_c(env_names[i]);
		name       = scdup2(ctx->string_cache, name);
		name       = str_toupper(name);

		struct mir_variant *variant = create_variant(ctx, id_init(&ids[i], name), bt->t_s32, i);
		sarrput(variants, variant);
		provide_builtin_variant(ctx, scope, variant);
	}

	struct mir_type *t_env = create_type_enum(ctx,
	                                          .user_id   = &builtin_ids[BUILTIN_ID_ENV_ENUM],
	                                          .scope     = scope,
	                                          .base_type = bt->t_s32,
	                                          .variants  = variants);
	provide_builtin_type(ctx, t_env);
	add_builtin_global_int(ctx, &builtin_ids[BUILTIN_ID_ENV], false, t_env, ctx->assembly->target->triple.env);
}

str_t get_intrinsic(const str_t name) {
	if (!name.len) return str_empty;

	// clang-format off
	static const str_t map[] = {
		cstr2("memmove.p0.p0.i64"),       cstr2("__intrinsic_memmove_p0_p0_i64"),
		cstr2("sin.f32"),                 cstr2("__intrinsic_sin_f32"),
		cstr2("sin.f64"),                 cstr2("__intrinsic_sin_f64"),
		cstr2("cos.f32"),                 cstr2("__intrinsic_cos_f32"),
		cstr2("cos.f64"),                 cstr2("__intrinsic_cos_f64"),
		cstr2("pow.f32"),                 cstr2("__intrinsic_pow_f32"),
		cstr2("pow.f64"),                 cstr2("__intrinsic_pow_f64"),
		cstr2("exp.f32"),                 cstr2("__intrinsic_exp_f32"),
		cstr2("exp.f64"),                 cstr2("__intrinsic_exp_f64"),
		cstr2("log.f32"),                 cstr2("__intrinsic_log_f32"),
		cstr2("log.f64"),                 cstr2("__intrinsic_log_f64"),
		cstr2("log2.f32"),                cstr2("__intrinsic_log2_f32"),
		cstr2("log2.f64"),                cstr2("__intrinsic_log2_f64"),
		cstr2("sqrt.f32"),                cstr2("__intrinsic_sqrt_f32"),
		cstr2("sqrt.f64"),                cstr2("__intrinsic_sqrt_f64"),
		cstr2("ceil.f32"),                cstr2("__intrinsic_ceil_f32"),
		cstr2("ceil.f64"),                cstr2("__intrinsic_ceil_f64"),
		cstr2("round.f32"),               cstr2("__intrinsic_round_f32"),
		cstr2("round.f64"),               cstr2("__intrinsic_round_f64"),
		cstr2("floor.f32"),               cstr2("__intrinsic_floor_f32"),
		cstr2("floor.f64"),               cstr2("__intrinsic_floor_f64"),
		cstr2("log10.f32"),               cstr2("__intrinsic_log10_f32"),
		cstr2("log10.f64"),               cstr2("__intrinsic_log10_f64"),
		cstr2("trunc.f32"),               cstr2("__intrinsic_trunc_f32"),
		cstr2("trunc.f64"),               cstr2("__intrinsic_trunc_f64"),

		// Custom ones, not part of LLVM.
		cstr2("atomic_rmw.i64"),          cstr2("__intrinsic_atomic_rmw_i64"),
		cstr2("atomic_rmw.i32"),          cstr2("__intrinsic_atomic_rmw_i32"),
		cstr2("atomic_rmw.i16"),          cstr2("__intrinsic_atomic_rmw_i16"),
		cstr2("atomic_rmw.i8"),           cstr2("__intrinsic_atomic_rmw_i8"),

		cstr2("atomic_load.i64"),         cstr2("__intrinsic_atomic_load_i64"),
		cstr2("atomic_load.i32"),         cstr2("__intrinsic_atomic_load_i32"),
		cstr2("atomic_load.i16"),         cstr2("__intrinsic_atomic_load_i16"),
		cstr2("atomic_load.i8"),          cstr2("__intrinsic_atomic_load_i8"),

		cstr2("atomic_store.i64"),        cstr2("__intrinsic_atomic_store_i64"),
		cstr2("atomic_store.i32"),        cstr2("__intrinsic_atomic_store_i32"),
		cstr2("atomic_store.i16"),        cstr2("__intrinsic_atomic_store_i16"),
		cstr2("atomic_store.i8"),         cstr2("__intrinsic_atomic_store_i8"),

		cstr2("atomic_cmpxchg.i64"),      cstr2("__intrinsic_atomic_cmpxchg_i64"),
		cstr2("atomic_cmpxchg.i32"),      cstr2("__intrinsic_atomic_cmpxchg_i32"),
		cstr2("atomic_cmpxchg.i16"),      cstr2("__intrinsic_atomic_cmpxchg_i16"),
		cstr2("atomic_cmpxchg.i8"),       cstr2("__intrinsic_atomic_cmpxchg_i8"),
	};
	// clang-format on

	for (usize i = 0; i < static_arrlenu(map); i += 2) {
		if (str_match(name, map[i])) return map[i + 1];
	}
	return str_empty;
}

void mir_arenas_init(struct mir_arenas *arenas, u32 owner_thread_index) {
	const usize instr_size = SIZEOF_MIR_INSTR;

#if BL_DEBUG_ENABLE
	static bool sizes_reported = false;
	if (!sizes_reported) {
		sizes_reported = true;
		blog("Size reports");
		blog("\tMIR instruction: %lluB", instr_size);
		blog("\tMIR function:    %lluB", sizeof(struct mir_fn));
#if BL_PLATFORM_LINUX && BL_COMPILER_GNUC
		static_assert(SIZEOF_MIR_INSTR <= 232, "MIR instruction size grown.");
		static_assert(sizeof(struct mir_fn) <= 280, "MIR function size grown.");
#endif
	}
#endif

	const s32 PREALLOC_BASE = 1024;

	arena_init(&arenas->instr, instr_size, ALIGNOF_MIR_INSTR, owner_thread_index == 0 ? PREALLOC_BASE * 10 : PREALLOC_BASE * 4, owner_thread_index, NULL);
	arena_init(&arenas->type, sizeof(struct mir_type), alignment_of(struct mir_type), owner_thread_index == 0 ? PREALLOC_BASE * 2 : PREALLOC_BASE, owner_thread_index, NULL);
	arena_init(&arenas->var, sizeof(struct mir_var), alignment_of(struct mir_var), PREALLOC_BASE * 2, owner_thread_index, NULL);
	arena_init(&arenas->fn_recipe, sizeof(struct mir_fn_recipe), alignment_of(struct mir_fn_recipe), PREALLOC_BASE, owner_thread_index, (arena_elem_dtor_t)&fn_poly_dtor);
	arena_init(&arenas->fn, sizeof(struct mir_fn), alignment_of(struct mir_fn), PREALLOC_BASE * 2, owner_thread_index, (arena_elem_dtor_t)&fn_dtor);
	arena_init(&arenas->member, sizeof(struct mir_member), alignment_of(struct mir_member), PREALLOC_BASE * 4, owner_thread_index, NULL);
	arena_init(&arenas->variant, sizeof(struct mir_variant), alignment_of(struct mir_variant), PREALLOC_BASE * 4, owner_thread_index, NULL);
	arena_init(&arenas->arg, sizeof(struct mir_arg), alignment_of(struct mir_arg), PREALLOC_BASE * 2, owner_thread_index, NULL);
	arena_init(&arenas->fn_group, sizeof(struct mir_fn_group), alignment_of(struct mir_fn_group), PREALLOC_BASE, owner_thread_index, NULL);
	arena_init(&arenas->codegen, sizeof(struct mir_codegen), alignment_of(struct mir_codegen), PREALLOC_BASE, owner_thread_index, NULL);
	arena_init(&arenas->fn_dyncall, sizeof(struct mir_fn_dyncall), alignment_of(struct mir_fn_dyncall), PREALLOC_BASE, owner_thread_index, NULL);
	arena_init(&arenas->fn_instance, sizeof(struct mir_fn_instance), alignment_of(struct mir_fn_instance), PREALLOC_BASE, owner_thread_index, NULL);
}

void mir_arenas_terminate(struct mir_arenas *arenas) {
	arena_terminate(&arenas->fn);
	arena_terminate(&arenas->instr);
	arena_terminate(&arenas->member);
	arena_terminate(&arenas->type);
	arena_terminate(&arenas->var);
	arena_terminate(&arenas->variant);
	arena_terminate(&arenas->arg);
	arena_terminate(&arenas->fn_group);
	arena_terminate(&arenas->fn_recipe);
	arena_terminate(&arenas->fn_dyncall);
	arena_terminate(&arenas->fn_instance);
	arena_terminate(&arenas->codegen);
}

static void init_context(struct context *ctx, struct assembly *assembly) {
	memset(ctx, 0, sizeof(struct context));

	ctx->assembly      = assembly;
	ctx->debug_mode    = assembly->target->opt == ASSEMBLY_OPT_DEBUG;
	ctx->builtin_types = &assembly->builtin_types;
	ctx->vm            = &assembly->vm;
	ctx->mir           = &assembly->mir;
	ctx->analyze       = &assembly->mir.analyze;

	const u32 thread_index = get_worker_index();

	ctx->mir_arenas         = &assembly->thread_local_contexts[thread_index].mir_arenas;
	ctx->scope_thread_local = &assembly->thread_local_contexts[thread_index].scope_thread_local;
	ctx->small_array_arena  = &assembly->thread_local_contexts[thread_index].small_array;
	ctx->string_cache       = &assembly->thread_local_contexts[thread_index].string_cache;

	ctx->codegen                      = duplicate_codegen(ctx, NULL);
	ctx->codegen->current_scope_layer = SCOPE_DEFAULT_LAYER;
}

static void terminate_context(struct context *UNUSED(ctx)) {
}

static void initialize_builtins(struct assembly *assembly) {
	struct context ctx;
	init_context(&ctx, assembly);

	struct builtin_types *bt   = &assembly->builtin_types;
	bt->t_s8                   = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_S8], 8, true);
	bt->t_s16                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_S16], 16, true);
	bt->t_s32                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_S32], 32, true);
	bt->t_s64                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_S64], 64, true);
	bt->t_u8                   = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_U8], 8, false);
	bt->t_u16                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_U16], 16, false);
	bt->t_u32                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_U32], 32, false);
	bt->t_u64                  = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_U64], 64, false);
	bt->t_usize                = create_type_int(&ctx, &builtin_ids[BUILTIN_ID_TYPE_USIZE], 64, false);
	bt->t_bool                 = create_type_bool(&ctx);
	bt->t_f32                  = create_type_real(&ctx, &builtin_ids[BUILTIN_ID_TYPE_F32], 32);
	bt->t_f64                  = create_type_real(&ctx, &builtin_ids[BUILTIN_ID_TYPE_F64], 64);
	bt->t_dummy_ptr            = create_type_ptr(&ctx, bt->t_u8);
	bt->t_type                 = create_type_type(&ctx);
	bt->t_scope                = create_type_named_scope(&ctx);
	bt->t_void                 = create_type_void(&ctx);
	bt->t_u8_ptr               = create_type_ptr(&ctx, bt->t_u8);
	bt->t_string               = create_type_struct_dynarr(&ctx, MIR_TYPE_STRING, &builtin_ids[BUILTIN_ID_TYPE_STRING], bt->t_u8_ptr);
	bt->t_string_literal       = create_type_slice(&ctx, MIR_TYPE_SLICE, NULL, bt->t_u8_ptr, true);
	bt->t_resolve_type_fn      = create_type_fn(&ctx, &(create_type_fn_args_t){.ret_type = bt->t_type});
	bt->t_resolve_bool_expr_fn = create_type_fn(&ctx, &(create_type_fn_args_t){.ret_type = bt->t_bool});
	bt->t_placeholer           = create_type_placeholder(&ctx);
	bt->t_inferred             = create_type_inferred(&ctx);

	provide_builtin_arch(&ctx);
	provide_builtin_os(&ctx);
	provide_builtin_env(&ctx);

	// Provide types into global scope
	provide_builtin_type(&ctx, bt->t_type);
	provide_builtin_type(&ctx, bt->t_s8);
	provide_builtin_type(&ctx, bt->t_s16);
	provide_builtin_type(&ctx, bt->t_s32);
	provide_builtin_type(&ctx, bt->t_s64);
	provide_builtin_type(&ctx, bt->t_u8);
	provide_builtin_type(&ctx, bt->t_u16);
	provide_builtin_type(&ctx, bt->t_u32);
	provide_builtin_type(&ctx, bt->t_u64);
	provide_builtin_type(&ctx, bt->t_usize);
	provide_builtin_type(&ctx, bt->t_bool);
	provide_builtin_type(&ctx, bt->t_f32);
	provide_builtin_type(&ctx, bt->t_f64);
	provide_builtin_type(&ctx, bt->t_string);

	// Add IS_DEBUG immutable into the global scope to provide information about enabled
	// debug mode.
	add_builtin_global_bool(&ctx, &builtin_ids[BUILTIN_ID_IS_DEBUG], false, ctx.debug_mode);

	// Add IS_ASSERT immutable into the global scope to provide information about enabled
	// assert mode.
	add_builtin_global_bool(&ctx, &builtin_ids[BUILTIN_ID_IS_ASSERT], false, is_assert_enabled(ctx.assembly));

	// Add IS_COMPTIME_RUN immutable into the global scope to provide information about compile
	// time run (application is explicitly executed using interpreter). This is true also for
	// evaluation in comptime functions.
	assembly->is_comptime_run = add_builtin_global_bool(&ctx, &builtin_ids[BUILTIN_ID_IS_COMPTIME_RUN], true, false);

	// Add IS_COMPTIME immutable into the global scope this variable is overriden to true in scope
	// of comptime functions.
	assembly->is_comptime = add_builtin_global_bool(&ctx, &builtin_ids[BUILTIN_ID_IS_COMPTIME], true, false);

	// Compiler version.
	add_builtin_global_int(&ctx, &builtin_ids[BUILTIN_ID_BLC_VER_MAJOR], false, bt->t_s32, BL_VERSION_MAJOR);
	add_builtin_global_int(&ctx, &builtin_ids[BUILTIN_ID_BLC_VER_MINOR], false, bt->t_s32, BL_VERSION_MINOR);
	add_builtin_global_int(&ctx, &builtin_ids[BUILTIN_ID_BLC_VER_PATCH], false, bt->t_s32, BL_VERSION_PATCH);

	// Register all compiler builtin helper functions to report eventual collisions with user
	// code.
	for (u32 i = BUILTIN_ID_SIZEOF; i < static_arrlenu(builtin_ids); ++i) {
		register_symbol(&ctx, NULL, &builtin_ids[i], ctx.assembly->gscope, true);
	}

	terminate_context(&ctx);
}

void mir_init(struct assembly *assembly) {
	struct mir *mir = &assembly->mir;

	mir->type_cache = NULL;
	tbl_init(mir->type_cache, 2048);
	tbl_init(mir->rtti_table, 2048);
	tbl_init(mir->analyze.skipped_instructions, 1024);
	arrsetcap(mir->global_instrs, 4096);
	arrsetcap(mir->exported_instrs, 256);
	arrsetcap(mir->analyze.usage_check_arr, 256);
	arrsetcap(mir->analyze.stack[0], 256);
	arrsetcap(mir->analyze.stack[1], 256);

	mtx_init(&mir->analyze.stack_lock, mtx_plain);

	const u32 thread_index     = get_worker_index();
	mir->analyze.unnamed_entry = scope_create_entry(&assembly->thread_local_contexts[thread_index].scope_thread_local, .kind = SCOPE_ENTRY_UNNAMED, .is_builtin = true);

	mtx_init(&mir->type_cache_lock, mtx_recursive);
	spl_init(&mir->global_instrs_lock);
	spl_init(&mir->rtti_table_lock);
	spl_init(&mir->exported_instrs_lock);

	initialize_builtins(assembly);
}

void mir_terminate(struct assembly *assembly) {
	struct mir *mir = &assembly->mir;

	mtx_destroy(&mir->type_cache_lock);
	spl_destroy(&mir->global_instrs_lock);
	spl_destroy(&mir->rtti_table_lock);
	spl_destroy(&mir->exported_instrs_lock);

	tbl_free(mir->rtti_table);
	arrfree(mir->global_instrs);
	arrfree(mir->exported_instrs);
	tbl_free(mir->type_cache);

	mtx_destroy(&mir->analyze.stack_lock);

	arrfree(mir->analyze.stack[0]);
	arrfree(mir->analyze.stack[1]);
	tbl_free(mir->analyze.skipped_instructions);
	tbl_free(mir->analyze.waiting);
	arrfree(mir->analyze.usage_check_arr);
	sarrfree(&mir->analyze.incomplete_rtti);
	sarrfree(&mir->analyze.complete_check_type_stack);
}

struct mir_var *mir_get_rtti(struct assembly *assembly, struct mir_type *type) {
	bassert(type);
	spl_lock(&assembly->mir.rtti_table_lock);
	struct mir_var *result = get_rtti_no_lock(assembly, type);
	spl_unlock(&assembly->mir.rtti_table_lock);
	return result;
}

void mir_unit_run(struct assembly *assembly, struct unit *unit) {
	zone();
	runtime_measure_begin(mir_unit);
	struct context ctx;
	init_context(&ctx, assembly);
	ast(&ctx, unit->ast);
	terminate_context(&ctx);
	batomic_fetch_add_s32(&assembly->stats.mir_generate_ms, runtime_measure_end(mir_unit));
	return_zone();
}

struct context *current_context = NULL;

void mir_analyze_run(struct assembly *assembly) {
	runtime_measure_begin(mir_analyze);
	zone();

	// Analyze pass
	struct context ctx;
	init_context(&ctx, assembly);

	current_context = &ctx;

	// Register user-defined constants.
	const struct target *target = assembly->target;
	for (u32 i = 0; i < arrlenu(target->user_defines); ++i) {
		struct assembly_user_define *def = &target->user_defines[i];
		switch (def->type) {
		case USER_DEFINE_TYPE_INT:
			add_global_int(&ctx, &def->id, def->node, false, false, ctx.builtin_types->t_s32, def->value);
			break;
		case USER_DEFINE_TYPE_BOOL:
			add_global_bool(&ctx, &def->id, def->node, false, false, (bool)def->value);
			break;
		}
	}
	if (builder.errorc) goto DONE;

	analyze(&ctx);
	if (builder.errorc) goto DONE;

	bassert(arrlen(ctx.analyze->stack[0]) == 0 && arrlen(ctx.analyze->stack[1]) == 0);
	analyze_report_skipped(&ctx);
	if (builder.errorc) goto DONE;

	analyze_report_unresolved(&ctx);
	if (builder.errorc) goto DONE;

	analyze_report_unused(&ctx);

	blog("Analyze queue push count: %i", push_count);

DONE:
	batomic_fetch_add_s32(&assembly->stats.mir_analyze_ms, runtime_measure_end(mir_analyze));
#if BL_DEBUG_ENABLE
	// Emit mir in debug mode even in case compilation failed.
	if (assembly->target->emit_mir && builder.errorc) {
		mir_writer_run(assembly);
	}
#endif

	if (!builder.options->do_cleanup_when_done) return_zone();
	current_context = NULL;
	terminate_context(&ctx);
	return_zone();
}

//
// Comptime API
//

BL_EXPORT struct mir_type *__create_enum_type(char *names_ptr[], s64 names_len) {
	if (names_len < 1) babort("Invalid number of enum variants (%lld) provided to '__create_enum_type'.", names_len);

	bassert(current_context);
	struct context       *ctx = current_context;
	struct builtin_types *bt  = ctx->builtin_types;

	struct id *ids = bmalloc(sizeof(*ids) * names_len); // @Leaks

	struct scope   *scope    = scope_create(ctx->scope_thread_local, SCOPE_TYPE_ENUM, ctx->assembly->gscope, NULL);
	mir_variants_t *variants = arena_alloc(ctx->small_array_arena);
	for (s64 i = 0; i < names_len; ++i) {
		str_t               name    = scdup2(ctx->string_cache, make_str_from_c(names_ptr[i]));
		struct mir_variant *variant = create_variant(ctx, id_init(&ids[i], name), bt->t_s32, i);
		sarrput(variants, variant);
		provide_builtin_variant(ctx, scope, variant);
	}

	return create_type_enum(ctx, .scope = scope, .base_type = bt->t_s32, .variants = variants);
}

BL_EXPORT struct mir_type *__get_struct_member_type(struct mir_type *type, s64 index) {
	bmagic_assert(type);
	return mir_get_struct_elem_type(type, (usize)index);
}
