/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * A shader made small for one content of a constant buffer.
 *
 * CoreAnimation's generic fragment shader is 25,631 NIR instructions, and a configuration of
 * it a few dozen, some hundreds at most. Cloning it and running Mesa's passes over the clone
 * until they stop costs the time of the 25,631, over and over. This walks the kept
 * NIR instead, the way the shader would run, with the configuration known: what is constant is
 * computed, an `if` on a constant is replaced by the side it takes, a loop whose exits are on
 * constants is run iteration by iteration, and the rest is copied, in order, into a new shader.
 * A block the configuration does not reach is never looked at, so the cost follows the result
 * and not the generic shader. The caller then runs the same passes as before on the small one.
 *
 * What is known of a value of the kept NIR (struct value) is, for each of its components,
 * whether it is constant, and the constant; and the instruction of the new shader that holds
 * it, when one was made. Constants are not copied where they are found: one is put at the top
 * of the new shader when something copied reads it. The arithmetic is nir_eval_const_opcode's,
 * which is what nir_opt_constant_folding uses, under the same float controls.
 *
 * The walk is in the program's order and a value is overwritten each time its instruction is
 * walked again (the next iteration of a loop), so the table always holds what the program
 * would see: NIR's SSA dominance is what makes that enough.
 *
 * Nothing here guesses. An instruction this does not know, a loop that stops on something the
 * configuration does not decide, one that runs for longer than the driver would unroll: each
 * refuses the whole shader with a sentence, and the caller makes the variant the old way.
 */

#include "air_specialize.h"

#include <math.h>

#include "nir_builder.h"
#include "nir_constant_expressions.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "util/ralloc.h"

/* The most instructions one result is given: a configuration of bytes that mean nothing may
 * unroll into far more than any real one, and Mesa's own unrolling would have stopped. */
#define MAX_COPIED 20000

/* The most iterations of one loop, for a driver that does not say. */
#define MAX_ITERATIONS 32

/* What is known of one value of the kept NIR. */
struct value {
   nir_def *def;                 /* in the new shader, or NULL: nothing copied reads it yet */
   const nir_const_value *c;     /* the components in `known`, or NULL when it is 0 */
   nir_component_mask_t known;   /* the components that are constant */
   bool undef;                   /* the whole of it is undefined */
};

struct air_specializer {
   nir_shader *kept;
   nir_function_impl *impl;
   nir_shader *empty;            /* the kept shader without its instructions */
   unsigned ubo_index, size;
   unsigned max_iterations;

   /* The kept shader's variables, in the order nir_shader_clone() gives `empty`'s: its
    * globals, then the locals some instruction names. A variable's index is its place here. */
   unsigned num_vars;

   struct value *values;         /* impl->ssa_alloc of them */
   nir_variable **vars;          /* num_vars: each one's copy in the shader being made */
};

/* One air_specialize(). */
struct walk {
   struct air_specializer *spec;
   nir_builder b;
   linear_ctx *constants;
   const uint8_t *bytes;
   nir_instr *top;               /* the new shader's first instruction: constants go before it */

   /* How the walk reached the block it is about to enter: from the end of `from`, or, after an
    * `if` that was copied, from both its sides. */
   nir_block *from;
   nir_block *from_else;   /* NULL but after a copied `if` */
   nir_block *new_then, *new_else;

   struct air_specialize_stats stats;
   const char *why;
};

/* How a list of blocks, ifs and loops ended. */
enum flow {
   FLOW_NEXT,        /* at its end */
   FLOW_BREAK,       /* at a jump out of the loop around it... */
   FLOW_CONTINUE,    /* ...or to its next iteration */
   FLOW_REFUSED,     /* the walk stops: walk->why */
};

static nir_component_mask_t
all_of(nir_def *def)
{
   return nir_component_mask(def->num_components);
}

static struct value *
value_of(struct walk *w, nir_def *def)
{
   return &w->spec->values[def->index];
}

static bool
is_constant(struct walk *w, nir_def *def)
{
   return value_of(w, def)->known == all_of(def);
}

/* The constant of one component, which the caller knows is known. */
static nir_const_value
component(struct walk *w, nir_def *def, unsigned c)
{
   return value_of(w, def)->c[c];
}

static nir_const_value *
new_constant(struct walk *w)
{
   return linear_zalloc_array(w->constants, nir_const_value, NIR_MAX_VEC_COMPONENTS);
}

static void
refuse(struct walk *w, const char *why)
{
   if (!w->why)
      w->why = why;
}

/* A constant that is not a number may not be read. NIR's passes are free to answer anything for
 * a clamp of one (min(max(NaN, 0), 1) is 0, or 1, by the order they come in), so the shader made
 * here and the slow way's could then draw two different things. CoreAnimation's generic shader
 * has such a constant, and answers with it to the numbers it has no case for (the texture
 * functions 27 to 51, for instance), so what a layer really asks for does not come here. */
static void
refuse_nan(struct walk *w, nir_const_value c, unsigned bit_size)
{
   if (bit_size == 16 ? (c.u16 & 0x7fff) > 0x7c00
                      : bit_size == 32 ? (c.u32 & 0x7fffffff) > 0x7f800000
                                       : bit_size == 64 && isnan(c.f64))
      refuse(w, "a constant that is not a number");
}

/* `kept`'s value in the new shader, for an instruction being copied to read. */
static nir_def *
use(struct walk *w, nir_def *kept)
{
   struct value *v = value_of(w, kept);
   if (v->def)
      return v->def;

   /* A constant, or undefined: made at the top, where it reaches every use there may be. */
   nir_cursor here = w->b.cursor;
   w->b.cursor = nir_before_instr(w->top);
   if (v->undef) {
      v->def = nir_undef(&w->b, kept->num_components, kept->bit_size);
   } else {
      assert(v->known == all_of(kept));
      for (unsigned c = 0; c < kept->num_components; c++)
         refuse_nan(w, v->c[c], kept->bit_size);
      v->def = nir_build_imm(&w->b, kept->num_components, kept->bit_size, v->c);
   }
   w->b.cursor = here;
   w->stats.copied++;
   return v->def;
}

static bool
use_src(nir_src *src, void *data)
{
   src->ssa = use(data, src->ssa);
   return true;
}

/* Copy one instruction to the walk's place, its sources replaced by what they are there. */
static nir_instr *
copy(struct walk *w, nir_instr *kept)
{
   nir_instr *instr = nir_instr_clone(w->b.shader, kept);
   nir_foreach_src(instr, use_src, w);
   nir_builder_instr_insert(&w->b, instr);
   w->stats.copied++;
   return instr;
}

/* -- Arithmetic -- */

/* Compute one operation on constants, `num_components` of it. */
static void
evaluate(struct walk *w, nir_alu_instr *alu, unsigned bit_size,
         nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS],
         unsigned num_components, nir_const_value *dest)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   nir_const_value *srcs[NIR_ALU_MAX_INPUTS];
   for (unsigned i = 0; i < info->num_inputs; i++) {
      srcs[i] = src[i];
      if (nir_alu_type_get_base_type(info->input_types[i]) != nir_type_float)
         continue;
      for (unsigned c = 0; c < nir_ssa_alu_instr_src_components(alu, i); c++)
         refuse_nan(w, src[i][c], alu->src[i].src.ssa->bit_size);
   }
   nir_eval_const_opcode(alu->op, dest, NULL, num_components, bit_size, srcs,
                         w->spec->kept->info.float_controls_execution_mode);
}

/* The bit size nir_eval_const_opcode wants: that of the operation's unsized operands. */
static unsigned
unsized_bits(nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   if (!nir_alu_type_get_type_size(info->output_type))
      return alu->def.bit_size;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      if (!nir_alu_type_get_type_size(info->input_types[i]))
         return alu->src[i].src.ssa->bit_size;
   }
   return 32;
}

/* The value of `alu` is its source `i`, as it is swizzled. */
static void
walk_alias(struct walk *w, nir_alu_instr *alu, unsigned i)
{
   nir_def *src = alu->src[i].src.ssa;
   struct value from = *value_of(w, src);
   struct value *v = value_of(w, &alu->def);
   bool identity = src->num_components == alu->def.num_components;
   for (unsigned c = 0; identity && c < alu->def.num_components; c++)
      identity = alu->src[i].swizzle[c] == c;
   if (identity) {
      *v = from;
      return;
   }

   struct value to = { .undef = from.undef };
   nir_const_value *constant = NULL;
   for (unsigned c = 0; c < alu->def.num_components; c++) {
      unsigned s = alu->src[i].swizzle[c];
      if (!(from.known & BITFIELD_BIT(s)))
         continue;
      if (!constant)
         constant = new_constant(w);
      constant[c] = from.c[s];
      to.known |= BITFIELD_BIT(c);
   }
   to.c = constant;
   if (to.known != all_of(&alu->def) && !to.undef) {
      nir_alu_src asrc = { .src = nir_src_for_ssa(use(w, src)) };
      memcpy(asrc.swizzle, alu->src[i].swizzle, sizeof(asrc.swizzle));
      nir_alu_instr *mov = nir_alu_instr_create(w->b.shader, nir_op_mov);
      mov->src[0] = asrc;
      nir_def_init(&mov->instr, &mov->def, alu->def.num_components, alu->def.bit_size);
      nir_builder_instr_insert(&w->b, &mov->instr);
      w->stats.copied++;
      to.def = &mov->def;
   }
   *v = to;
}

/* Whether each component of a boolean `and` has a false, or of an `or` a true. */
static bool
absorbed(struct walk *w, nir_alu_instr *alu)
{
   if ((alu->op != nir_op_iand && alu->op != nir_op_ior) || alu->def.bit_size != 1)
      return false;
   for (unsigned c = 0; c < alu->def.num_components; c++) {
      bool found = false;
      for (unsigned i = 0; !found && i < 2; i++) {
         const struct value *s = value_of(w, alu->src[i].src.ssa);
         unsigned at = alu->src[i].swizzle[c];
         found = (s->known & BITFIELD_BIT(at)) && s->c[at].b == (alu->op == nir_op_ior);
      }
      if (!found)
         return false;
   }
   return true;
}

static void
walk_alu(struct walk *w, nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   nir_component_mask_t all = all_of(&alu->def);
   nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS];
   struct value to = { 0 };

   if (alu->op == nir_op_mov) {
      walk_alias(w, alu, 0);
      return;
   }
   /* A selection the configuration makes: the side it takes, and the other is not read. */
   if (alu->op == nir_op_bcsel) {
      nir_def *cond = alu->src[0].src.ssa;
      const struct value *cv = value_of(w, cond);
      bool same = true, take = false;
      for (unsigned c = 0; same && c < alu->def.num_components; c++) {
         unsigned s = alu->src[0].swizzle[c];
         same = (cv->known & BITFIELD_BIT(s)) && (c == 0 || cv->c[s].b == take);
         if (same)
            take = cv->c[s].b;
      }
      if (same) {
         walk_alias(w, alu, take ? 1 : 2);
         return;
      }
   }

   if (nir_op_is_vec(alu->op)) {
      /* A vector put together: each component is known or not by itself. */
      nir_const_value *constant = NULL;
      for (unsigned c = 0; c < alu->def.num_components; c++) {
         const struct value *s = value_of(w, alu->src[c].src.ssa);
         unsigned at = alu->src[c].swizzle[0];
         if (!(s->known & BITFIELD_BIT(at)))
            continue;
         if (!constant)
            constant = new_constant(w);
         constant[c] = s->c[at];
         to.known |= BITFIELD_BIT(c);
      }
      to.c = constant;
   } else if (absorbed(w, alu)) {
      /* `x and false`, `x or true`: what is not known does not matter. */
      nir_const_value *constant = new_constant(w);
      for (unsigned c = 0; c < alu->def.num_components; c++)
         constant[c].b = alu->op == nir_op_ior;
      to.c = constant;
      to.known = all;
   } else {
      /* Arithmetic: all of it or nothing, as nir_opt_constant_folding does it. A result known
       * in one component only would be right too, and is not kept: the shader would be, here
       * and there, a little smaller than the slow way's, and no longer the same one, which is
       * what tests/test_air_variant_specialize.py compares. */
      bool known = true;
      for (unsigned i = 0; known && i < info->num_inputs; i++) {
         const struct value *s = value_of(w, alu->src[i].src.ssa);
         for (unsigned c = 0; known && c < nir_ssa_alu_instr_src_components(alu, i); c++) {
            known = s->known & BITFIELD_BIT(alu->src[i].swizzle[c]);
            if (known)
               src[i][c] = s->c[alu->src[i].swizzle[c]];
         }
      }
      if (known) {
         nir_const_value *constant = new_constant(w);
         evaluate(w, alu, unsized_bits(alu), src, alu->def.num_components, constant);
         to.c = constant;
         to.known = all;
      }
   }

   if (to.known != all)
      to.def = nir_instr_def(copy(w, &alu->instr));
   *value_of(w, &alu->def) = to;
}

/* -- The other instructions -- */

/* A load of the known buffer: its bytes, little-endian, as air_metal.c's
 * config_fold_load_ubo() reads them. */
static bool
walk_known_load(struct walk *w, nir_intrinsic_instr *intr)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo || !is_constant(w, intr->src[0].ssa))
      return false;
   if (nir_const_value_as_uint(component(w, intr->src[0].ssa, 0),
                               intr->src[0].ssa->bit_size) != w->spec->ubo_index)
      return false;
   if (!is_constant(w, intr->src[1].ssa)) {
      refuse(w, "a load of the configuration at an offset that is not constant");
      return true;
   }
   uint64_t at = nir_const_value_as_uint(component(w, intr->src[1].ssa, 0),
                                         intr->src[1].ssa->bit_size);
   unsigned bytes = intr->def.bit_size / 8;
   if (bytes == 0 || at + (uint64_t)bytes * intr->def.num_components > w->spec->size) {
      refuse(w, "a load past the configuration's end");
      return true;
   }
   nir_const_value *constant = new_constant(w);
   for (unsigned c = 0; c < intr->def.num_components; c++) {
      uint64_t raw = 0;
      for (unsigned k = 0; k < bytes; k++)
         raw |= (uint64_t)w->bytes[at + c * bytes + k] << (8 * k);
      constant[c] = nir_const_value_for_raw_uint(raw, intr->def.bit_size);
   }
   *value_of(w, &intr->def) = (struct value){ .c = constant, .known = all_of(&intr->def) };
   return true;
}

static void
walk_instr(struct walk *w, nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu:
      walk_alu(w, nir_instr_as_alu(instr));
      return;
   case nir_instr_type_load_const: {
      nir_load_const_instr *lc = nir_instr_as_load_const(instr);
      *value_of(w, &lc->def) = (struct value){ .c = lc->value, .known = all_of(&lc->def) };
      return;
   }
   case nir_instr_type_undef: {
      nir_undef_instr *undef = nir_instr_as_undef(instr);
      *value_of(w, &undef->def) = (struct value){ .undef = true };
      return;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (walk_known_load(w, intr))
         return;
      nir_instr *made = copy(w, instr);
      if (nir_intrinsic_infos[intr->intrinsic].has_dest)
         *value_of(w, &intr->def) = (struct value){ .def = nir_instr_def(made) };
      return;
   }
   case nir_instr_type_tex:
      *value_of(w, &nir_instr_as_tex(instr)->def) =
         (struct value){ .def = nir_instr_def(copy(w, instr)) };
      return;
   case nir_instr_type_deref: {
      nir_deref_instr *made = nir_instr_as_deref(copy(w, instr));
      if (made->deref_type == nir_deref_type_var)
         made->var = w->spec->vars[made->var->index];
      *value_of(w, &nir_instr_as_deref(instr)->def) =
         (struct value){ .def = &made->def };
      return;
   }
   default:
      refuse(w, "an instruction of a kind this does not copy");
      return;
   }
}

/* -- Phis -- */

static nir_def *
phi_source(nir_phi_instr *phi, nir_block *pred)
{
   nir_foreach_phi_src(src, phi) {
      if (src->pred == pred)
         return src->src.ssa;
   }
   return NULL;
}

/* The phis of a block reached one way: each is its source from there. They are read before
 * any is written, for a loop's may name each other. */
static void
walk_phis(struct walk *w, nir_block *block)
{
   struct value stack[32], *read = stack;
   unsigned count = 0, n = 0;
   nir_foreach_phi(phi, block)
      count++;
   if (count > ARRAY_SIZE(stack))
      read = linear_alloc_array(w->constants, struct value, count);
   nir_foreach_phi(phi, block) {
      nir_def *src = phi_source(phi, w->from);
      if (!src) {
         refuse(w, "a phi with no source for the way it was reached");
         return;
      }
      read[n++] = *value_of(w, src);
   }
   n = 0;
   nir_foreach_phi(phi, block)
      *value_of(w, &phi->def) = read[n++];
}

/* One phi after a copied `if`, whose sides both reach it. */
static void
walk_merge(struct walk *w, nir_phi_instr *phi)
{
   nir_def *a = phi_source(phi, w->from), *b = phi_source(phi, w->from_else);
   if (!a || !b) {
      refuse(w, "a phi with no source for the way it was reached");
      return;
   }
   const struct value va = *value_of(w, a), vb = *value_of(w, b);
   struct value to = { 0 };

   if (va.undef && vb.undef) {
      to.undef = true;
   } else if (va.def && va.def == vb.def) {
      to = va;
   } else if ((va.undef && vb.known == all_of(b)) || (vb.undef && va.known == all_of(a))) {
      /* (undefined on one side: the other's, as nir_opt_remove_phis says) */
      to = va.undef ? vb : va;
   } else {
      bool same = va.known == all_of(a) && vb.known == all_of(b);
      for (unsigned c = 0; same && c < phi->def.num_components; c++)
         same = nir_const_value_as_uint(va.c[c], phi->def.bit_size) ==
                nir_const_value_as_uint(vb.c[c], phi->def.bit_size);
      if (same) {
         to = va;
      } else {
         nir_def *da = use(w, a), *db = use(w, b);
         nir_phi_instr *made = nir_phi_instr_create(w->b.shader);
         nir_phi_instr_add_src(made, w->new_then, da);
         nir_phi_instr_add_src(made, w->new_else, db);
         nir_def_init(&made->instr, &made->def, phi->def.num_components, phi->def.bit_size);
         nir_builder_instr_insert(&w->b, &made->instr);
         w->stats.copied++;
         to.def = &made->def;
      }
   }
   *value_of(w, &phi->def) = to;
}

/* -- Control flow -- */

static enum flow walk_list(struct walk *w, struct exec_list *list);

static enum flow
walk_block(struct walk *w, nir_block *block)
{
   if (w->from_else) {
      nir_foreach_phi(phi, block)
         walk_merge(w, phi);
   } else {
      walk_phis(w, block);
   }
   w->from_else = NULL;

   enum flow flow = FLOW_NEXT;
   nir_foreach_instr(instr, block) {
      w->stats.visited++;
      if (instr->type == nir_instr_type_phi)
         continue;
      if (instr->type == nir_instr_type_jump) {
         nir_jump_type jump = nir_instr_as_jump(instr)->type;
         if (jump == nir_jump_break)
            flow = FLOW_BREAK;
         else if (jump == nir_jump_continue)
            flow = FLOW_CONTINUE;
         else
            refuse(w, "a jump that is neither a break nor a continue");
         break;
      }
      walk_instr(w, instr);
      if (w->why)
         break;
   }
   w->from = block;
   if (w->stats.copied > MAX_COPIED)
      refuse(w, "more instructions than a configuration's shader should have");
   return w->why ? FLOW_REFUSED : flow;
}

static enum flow
walk_if(struct walk *w, nir_if *nif)
{
   nir_def *cond = nif->condition.ssa;
   if (is_constant(w, cond))
      return walk_list(w, component(w, cond, 0).b ? &nif->then_list : &nif->else_list);

   nir_if *made = nir_push_if(&w->b, use(w, cond));
   made->control = nif->control;
   nir_block *from[2];
   nir_block *end[2];
   for (unsigned side = 0; side < 2; side++) {
      if (side == 1)
         nir_push_else(&w->b, made);
      enum flow flow = walk_list(w, side == 0 ? &nif->then_list : &nif->else_list);
      if (flow == FLOW_BREAK || flow == FLOW_CONTINUE)
         refuse(w, "a loop that stops on something the configuration does not decide");
      if (w->why)
         return FLOW_REFUSED;
      from[side] = w->from;
      end[side] = nir_cursor_current_block(w->b.cursor);
   }
   nir_pop_if(&w->b, made);
   w->from = from[0];
   w->from_else = from[1];
   w->new_then = end[0];
   w->new_else = end[1];
   return FLOW_NEXT;
}

static enum flow
walk_loop(struct walk *w, nir_loop *loop)
{
   for (unsigned i = 0; i <= w->spec->max_iterations; i++) {
      switch (walk_list(w, &loop->body)) {
      case FLOW_NEXT:
      case FLOW_CONTINUE:
         break;
      case FLOW_BREAK:
         return FLOW_NEXT;
      case FLOW_REFUSED:
         return FLOW_REFUSED;
      }
   }
   refuse(w, "a loop of more iterations than the driver unrolls");
   return FLOW_REFUSED;
}

static enum flow
walk_list(struct walk *w, struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      enum flow flow;
      switch (node->type) {
      case nir_cf_node_block:
         flow = walk_block(w, nir_cf_node_as_block(node));
         break;
      case nir_cf_node_if:
         flow = walk_if(w, nir_cf_node_as_if(node));
         break;
      case nir_cf_node_loop:
         flow = walk_loop(w, nir_cf_node_as_loop(node));
         break;
      default:
         refuse(w, "control flow of a kind this does not follow");
         flow = FLOW_REFUSED;
         break;
      }
      if (flow != FLOW_NEXT)
         return flow;
   }
   return FLOW_NEXT;
}

/* -- The two entry points -- */

/* Whether a list holds a loop with a `continue` block of its own, which no frontend path that
 * leads here makes. */
static bool
has_continue_construct(nir_function_impl *impl)
{
   nir_foreach_block(block, impl) {
      nir_cf_node *parent = block->cf_node.parent;
      if (parent && parent->type == nir_cf_node_loop &&
          nir_loop_has_continue_construct(nir_cf_node_as_loop(parent)))
         return true;
   }
   return false;
}

struct air_specializer *
air_specializer_create(void *mem_ctx, nir_shader *kept, unsigned ubo_index, unsigned size,
                       const char **why)
{
   nir_function_impl *impl = NULL;
   nir_foreach_function(function, kept) {
      if (impl || !function->impl || function->impl->preamble) {
         *why = "a shader of more than one function";
         return NULL;
      }
      impl = function->impl;
   }
   if (!impl) {
      *why = "a shader with no function";
      return NULL;
   }
   if (has_continue_construct(impl)) {
      *why = "a loop with a continue block of its own";
      return NULL;
   }

   struct air_specializer *spec = rzalloc(mem_ctx, struct air_specializer);
   if (!spec) {
      *why = "out of memory";
      return NULL;
   }
   spec->kept = kept;
   spec->impl = impl;
   spec->ubo_index = ubo_index;
   spec->size = size;
   spec->max_iterations = kept->options->max_unroll_iterations ? kept->options->max_unroll_iterations
                                                               : MAX_ITERATIONS;

   /* The kept shader with no instruction in it, which nir_shader_clone() then copies for each
    * result: the variables and everything the shader's own fields say. Its locals are the ones
    * an instruction names, for CoreAnimation's has 181 and names none. */
   spec->empty = nir_shader_clone(spec, kept);
   if (!spec->empty)
      goto no_memory;
   nir_function *function = nir_shader_get_entrypoint(spec->empty)->function;
   function->impl = NULL;
   nir_function_impl *empty = nir_function_impl_create(function);
   if (!empty)
      goto no_memory;

   nir_foreach_variable_in_shader(var, kept)
      var->index = spec->num_vars++;
   nir_foreach_function_temp_variable(var, impl)
      var->index = ~0u;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *deref = nir_instr_as_deref(instr);
         if (deref->deref_type != nir_deref_type_var || deref->var->index != ~0u)
            continue;
         deref->var->index = spec->num_vars++;
         exec_list_push_tail(&empty->locals,
                             &nir_variable_clone(deref->var, spec->empty)->node);
      }
   }
   nir_sweep(spec->empty);

   spec->values = rzalloc_array(spec, struct value, impl->ssa_alloc);
   spec->vars = rzalloc_array(spec, nir_variable *, MAX2(spec->num_vars, 1));
   if (!spec->values || !spec->vars)
      goto no_memory;
   return spec;

no_memory:
   ralloc_free(spec);
   *why = "out of memory";
   return NULL;
}

nir_shader *
air_specialize(struct air_specializer *spec, void *mem_ctx, const uint8_t *bytes,
               struct air_specialize_stats *stats, const char **why)
{
   nir_shader *made = nir_shader_clone(mem_ctx, spec->empty);
   if (!made) {
      *why = "out of memory";
      return NULL;
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(made);
   unsigned n = 0;
   nir_foreach_variable_in_shader(var, made)
      spec->vars[n++] = var;
   nir_foreach_function_temp_variable(var, impl)
      spec->vars[n++] = var;
   assert(n == spec->num_vars);

   void *tmp = ralloc_context(NULL);
   struct walk w = {
      .spec = spec,
      .b = nir_builder_at(nir_before_impl(impl)),
      .constants = linear_context(tmp),
      .bytes = bytes,
   };
   /* Something for the constants to go before and the walk to go after, taken out again. */
   w.top = nir_def_instr(nir_undef(&w.b, 1, 32));
   enum flow flow = walk_list(&w, &spec->impl->body);
   nir_instr_remove(w.top);
   ralloc_free(tmp);
   if (stats)
      *stats = w.stats;
   if (flow != FLOW_NEXT) {
      *why = w.why ? w.why : "a jump out of no loop";
      ralloc_free(made);
      return NULL;
   }
   return made;
}

/* -- The comparison -- */

struct gather {
   nir_builder b;
   nir_instr *top;               /* the constants gathered stand before it */
};

/* The one copy at the top of a constant, or of an undefined value when `c` is NULL. */
static nir_def *
gathered(struct gather *g, unsigned num_components, unsigned bit_size, const nir_const_value *c)
{
   nir_instr_type type = c ? nir_instr_type_load_const : nir_instr_type_undef;
   for (nir_instr *at = nir_block_first_instr(nir_start_block(g->b.impl)); at != g->top;
        at = nir_instr_next(at)) {
      nir_def *have = nir_instr_def(at);
      bool same = at->type == type && have->num_components == num_components &&
                  have->bit_size == bit_size;
      for (unsigned i = 0; same && c && i < num_components; i++)
         same = nir_const_value_as_uint(nir_instr_as_load_const(at)->value[i], bit_size) ==
                nir_const_value_as_uint(c[i], bit_size);
      if (same)
         return have;
   }
   g->b.cursor = nir_before_instr(g->top);
   return c ? nir_build_imm(&g->b, num_components, bit_size, c)
            : nir_undef(&g->b, num_components, bit_size);
}

/* A constant is read from its one copy at the top, in the order they are first read. */
static bool
gather_constant(nir_src *src, void *data)
{
   nir_instr *instr = nir_def_instr(src->ssa);
   if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_undef)
      nir_src_rewrite(src, gathered(data, src->ssa->num_components, src->ssa->bit_size,
                                    instr->type == nir_instr_type_undef
                                       ? NULL : nir_instr_as_load_const(instr)->value));
   return true;
}

/* ...and arithmetic reads one of just the components it wants: 1.0.xxxx is (1.0, 1.0, 1.0,
 * 1.0).xyzw. */
static void
gather_operands(nir_alu_instr *alu, struct gather *g)
{
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
      nir_instr *instr = nir_def_instr(alu->src[i].src.ssa);
      unsigned n = nir_ssa_alu_instr_src_components(alu, i);
      /* (nir_serialize writes the swizzles past those too, which mean nothing) */
      for (unsigned k = n; k < NIR_MAX_VEC_COMPONENTS; k++)
         alu->src[i].swizzle[k] = 0;
      if (instr->type != nir_instr_type_load_const)
         continue;
      nir_const_value c[NIR_MAX_VEC_COMPONENTS];
      for (unsigned k = 0; k < n; k++) {
         c[k] = nir_instr_as_load_const(instr)->value[alu->src[i].swizzle[k]];
         alu->src[i].swizzle[k] = k;
      }
      nir_src_rewrite(&alu->src[i].src, gathered(g, n, alu->src[i].src.ssa->bit_size, c));
   }
   /* (x * 2 and 2 * x are one thing: which is written depends on when a pass saw the 2) */
   if ((nir_op_infos[alu->op].algebraic_properties & NIR_OP_IS_2SRC_COMMUTATIVE) &&
       nir_src_is_const(alu->src[0].src) && !nir_src_is_const(alu->src[1].src)) {
      nir_def *a = alu->src[0].src.ssa, *b = alu->src[1].src.ssa;
      for (unsigned k = 0; k < NIR_MAX_VEC_COMPONENTS; k++)
         SWAP(alu->src[0].swizzle[k], alu->src[1].swizzle[k]);
      nir_src_rewrite(&alu->src[0].src, b);
      nir_src_rewrite(&alu->src[1].src, a);
   }
}

/* `nir` as air_same_shader() writes it down. */
static void
write_down(const nir_shader *nir, struct blob *blob)
{
   nir_shader *copied = nir_shader_clone(NULL, nir);
   nir_function_impl *impl = nir_shader_get_entrypoint(copied);
   NIR_PASS(_, copied, nir_remove_dead_variables, nir_var_function_temp, NULL);
   struct gather g = { .b = nir_builder_at(nir_before_impl(impl)) };
   g.top = nir_def_instr(nir_undef(&g.b, 1, 32));
   nir_foreach_block(block, impl) {
      bool past = block != nir_start_block(impl);
      nir_foreach_instr_safe(instr, block) {
         if (past && instr->type == nir_instr_type_alu)
            gather_operands(nir_instr_as_alu(instr), &g);
         if (past)
            nir_foreach_src(instr, gather_constant, &g);
         past |= instr == g.top;
      }
      nir_if *nif = nir_block_get_following_if(block);
      if (nif)
         gather_constant(&nif->condition, &g);
   }
   nir_instr_remove(g.top);
   NIR_PASS(_, copied, nir_opt_dce);
   /* A phi's sources in the order of the blocks they come from. */
   nir_metadata_require(impl, nir_metadata_block_index);
   nir_foreach_block(block, impl) {
      nir_foreach_phi(phi, block) {
         for (unsigned i = exec_list_length(&phi->srcs); i > 1; i--) {
            nir_foreach_phi_src_safe(src, phi) {
               nir_phi_src *next = exec_node_data(nir_phi_src, src->node.next, node);
               if (!exec_node_is_tail_sentinel(src->node.next) &&
                   next->pred->index < src->pred->index) {
                  exec_node_remove(&src->node);
                  exec_node_insert_after(&next->node, &src->node);
               }
            }
         }
      }
   }
   nir_serialize(blob, copied, true);
   ralloc_free(copied);
}

bool
air_same_shader(const nir_shader *a, const nir_shader *b)
{
   struct blob ba, bb;
   blob_init(&ba);
   blob_init(&bb);
   write_down(a, &ba);
   write_down(b, &bb);
   bool same = !ba.out_of_memory && !bb.out_of_memory && ba.size == bb.size &&
               memcmp(ba.data, bb.data, ba.size) == 0;
   blob_finish(&ba);
   blob_finish(&bb);
   return same;
}
