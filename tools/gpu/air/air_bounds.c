/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * Where a draw's vertices land, worked out on the processor (air_bounds.h).
 *
 * The V3D renders by tiles: a job loads and stores each tile inside the union of its draws'
 * scissors, and a draw without one is the whole attachment. The window server draws a dozen
 * small quads that way into the screen while a film plays, and the GPU loads and stores 1920x1080
 * texels for them. The processor has all it needs to say where they are: the vertex stage, its
 * buffers and a few vertices.
 *
 * AT THE PIPELINE'S CREATION the stage's own NIR is cut down to its position: every other output
 * is taken out and Mesa's passes remove what only they needed. What is left is written down as a
 * flat list of operations over registers, one register for each component of each value, and one
 * lane in it for each vertex of a draw: an operation is done for all the vertices at once, four
 * at a time, so a draw of 4 vertices costs no more turns of the interpreter than one vertex. An
 * `if` does both its sides under a mask of the lanes that take each, a loop turns while a lane is
 * in it. An operation this has no code for goes through nir_eval_const_opcode, one lane at a time.
 *
 * AT A DRAW the list is run. The result has to hold the GPU's own positions, and those are not
 * the processor's to the bit: the driver's passes regroup sums, its divisions, square roots and
 * sines are approximations, it takes a denormal for zero. So a float that was rounded has a
 * second register, which says how far the GPU's may be from it, and each operation carries it on
 * (running error analysis): the rectangle is widened by it, which for a quad of the window server
 * is a few thousandths of a texel. Where a rounding could change more than a number -- the side
 * an `if` takes, a float made a whole number -- the run gives up (RWA_BOUNDS_CLOSE).
 *
 * Nothing here guesses: what is not followed is refused with its name when the pipeline is made,
 * and a run that reads outside a buffer or meets such a choice says so. The draw is then made
 * with the scissor it came with.
 */

#include "air_bounds.h"

#include <float.h>
#include <math.h>

#include "nir_builder.h"
#include "nir_constant_expressions.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/ralloc.h"

/* A program longer than these costs a draw more than it can be expected to save. */
#define MAX_OPS       1500
#define MAX_REGISTERS 2500
/* The turns of one loop, and the operations of one run, loops counted. */
#define MAX_TURNS     64
#define MAX_STEPS     20000
#define MAX_LOOPS     8

/* How far one operation of the GPU may be from the processor's, for a result of 1. A product is
 * rounded to the nearest or cut: one unit in the last place. A sum counts for its two terms and
 * not for its result, and twice: a driver may add three numbers in another order, and what is
 * lost there is of the size of the terms. The others are the V3D's special functions, which
 * nothing here has measured: they are taken worse than Vulkan's table of precisions lets a GPU
 * be. */
#define ROUNDING    0x1p-23f
#define SUM         0x1p-22f
#define DIVISION    0x1p-20f
#define SINE        0x1p-11f
#define HALF        0x1p-10f
/* the least half that is not a denormal: a GPU may take less for zero */
#define LEAST_HALF  0x1p-14f
/* and what a denormal taken for zero loses, in the operands and in the result */
#define TINY        (4 * FLT_MIN)

enum code {
   /* the masks and the turns */
   OP_COPY,       /* d = a */
   OP_AND,        /* d = a & b */
   OP_ANDN,       /* d = a & ~b */
   OP_SKIP,       /* to `imm` when no lane is in a */
   OP_ENTER,      /* loop `imm` begins */
   OP_AGAIN,      /* back to `imm`, loop `imm2`, while a lane is in a */
   OP_MOVE,       /* d, de = a, ae in the lanes of the mask */
   OP_EXACT,      /* RWA_BOUNDS_CLOSE unless a, how far a value is off, is 0 */

   /* memory: `imm` bytes on, imm2 components from register d */
   OP_LOAD,       /* the same place for every lane */
   OP_LOAD_AT,    /* at a */
   OP_ATTRIBUTE,  /* input imm */

   /* whole numbers and booleans, which are 0 or all ones */
   OP_IADD, OP_ISUB, OP_IMUL, OP_INEG, OP_NOT, OP_OR, OP_XOR, OP_SHL, OP_SHR, OP_SAR,
   OP_IEQ, OP_INE, OP_ILT, OP_IGE, OP_ULT, OP_UGE, OP_IMIN, OP_IMAX, OP_UMIN, OP_UMAX,
   OP_SELECT,     /* d = a ? b : c */
   OP_EVAL,       /* evals[imm], through nir_eval_const_opcode */

   /* floats, each with how far it may be off */
   OP_FSELECT, OP_FNEG, OP_FABS, OP_FADD, OP_FSUB, OP_FMUL, OP_FMAD, OP_FDIV, OP_FMIN, OP_FMAX,
   OP_FSAT, OP_FSQRT, OP_FRSQ, OP_FFLOOR, OP_FCEIL, OP_FTRUNC, OP_FROUND, OP_FFRACT, OP_FSIN,
   OP_FCOS, OP_FEXP2, OP_FLOG2, OP_FHALF, OP_I2F, OP_U2F,
   OP_F2I, OP_F2U, OP_FLT, OP_FGE, OP_FEQ, OP_FNE,
};

enum space { SPACE_UBO, SPACE_SSBO, SPACE_CONSTANT };

struct op {
   uint8_t code;
   uint8_t space;
   bool masked;             /* the result is kept in the lanes of the mask alone */
   uint16_t mask;
   uint16_t d, de, a, ae, b, be, c, ce;
   uint32_t imm, imm2;
};

/* An operation nir_eval_const_opcode does. */
struct eval {
   nir_op op;
   uint8_t sources, components, bit_size, dest_bits;
   uint8_t source_components[NIR_ALU_MAX_INPUTS], source_bits[NIR_ALU_MAX_INPUTS];
   uint16_t source[NIR_ALU_MAX_INPUTS][4];
   uint16_t dest[4];
};

/* The registers every program has. A value that was not rounded has REG_ZERO for how far it is
 * off, and an operation outside any `if` has REG_ALL for its mask. */
enum { REG_ALL, REG_ZERO, REG_TEMP, REG_TEMP_OFF, REG_FIRST };

enum given { GIVEN_VERTEX, GIVEN_INSTANCE, GIVEN_FIRST_VERTEX, GIVEN_BASE_INSTANCE, GIVEN_COUNT };

struct number {
   uint16_t reg;
   uint32_t value;
};

struct air_bounds {
   struct op *ops;
   unsigned num_ops;
   struct eval *evals;
   unsigned num_evals;
   struct number *numbers;       /* the constants, spread over the lanes when a run begins */
   unsigned num_numbers;
   unsigned num_registers;
   uint16_t given[GIVEN_COUNT];  /* the vertex number and its like; 0 where nothing reads it */
   uint16_t position[3][2];      /* x, y and w: the register, and how far it is off */
   uint32_t ubos, ssbos, attributes;
   void *constant_data;
   size_t constant_size;
   unsigned float_controls;
};

/* -- making the program ----------------------------------------------------------------------- */

/* A component of a value: its register, and the one that says how far it is off. */
struct pair {
   uint16_t r, off;
};

struct maker {
   struct air_bounds *p;
   void *mem_ctx;
   const char *why;
   struct pair (*pairs)[NIR_MAX_VEC_COMPONENTS];     /* by nir_def.index */
   uint16_t mask;
   unsigned loops, depth;        /* made so far; around what is being made */
   uint16_t live, run;           /* the innermost loop's lanes, and those still in this turn */
   nir_loop *loop;
   bool direct;                  /* the position is stored once, outside any `if` */
   unsigned cap_ops, cap_evals, cap_numbers;
};

static void
refuse(struct maker *m, const char *format, const char *name)
{
   if (!m->why)
      m->why = name ? ralloc_asprintf(m->mem_ctx, format, name) : format;
}

static uint16_t
new_registers(struct maker *m, unsigned count)
{
   unsigned r = m->p->num_registers;
   if (r + count > MAX_REGISTERS) {
      refuse(m, "it is too long", NULL);
      return REG_TEMP;
   }
   m->p->num_registers += count;
   return r;
}

static uint16_t
number(struct maker *m, uint32_t value)
{
   struct air_bounds *p = m->p;
   if (value == 0)
      return REG_ZERO;
   if (value == ~0u)
      return REG_ALL;
   for (unsigned i = 0; i < p->num_numbers; i++)
      if (p->numbers[i].value == value)
         return p->numbers[i].reg;
   if (p->num_numbers == m->cap_numbers) {
      m->cap_numbers = MAX2(16, m->cap_numbers * 2);
      p->numbers = reralloc(p, p->numbers, struct number, m->cap_numbers);
   }
   uint16_t r = new_registers(m, 1);
   p->numbers[p->num_numbers++] = (struct number){ r, value };
   return r;
}

static uint16_t
number_f(struct maker *m, float value)
{
   return number(m, fui(value));
}

static void
emit(struct maker *m, struct op op)
{
   struct air_bounds *p = m->p;
   if (p->num_ops == MAX_OPS) {
      refuse(m, "it is too long", NULL);
      return;
   }
   if (p->num_ops == m->cap_ops) {
      m->cap_ops = MAX2(64, m->cap_ops * 2);
      p->ops = reralloc(p, p->ops, struct op, m->cap_ops);
   }
   op.mask = m->mask;
   p->ops[p->num_ops++] = op;
}

/* An operation of the program itself. In a loop its result goes to the lanes still there alone:
 * the others keep what they left with, which is what follows the loop reads. */
static void
emit_value(struct maker *m, struct op op)
{
   op.masked = m->depth != 0;
   emit(m, op);
}

static void
need_exact(struct maker *m, struct pair a)
{
   if (a.off != REG_ZERO)
      emit(m, (struct op){ .code = OP_EXACT, .a = a.off });
}

/* An operation on bits, whose operands have to be the GPU's own. */
static struct pair
integer(struct maker *m, enum code code, struct pair a, struct pair b)
{
   struct pair d = { new_registers(m, 1), REG_ZERO };
   need_exact(m, a);
   need_exact(m, b);
   emit_value(m, (struct op){ .code = code, .d = d.r, .a = a.r, .b = b.r });
   return d;
}

static struct pair
floating(struct maker *m, enum code code, struct pair a, struct pair b, struct pair c)
{
   struct pair d = { new_registers(m, 1), new_registers(m, 1) };
   emit_value(m, (struct op){ .code = code, .d = d.r, .de = d.off, .a = a.r, .ae = a.off,
                              .b = b.r, .be = b.off, .c = c.r, .ce = c.off });
   return d;
}

/* Floats in, bits out: the operation sees for itself whether a rounding decides it. */
static struct pair
decided(struct maker *m, enum code code, struct pair a, struct pair b)
{
   struct pair d = { new_registers(m, 1), REG_ZERO };
   emit_value(m, (struct op){ .code = code, .d = d.r, .a = a.r, .ae = a.off, .b = b.r, .be = b.off });
   return d;
}

static const struct pair nothing = { REG_ZERO, REG_ZERO };

static struct pair
source(struct maker *m, const nir_alu_instr *alu, unsigned i, unsigned component)
{
   return m->pairs[alu->src[i].src.ssa->index][alu->src[i].swizzle[component]];
}

/* What nir_eval_const_opcode is trusted with: anything whose result is bits, and the floats that
 * come out of the bits of halves with no rounding. */
static bool
make_eval(struct maker *m, const nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   struct air_bounds *p = m->p;
   struct eval e = { .op = alu->op, .sources = info->num_inputs, .components = alu->def.num_components,
                     .dest_bits = alu->def.bit_size };

   if (nir_alu_type_get_base_type(info->output_type) == nir_type_float &&
       alu->op != nir_op_unpack_half_2x16) {
      refuse(m, "it calculates with %s", info->name);
      return false;
   }
   if (e.components > 4 || (info->output_size == 0 && e.components != 1)) {
      refuse(m, "it calculates vectors with %s", info->name);
      return false;
   }
   if (!nir_alu_type_get_type_size(info->output_type))
      e.bit_size = alu->def.bit_size;
   for (unsigned i = 0; i < e.sources; i++) {
      unsigned bits = alu->src[i].src.ssa->bit_size;
      e.source_components[i] = MAX2(info->input_sizes[i], 1);
      e.source_bits[i] = bits;
      if (!e.bit_size && !nir_alu_type_get_type_size(info->input_types[i]))
         e.bit_size = bits;
      if (e.source_components[i] > 4 || (bits != 1 && bits != 32)) {
         refuse(m, "it calculates vectors or narrow values with %s", info->name);
         return false;
      }
      for (unsigned c = 0; c < e.source_components[i]; c++) {
         struct pair s = source(m, alu, i, c);
         need_exact(m, s);
         e.source[i][c] = s.r;
      }
   }
   if (!e.bit_size)
      e.bit_size = 32;
   for (unsigned c = 0; c < e.components; c++) {
      e.dest[c] = new_registers(m, 1);
      m->pairs[alu->def.index][c] = (struct pair){ e.dest[c], REG_ZERO };
   }
   if (p->num_evals == m->cap_evals) {
      m->cap_evals = MAX2(8, m->cap_evals * 2);
      p->evals = reralloc(p, p->evals, struct eval, m->cap_evals);
   }
   p->evals[p->num_evals] = e;
   emit_value(m, (struct op){ .code = OP_EVAL, .imm = p->num_evals++ });
   return true;
}

static bool
make_alu(struct maker *m, const nir_alu_instr *alu)
{
   struct pair *d = m->pairs[alu->def.index];

   if (alu->def.bit_size != 32 && alu->def.bit_size != 1) {
      refuse(m, "it calculates narrow or wide values with %s", nir_op_infos[alu->op].name);
      return false;
   }
   if (nir_op_is_vec(alu->op)) {
      for (unsigned c = 0; c < alu->def.num_components; c++)
         d[c] = source(m, alu, c, 0);
      return true;
   }
   if (alu->op == nir_op_unpack_half_2x16) {
      /* taken out of the pack_half_2x16 that made it, it is how widen_16bit (air_metal.c) writes
       * a rounding to half: of a number that may be off itself, which bits may not be */
      const nir_instr *from = nir_def_instr(alu->src[0].src.ssa);
      if (from->type == nir_instr_type_alu && nir_instr_as_alu(from)->op == nir_op_pack_half_2x16) {
         for (unsigned c = 0; c < alu->def.num_components; c++)
            d[c] = floating(m, OP_FHALF, source(m, nir_instr_as_alu(from), 0, c), nothing, nothing);
         return !m->why;
      }
      if (!make_eval(m, alu))
         return false;
      for (unsigned c = 0; c < alu->def.num_components; c++)      /* (for its denormals) */
         d[c] = floating(m, OP_FHALF, d[c], nothing, nothing);
      return !m->why;
   }

   for (unsigned c = 0; c < alu->def.num_components && !m->why; c++) {
      struct pair s[4] = { nothing, nothing, nothing, nothing };
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs && i < ARRAY_SIZE(s); i++) {
         if (nir_op_infos[alu->op].input_sizes[i] > 1)
            return make_eval(m, alu);
         s[i] = source(m, alu, i, c);
      }
      const struct pair one = { number_f(m, 1.0f), REG_ZERO };
#define INTEGER(name, code) case nir_op_##name: d[c] = integer(m, code, s[0], s[1]); break
#define FLOAT(name, code) case nir_op_##name: d[c] = floating(m, code, s[0], s[1], s[2]); break
#define DECIDED(name, code) case nir_op_##name: d[c] = decided(m, code, s[0], s[1]); break
      switch (alu->op) {
      case nir_op_mov: d[c] = s[0]; break;
      INTEGER(iadd, OP_IADD);
      INTEGER(isub, OP_ISUB);
      INTEGER(imul, OP_IMUL);
      INTEGER(ineg, OP_INEG);
      INTEGER(inot, OP_NOT);
      INTEGER(iand, OP_AND);
      INTEGER(ior, OP_OR);
      INTEGER(ixor, OP_XOR);
      INTEGER(ishl, OP_SHL);
      INTEGER(ushr, OP_SHR);
      INTEGER(ishr, OP_SAR);
      INTEGER(ieq, OP_IEQ);
      INTEGER(ine, OP_INE);
      INTEGER(ilt, OP_ILT);
      INTEGER(ige, OP_IGE);
      INTEGER(ult, OP_ULT);
      INTEGER(uge, OP_UGE);
      INTEGER(imin, OP_IMIN);
      INTEGER(imax, OP_IMAX);
      INTEGER(umin, OP_UMIN);
      INTEGER(umax, OP_UMAX);
      case nir_op_b2i32:
         d[c] = integer(m, OP_AND, s[0], (struct pair){ number(m, 1), REG_ZERO });
         break;
      case nir_op_b2f32:
         d[c] = integer(m, OP_AND, s[0], one);
         break;
      case nir_op_bcsel:
         need_exact(m, s[0]);
         if (s[1].off == REG_ZERO && s[2].off == REG_ZERO) {
            d[c] = (struct pair){ new_registers(m, 1), REG_ZERO };
            emit_value(m, (struct op){ .code = OP_SELECT, .d = d[c].r, .a = s[0].r, .b = s[1].r,
                                       .c = s[2].r });
         } else {
            d[c] = floating(m, OP_FSELECT, s[0], s[1], s[2]);
         }
         break;
      FLOAT(fneg, OP_FNEG);
      FLOAT(fabs, OP_FABS);
      FLOAT(fadd, OP_FADD);
      FLOAT(fsub, OP_FSUB);
      FLOAT(fmul, OP_FMUL);
      FLOAT(ffma, OP_FMAD);
      FLOAT(fdiv, OP_FDIV);
      FLOAT(fmin, OP_FMIN);
      FLOAT(fmax, OP_FMAX);
      FLOAT(fsat, OP_FSAT);
      FLOAT(fsqrt, OP_FSQRT);
      FLOAT(frsq, OP_FRSQ);
      FLOAT(ffloor, OP_FFLOOR);
      FLOAT(fceil, OP_FCEIL);
      FLOAT(ftrunc, OP_FTRUNC);
      FLOAT(fround_even, OP_FROUND);
      FLOAT(ffract, OP_FFRACT);
      FLOAT(fsin, OP_FSIN);
      FLOAT(fcos, OP_FCOS);
      FLOAT(fexp2, OP_FEXP2);
      FLOAT(flog2, OP_FLOG2);
      case nir_op_i2f32:
      case nir_op_u2f32:
         need_exact(m, s[0]);
         d[c] = floating(m, alu->op == nir_op_i2f32 ? OP_I2F : OP_U2F, s[0], nothing, nothing);
         break;
      case nir_op_fsign: {
         struct pair above = decided(m, OP_FLT, nothing, s[0]), below = decided(m, OP_FLT, s[0], nothing);
         struct pair minus = { number_f(m, -1.0f), REG_ZERO };
         d[c] = integer(m, OP_OR, integer(m, OP_AND, above, one), integer(m, OP_AND, below, minus));
         break;
      }
      case nir_op_frcp:
         d[c] = floating(m, OP_FDIV, one, s[0], nothing);
         break;
      case nir_op_fpow:       /* exp2(y * log2(x)), as every driver here does it */
         d[c] = floating(m, OP_FEXP2, floating(m, OP_FMUL, floating(m, OP_FLOG2, s[0], nothing, nothing),
                                               s[1], nothing), nothing, nothing);
         break;
      DECIDED(f2i32, OP_F2I);
      DECIDED(f2u32, OP_F2U);
      DECIDED(flt, OP_FLT);
      DECIDED(fge, OP_FGE);
      DECIDED(feq, OP_FEQ);
      DECIDED(fneu, OP_FNE);
      default:
         return make_eval(m, alu);
      }
#undef INTEGER
#undef FLOAT
#undef DECIDED
   }
   return !m->why;
}

/* The registers of a load, all its components side by side. */
static uint16_t
loaded(struct maker *m, const nir_def *def, bool off)
{
   uint16_t first = new_registers(m, def->num_components);
   uint16_t first_off = off ? new_registers(m, def->num_components) : REG_ZERO;
   for (unsigned c = 0; c < def->num_components; c++)
      m->pairs[def->index][c] = (struct pair){ first + c, off ? first_off + c : REG_ZERO };
   return first;
}

static bool
make_load(struct maker *m, const nir_intrinsic_instr *intr, enum space space, unsigned index,
          const nir_src *offset, unsigned base)
{
   if (intr->def.bit_size != 32) {
      refuse(m, "it loads values that are not of 32 bits", NULL);
      return false;
   }
   if (index >= 32) {
      refuse(m, "it reads a buffer past index 31", NULL);
      return false;
   }
   if (space == SPACE_UBO)
      m->p->ubos |= 1u << index;
   else if (space == SPACE_SSBO)
      m->p->ssbos |= 1u << index;
   struct op op = { .code = OP_LOAD, .space = space, .b = index, .imm = base,
                    .imm2 = intr->def.num_components };
   if (nir_src_is_const(*offset)) {
      op.imm += nir_src_as_uint(*offset);
   } else {
      struct pair at = m->pairs[offset->ssa->index][0];
      need_exact(m, at);
      op.code = OP_LOAD_AT;
      op.a = at.r;
   }
   op.d = loaded(m, &intr->def, false);
   emit_value(m, op);
   return true;
}

static void
make_store(struct maker *m, const nir_intrinsic_instr *intr)
{
   static const uint8_t component[3] = { 0, 1, 3 };
   for (unsigned i = 0; i < 3; i++) {
      if (!(nir_intrinsic_write_mask(intr) & (1u << component[i])))
         continue;
      struct pair v = m->pairs[intr->src[1].ssa->index][component[i]];
      if (m->direct) {
         m->p->position[i][0] = v.r;
         m->p->position[i][1] = v.off;
      } else {
         emit(m, (struct op){ .code = OP_MOVE, .d = m->p->position[i][0], .de = m->p->position[i][1],
                              .a = v.r, .ae = v.off });
      }
   }
}

static void
make_given(struct maker *m, const nir_intrinsic_instr *intr, enum given which)
{
   if (!m->p->given[which])
      m->p->given[which] = new_registers(m, 1);
   m->pairs[intr->def.index][0] = (struct pair){ m->p->given[which], REG_ZERO };
}

static bool
make_intrinsic(struct maker *m, const nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ssbo:
      if (!nir_src_is_const(intr->src[0])) {
         refuse(m, "it reads a buffer chosen at run time", NULL);
         return false;
      }
      return make_load(m, intr, intr->intrinsic == nir_intrinsic_load_ubo ? SPACE_UBO : SPACE_SSBO,
                       nir_src_as_uint(intr->src[0]), &intr->src[1], 0);
   case nir_intrinsic_load_constant:
      return make_load(m, intr, SPACE_CONSTANT, 0, &intr->src[0], nir_intrinsic_base(intr));
   case nir_intrinsic_load_vertex_id:
      make_given(m, intr, GIVEN_VERTEX);
      return true;
   case nir_intrinsic_load_instance_id:
      make_given(m, intr, GIVEN_INSTANCE);
      return true;
   case nir_intrinsic_load_first_vertex:
      make_given(m, intr, GIVEN_FIRST_VERTEX);
      return true;
   case nir_intrinsic_load_base_instance:
      make_given(m, intr, GIVEN_BASE_INSTANCE);
      return true;
   case nir_intrinsic_load_deref: {
      const nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
      if (deref->deref_type != nir_deref_type_var || !(deref->modes & nir_var_shader_in)) {
         refuse(m, "it reads a local array", NULL);
         return false;
      }
      if (intr->def.bit_size != 32 || intr->def.num_components > 4) {
         refuse(m, "it reads a vertex attribute that is not of 32 bits", NULL);
         return false;
      }
      const unsigned location = deref->var->data.driver_location;
      if (location >= 32) {
         refuse(m, "it reads a vertex attribute past the 32nd", NULL);
         return false;
      }
      m->p->attributes |= 1u << location;
      uint16_t d = loaded(m, &intr->def, true);
      emit_value(m, (struct op){ .code = OP_ATTRIBUTE, .d = d, .de = m->pairs[intr->def.index][0].off,
                                 .imm = location,
                                 .imm2 = intr->def.num_components });
      return true;
   }
   case nir_intrinsic_store_deref: {
      const nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
      if (deref->modes & nir_var_shader_out) {      /* (the position: cut_down has left no other) */
         make_store(m, intr);
         return true;
      }
      refuse(m, "it writes a local array", NULL);
      return false;
   }
   default:
      refuse(m, "it uses %s", nir_intrinsic_infos[intr->intrinsic].name);
      return false;
   }
}

static struct pair
phi_pair(struct maker *m, const nir_def *def, unsigned c)
{
   struct pair *d = &m->pairs[def->index][c];
   if (d->r == REG_ALL)        /* (REG_ALL and nothing off: not made yet) */
      *d = (struct pair){ new_registers(m, 1), def->bit_size == 1 ? REG_ZERO : new_registers(m, 1) };
   return *d;
}

/* What the phis of `to` take when it is reached from the end of `from`. */
static void
make_phis(struct maker *m, nir_block *from, nir_block *to)
{
   const nir_cf_node *around = to->cf_node.parent;
   /* a loop's own phis may take one another's values: all are read, then all are written */
   bool header = around->type == nir_cf_node_loop && nir_cf_node_is_first(&to->cf_node);

   for (unsigned written = header ? 0 : 1; written < 2; written++) {
      nir_foreach_phi(phi, to) {
         nir_foreach_phi_src(src, phi) {
            if (src->pred != from)
               continue;
            for (unsigned c = 0; c < phi->def.num_components; c++) {
               struct pair d = phi_pair(m, &phi->def, c), s = m->pairs[src->src.ssa->index][c];
               /* the value on its way: a register of its own, kept in the phi's entry */
               struct pair *temp = &m->pairs[phi->def.index][NIR_MAX_VEC_COMPONENTS - 1 - c];
               if (written == 0) {
                  if (temp->r == REG_ALL)
                     *temp = (struct pair){ new_registers(m, 1), new_registers(m, 1) };
                  emit(m, (struct op){ .code = OP_COPY, .d = temp->r, .a = s.r });
                  emit(m, (struct op){ .code = OP_COPY, .d = temp->off, .a = s.off });
                  continue;
               }
               if (header)
                  s = *temp;
               if (d.off == REG_ZERO)
                  need_exact(m, s);
               emit(m, (struct op){ .code = OP_MOVE, .d = d.r, .a = s.r, .ae = s.off,
                                    .de = d.off == REG_ZERO ? REG_TEMP : d.off });
            }
         }
      }
   }
}

static bool
make_block(struct maker *m, nir_block *block)
{
   nir_foreach_instr(instr, block) {
      nir_def *def = nir_instr_def(instr);
      if (def && instr->type != nir_instr_type_deref && def->num_components > 8) {
         refuse(m, "it has a vector of more than 8 components", NULL);
         return false;
      }
      switch (instr->type) {
      case nir_instr_type_alu:
         make_alu(m, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_load_const: {
         const nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         if (lc->def.bit_size != 32 && lc->def.bit_size != 1) {
            refuse(m, "it has constants that are not of 32 bits", NULL);
            break;
         }
         for (unsigned c = 0; c < lc->def.num_components; c++) {
            uint32_t v = lc->def.bit_size == 1 ? (lc->value[c].b ? ~0u : 0) : lc->value[c].u32;
            m->pairs[lc->def.index][c] = (struct pair){ number(m, v), REG_ZERO };
         }
         break;
      }
      case nir_instr_type_undef:
         for (unsigned c = 0; c < def->num_components; c++)
            m->pairs[def->index][c] = (struct pair){ REG_ZERO, number_f(m, INFINITY) };
         break;
      case nir_instr_type_deref:
         break;
      case nir_instr_type_phi:
         for (unsigned c = 0; c < def->num_components; c++)
            (void)phi_pair(m, def, c);
         break;
      case nir_instr_type_intrinsic:
         make_intrinsic(m, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_jump: {
         nir_jump_type type = nir_instr_as_jump(instr)->type;
         if (!m->depth || (type != nir_jump_break && type != nir_jump_continue)) {
            refuse(m, "it ends before its last instruction", NULL);
            break;
         }
         make_phis(m, block, block->successors[0]);
         emit(m, (struct op){ .code = OP_ANDN, .d = m->run, .a = m->run, .b = m->mask });
         if (type == nir_jump_break)
            emit(m, (struct op){ .code = OP_ANDN, .d = m->live, .a = m->live, .b = m->mask });
         return !m->why;
      }
      case nir_instr_type_tex:
         refuse(m, "it reads a texture", NULL);
         break;
      default:
         refuse(m, "it has an instruction with no name here", NULL);
         break;
      }
      if (m->why)
         return false;
   }
   for (unsigned i = 0; i < ARRAY_SIZE(block->successors); i++)
      if (block->successors[i])
         make_phis(m, block, block->successors[i]);
   return !m->why;
}

static bool make_list(struct maker *m, struct exec_list *list);

static bool
has_jump(struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_block && nir_block_ends_in_jump(nir_cf_node_as_block(node)))
         return true;
      if (node->type == nir_cf_node_if && (has_jump(&nir_cf_node_as_if(node)->then_list) ||
                                           has_jump(&nir_cf_node_as_if(node)->else_list)))
         return true;
   }
   return false;      /* (a loop's own jumps stay in it) */
}

/* One side of an `if`, passed over when no lane takes it. */
static bool
make_side(struct maker *m, struct exec_list *list, uint16_t mask)
{
   unsigned skip = m->p->num_ops;
   uint16_t outer = m->mask;
   m->mask = mask;
   emit(m, (struct op){ .code = OP_SKIP, .a = mask });
   if (!make_list(m, list))
      return false;
   m->p->ops[skip].imm = m->p->num_ops;
   m->mask = outer;
   return true;
}

static bool
make_if(struct maker *m, nir_if *nif)
{
   struct pair condition = m->pairs[nif->condition.ssa->index][0];
   uint16_t then_mask = new_registers(m, 1), else_mask = new_registers(m, 1);

   need_exact(m, condition);
   emit(m, (struct op){ .code = OP_AND, .d = then_mask, .a = m->mask, .b = condition.r });
   emit(m, (struct op){ .code = OP_ANDN, .d = else_mask, .a = m->mask, .b = condition.r });
   if (!make_side(m, &nif->then_list, then_mask) || !make_side(m, &nif->else_list, else_mask))
      return false;
   if (has_jump(&nif->then_list) || has_jump(&nif->else_list)) {
      uint16_t left = new_registers(m, 1);
      emit(m, (struct op){ .code = OP_AND, .d = left, .a = m->mask, .b = m->run });
      m->mask = left;
   }
   return !m->why;
}

static bool
make_loop(struct maker *m, nir_loop *loop)
{
   if (nir_loop_has_continue_construct(loop) || m->loops == MAX_LOOPS) {
      refuse(m, "it has a loop of a kind that is not followed", NULL);
      return false;
   }
   const uint16_t outer_mask = m->mask, outer_live = m->live, outer_run = m->run;
   const unsigned number_of = m->loops++;

   m->live = new_registers(m, 1);
   m->run = new_registers(m, 1);
   uint16_t body = new_registers(m, 1);
   emit(m, (struct op){ .code = OP_COPY, .d = m->live, .a = outer_mask });
   emit(m, (struct op){ .code = OP_ENTER, .imm = number_of });
   unsigned top = m->p->num_ops;
   emit(m, (struct op){ .code = OP_COPY, .d = m->run, .a = m->live });
   emit(m, (struct op){ .code = OP_COPY, .d = body, .a = m->live });
   m->mask = body;
   m->depth++;
   bool made = make_list(m, &loop->body);
   m->depth--;
   emit(m, (struct op){ .code = OP_AGAIN, .a = m->live, .imm = top, .imm2 = number_of });
   m->mask = outer_mask;
   m->live = outer_live;
   m->run = outer_run;
   return made && !m->why;
}

static bool
make_list(struct maker *m, struct exec_list *list)
{
   uint16_t outer = m->mask;
   foreach_list_typed(nir_cf_node, node, node, list) {
      bool made = node->type == nir_cf_node_block ? make_block(m, nir_cf_node_as_block(node))
                : node->type == nir_cf_node_if    ? make_if(m, nir_cf_node_as_if(node))
                : node->type == nir_cf_node_loop  ? make_loop(m, nir_cf_node_as_loop(node)) : false;
      if (!made)
         return false;
   }
   m->mask = outer;
   return true;
}

/* What nir_lower_alu_to_scalar leaves as it is: make_alu knows the two by their vectors. */
static bool
not_a_half(const nir_instr *instr, const void *data)
{
   const nir_op op = nir_instr_as_alu(instr)->op;
   return op != nir_op_pack_half_2x16 && op != nir_op_unpack_half_2x16;
}

/* Leave of the stage what makes its position: every other output is taken out, and so is the
 * position's depth, which no scissor needs. The stores of the position left are counted, and
 * whether one is in an `if` or a loop said. A stage that writes memory or picks a layer or a
 * viewport is refused, whatever its position needs: what it read could be what it wrote, and the
 * viewport is not the draw's. */
static bool
cut_down(struct maker *m, nir_shader *vs, nir_function_impl *impl, unsigned *stores, bool *inside)
{
   nir_builder b = nir_builder_create(impl);

   nir_foreach_block_safe(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (nir_intrinsic_infos[intr->intrinsic].flags & NIR_INTRINSIC_CAN_ELIMINATE)
            continue;
         if (intr->intrinsic != nir_intrinsic_store_deref) {
            refuse(m, "it does more than calculate: %s", nir_intrinsic_infos[intr->intrinsic].name);
            return false;
         }
         nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
         if (!(deref->modes & nir_var_shader_out))
            continue;      /* (a local array: its reader says so, if there is one) */
         nir_variable *var = nir_deref_instr_get_variable(deref);
         int location = var ? var->data.location : -1;
         if (location == VARYING_SLOT_LAYER || location == VARYING_SLOT_VIEWPORT) {
            refuse(m, "it picks the layer or the viewport", NULL);
            return false;
         }
         if (location != VARYING_SLOT_POS) {
            nir_instr_remove(instr);
            continue;
         }
         if (deref->deref_type != nir_deref_type_var || intr->src[1].ssa->num_components != 4 ||
             intr->src[1].ssa->bit_size != 32) {
            refuse(m, "its position is not a float4", NULL);
            return false;
         }
         b.cursor = nir_before_instr(instr);
         nir_def *v = intr->src[1].ssa;
         nir_src_rewrite(&intr->src[1], nir_vec4(&b, nir_channel(&b, v, 0), nir_channel(&b, v, 1),
                                                 nir_imm_float(&b, 0), nir_channel(&b, v, 3)));
         ++*stores;
         *inside |= block->cf_node.parent != &impl->cf_node ||
                    (nir_intrinsic_write_mask(intr) & 0xb) != 0xb;
      }
   }
   nir_progress(true, impl, nir_metadata_none);
   if (!*stores) {
      refuse(m, "it writes no position", NULL);
      return false;
   }

   bool progress;
   unsigned rounds = 0;
   NIR_PASS(_, vs, nir_lower_alu_to_scalar, not_a_half, NULL);
   NIR_PASS(_, vs, nir_lower_all_phis_to_scalar);
   do {
      progress = false;
      NIR_PASS(progress, vs, nir_opt_copy_prop);
      NIR_PASS(progress, vs, nir_opt_constant_folding);
      NIR_PASS(progress, vs, nir_opt_dce);
      NIR_PASS(progress, vs, nir_remove_dead_variables, nir_var_function_temp, NULL);
      NIR_PASS(progress, vs, nir_opt_cse);
      NIR_PASS(progress, vs, nir_opt_dead_cf);
      NIR_PASS(progress, vs, nir_opt_remove_phis);
   } while (progress && ++rounds < 16);
   return true;
}

struct air_bounds *
air_bounds_create(void *mem_ctx, nir_shader *vs, const char **why)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(vs);
   struct air_bounds *p = rzalloc(mem_ctx, struct air_bounds);
   struct maker m = { .p = p, .mem_ctx = mem_ctx, .mask = REG_ALL };
   unsigned stores = 0;
   bool inside = false;

   *why = NULL;
   if (vs->info.stage != MESA_SHADER_VERTEX)
      refuse(&m, "it is not a vertex stage", NULL);
   else if (cut_down(&m, vs, impl, &stores, &inside)) {
      p->num_registers = REG_FIRST;
      p->float_controls = vs->info.float_controls_execution_mode;
      if (vs->constant_data_size) {
         p->constant_data = ralloc_memdup(p, vs->constant_data, vs->constant_data_size);
         p->constant_size = vs->constant_data_size;
      }
      nir_index_ssa_defs(impl);
      /* (zeroed: REG_ALL and REG_ALL, which phi_pair takes for "not made yet") */
      m.pairs = rzalloc_array_size(p, sizeof(*m.pairs), impl->ssa_alloc + 1);
      m.direct = stores == 1 && !inside;
      for (unsigned i = 0; i < 3 && !m.direct; i++) {
         /* what no store reaches is nowhere */
         p->position[i][0] = new_registers(&m, 1);
         p->position[i][1] = new_registers(&m, 1);
         emit(&m, (struct op){ .code = OP_COPY, .d = p->position[i][0], .a = REG_ZERO });
         emit(&m, (struct op){ .code = OP_COPY, .d = p->position[i][1], .a = number_f(&m, INFINITY) });
      }
      make_list(&m, &impl->body);
      ralloc_free(m.pairs);
   }
   if (m.why) {
      *why = m.why;
      ralloc_free(p);
      return NULL;
   }
   return p;
}

uint32_t
air_bounds_ubos(const struct air_bounds *p)
{
   return p->ubos;
}

uint32_t
air_bounds_ssbos(const struct air_bounds *p)
{
   return p->ssbos;
}

uint32_t
air_bounds_attributes(const struct air_bounds *p)
{
   return p->attributes;
}

/* -- running it ------------------------------------------------------------------------------- */

typedef float vf __attribute__((vector_size(16)));
typedef uint32_t vu __attribute__((vector_size(16)));
typedef int32_t vi __attribute__((vector_size(16)));

/* Four lanes of a register. */
union lanes {
   vf f;
   vu u;
   vi i;
   float fs[4];
   uint32_t us[4];
   int32_t is[4];
};

static inline vf
v_abs(vf x)
{
   return (vf)((vu)x & 0x7fffffffu);
}

static inline vf
v_select(vi mask, vf a, vf b)
{
   return (vf)(((vu)mask & (vu)a) | (~(vu)mask & (vu)b));
}

static inline bool
v_any(vu x)
{
   return (x[0] | x[1] | x[2] | x[3]) != 0;
}

/* The operations that are Mesa's, one lane after the other. */
static void
run_eval(const struct air_bounds *p, const struct eval *e, union lanes *reg, unsigned groups,
         const union lanes *mask, bool masked)
{
   for (unsigned i = 0; i < groups * 4; i++) {
      nir_const_value source[NIR_ALU_MAX_INPUTS][4], dest[NIR_MAX_VEC_COMPONENTS] = { 0 };
      nir_const_value *sources[NIR_ALU_MAX_INPUTS];
      if (masked && !mask[i / 4].us[i % 4])
         continue;
      memset(source, 0, sizeof(source));
      for (unsigned s = 0; s < e->sources; s++) {
         sources[s] = source[s];
         for (unsigned c = 0; c < e->source_components[s]; c++) {
            uint32_t v = reg[e->source[s][c] * groups + i / 4].us[i % 4];
            if (e->source_bits[s] == 1)
               source[s][c].b = v != 0;
            else
               source[s][c].u32 = v;
         }
      }
      nir_eval_const_opcode(e->op, dest, NULL, e->components, e->bit_size, sources, p->float_controls);
      for (unsigned c = 0; c < e->components; c++)
         reg[e->dest[c] * groups + i / 4].us[i % 4] =
            e->dest_bits == 1 ? (dest[c].b ? ~0u : 0) : dest[c].u32;
   }
}

/* Four numbers, or their bits. */
union texel {
   float f[4];
   uint32_t u[4];
};

/* A vertex attribute of one element of its buffer, as the vertex fetch gives it: false outside the
 * buffer. Mesa's own conversions, which are what softpipe fetches with. */
static bool
fetch(const struct air_bounds_attribute *a, unsigned bytes, uint32_t element, union texel *value)
{
   const size_t at = (size_t)element * a->stride;
   if (!a->data || at > a->size || bytes > a->size - at)
      return false;
   const uint8_t *from = (const uint8_t *)a->data + at;
   switch (a->format) {
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R32G32B32_FLOAT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
      *value = (union texel){ .f = { 0, 0, 0, 1 } };
      memcpy(value, from, bytes);
      break;
   default:
      util_format_unpack_rgba(a->format, value, from, 1);
      break;
   }
   return true;
}

/* Put `value` in lane `i` of the registers from `first` on, one for each component. */
static inline void
put_lane(union lanes *first, unsigned groups, unsigned components, unsigned i, const uint32_t *value)
{
   for (unsigned n = 0; n < components; n++)
      first[n * groups + i / 4].us[i % 4] = value[n];
}

enum rwa_bounds
air_bounds_run(const struct air_bounds *p, struct air_bounds_scratch *scratch,
               const struct air_bounds_draw *draw, struct rwa_bounds_vertex *out)
{
   const unsigned groups = DIV_ROUND_UP(draw->count, 4);
   const size_t need = (size_t)p->num_registers * groups * sizeof(union lanes);
   if (scratch->size < need) {
      free(scratch->memory);
      scratch->memory = malloc(need);      /* (malloc's 16 bytes of alignment are the vectors') */
      scratch->size = scratch->memory ? need : 0;
      if (!scratch->memory)
         return RWA_BOUNDS_LONG;
   }
   union lanes *const reg = scratch->memory;
   bool inside = false, outside = false;
   vu close = { 0 };

#define REG(n) (&reg[(size_t)(n) * groups])
#define EACH for (unsigned k = 0; k < groups; k++)
   EACH {
      REG(REG_ALL)[k].u = (vu){ ~0u, ~0u, ~0u, ~0u };
      REG(REG_ZERO)[k].u = (vu){ 0 };
   }
   for (unsigned i = 0; i < p->num_numbers; i++) {
      const uint32_t v = p->numbers[i].value;
      EACH REG(p->numbers[i].reg)[k].u = (vu){ v, v, v, v };
   }
   for (unsigned g = 0; g < GIVEN_COUNT; g++) {
      if (!p->given[g])
         continue;
      /* (the lanes past the last vertex are the first one's again) */
      for (unsigned i = 0; i < groups * 4; i++)
         REG(p->given[g])[i / 4].us[i % 4] =
            g == GIVEN_VERTEX ? draw->vertex[i < draw->count ? i : 0]
            : g == GIVEN_INSTANCE ? draw->instance[i < draw->count ? i : 0]
            : g == GIVEN_FIRST_VERTEX ? draw->first_vertex : draw->base_instance_read;
   }

   unsigned turns[MAX_LOOPS], steps = 0;
   for (unsigned pc = 0; pc < p->num_ops; pc++) {
      const struct op *op = &p->ops[pc];
      const union lanes *a = REG(op->a), *b = REG(op->b), *c = REG(op->c);
      const union lanes *ae = REG(op->ae), *be = REG(op->be), *ce = REG(op->ce);
      const union lanes *mask = REG(op->mask);
      union lanes *d = REG(op->masked ? REG_TEMP : op->d), *de = REG(op->masked ? REG_TEMP_OFF : op->de);

      /* a result, how far the GPU's may be from it, and both for each group of lanes */
#define RESULT(value, distance)                                                                  \
   EACH {                                                                                        \
      const vf x = a[k].f, y = b[k].f, z = c[k].f, xe = ae[k].f, ye = be[k].f, ze = ce[k].f;     \
      const vf r = (value);                                                                      \
      (void)y, (void)z, (void)xe, (void)ye, (void)ze;                                            \
      de[k].f = (distance);                                                                      \
      d[k].f = r;                                                                                \
   }                                                                                             \
   break
      /* the same for a function of one number at a time */
#define RESULT_1(value, distance)                                                                \
   for (unsigned i = 0; i < groups * 4; i++) {                                                   \
      const float x = a[i / 4].fs[i % 4], xe = ae[i / 4].fs[i % 4], r = (value);                 \
      de[i / 4].fs[i % 4] = (distance);                                                          \
      d[i / 4].fs[i % 4] = r;                                                                    \
   }                                                                                             \
   break
#define BITS(value) EACH d[k].u = (vu)(value); break
      /* a step: the furthest it goes over the numbers the GPU's may be */
#define STEPPED(function) RESULT_1(function(x), fmaxf(r - function(x - xe), function(x + xe) - r))
      /* two floats compared: decided when they are further apart than both may be off, or equal
       * and neither off. (A NaN is neither.) */
#define COMPARED(operator)                                                                       \
   EACH {                                                                                        \
      const vf s = ae[k].f + be[k].f, gap = v_abs(a[k].f - b[k].f);                              \
      const vi sure = (gap > s + FLT_MIN) | ((s == 0.0f) & (gap == 0.0f));                             \
      close |= mask[k].u & ~(vu)sure;                                                            \
      d[k].i = a[k].f operator b[k].f;                                                           \
   }                                                                                             \
   break

      switch ((enum code)op->code) {
      case OP_COPY: BITS(a[k].u);
      case OP_AND: BITS(a[k].u & b[k].u);
      case OP_ANDN: BITS(a[k].u & ~b[k].u);
      case OP_SKIP: {
         vu any = { 0 };
         EACH any |= a[k].u;
         if (!v_any(any))
            pc = op->imm - 1;
         continue;
      }
      case OP_ENTER:
         turns[op->imm] = 0;
         continue;
      case OP_AGAIN: {
         vu any = { 0 };
         EACH any |= a[k].u;
         if (!v_any(any))
            continue;
         steps += pc - op->imm;
         if (++turns[op->imm2] >= MAX_TURNS || steps > MAX_STEPS)
            return RWA_BOUNDS_LONG;
         pc = op->imm - 1;
         continue;
      }
      case OP_MOVE:
         EACH {
            d[k].u = (a[k].u & mask[k].u) | (d[k].u & ~mask[k].u);
            de[k].u = (ae[k].u & mask[k].u) | (de[k].u & ~mask[k].u);
         }
         continue;
      case OP_EXACT:
         EACH close |= mask[k].u & (vu)~(a[k].f == 0.0f);
         continue;

      case OP_LOAD:
      case OP_LOAD_AT: {
         const struct air_bounds_memory constants = { p->constant_data, p->constant_size };
         const struct air_bounds_memory *from = op->space == SPACE_UBO ? &draw->ubo[op->b]
                                                : op->space == SPACE_SSBO ? &draw->ssbo[op->b]
                                                                          : &constants;
         const size_t bytes = 4 * op->imm2;
         uint32_t v[8] = { 0 };
         for (unsigned i = 0; i < groups * 4; i++) {
            const bool here = mask[i / 4].us[i % 4] != 0;
            if (op->code == OP_LOAD_AT || i == 0) {
               const size_t at = op->code == OP_LOAD ? op->imm : (uint32_t)(op->imm + a[i / 4].us[i % 4]);
               /* (a place that is not a word's own is one the GPU would round down) */
               inside = from->data && !(at & 3) && at <= from->size && bytes <= from->size - at;
               if (inside)
                  memcpy(v, (const uint8_t *)from->data + at, bytes);
            }
            outside |= here && !inside;
            if (here || !op->masked)
               put_lane(REG(op->d), groups, op->imm2, i, v);
         }
         continue;
      }
      case OP_ATTRIBUTE: {
         const struct air_bounds_attribute *from = &draw->attribute[op->imm];
         const unsigned bytes = util_format_get_blocksize(from->format);
         /* a fraction made of a whole number is rounded; a half may be a denormal; a float and a
          * whole number come as they are */
         const bool fraction = util_format_is_unorm(from->format) || util_format_is_snorm(from->format);
         const bool rounded = fraction || (util_format_is_float(from->format) &&
                                           util_format_get_component_bits(from->format, UTIL_FORMAT_COLORSPACE_RGB, 0) < 32);
         for (unsigned i = 0; i < groups * 4; i++) {
            const unsigned vertex = i < draw->count ? i : 0;
            const bool here = mask[i / 4].us[i % 4] != 0;
            union texel v = { { 0 } }, off = { { 0 } };
            outside |= here && !fetch(from, bytes, from->divisor
                                                      ? draw->base_instance + draw->instance[vertex] / from->divisor
                                                      : draw->vertex[vertex], &v);
            for (unsigned n = 0; rounded && n < 4; n++)
               off.f[n] = fraction ? fabsf(v.f[n]) * DIVISION
                        : v.f[n] != 0 && fabsf(v.f[n]) < LEAST_HALF ? LEAST_HALF : 0;
            if (here || !op->masked) {
               put_lane(REG(op->d), groups, op->imm2, i, v.u);
               put_lane(REG(op->de), groups, op->imm2, i, off.u);
            }
         }
         continue;
      }

      case OP_IADD: BITS(a[k].u + b[k].u);
      case OP_ISUB: BITS(a[k].u - b[k].u);
      case OP_IMUL: BITS(a[k].u * b[k].u);
      case OP_INEG: BITS(-a[k].u);
      case OP_NOT: BITS(~a[k].u);
      case OP_OR: BITS(a[k].u | b[k].u);
      case OP_XOR: BITS(a[k].u ^ b[k].u);
      case OP_SHL: BITS(a[k].u << (b[k].u & 31));
      case OP_SHR: BITS(a[k].u >> (b[k].u & 31));
      case OP_SAR: BITS(a[k].i >> (b[k].i & 31));
      case OP_IEQ: BITS(a[k].u == b[k].u);
      case OP_INE: BITS(a[k].u != b[k].u);
      case OP_ILT: BITS(a[k].i < b[k].i);
      case OP_IGE: BITS(a[k].i >= b[k].i);
      case OP_ULT: BITS(a[k].u < b[k].u);
      case OP_UGE: BITS(a[k].u >= b[k].u);
      case OP_IMIN: BITS(v_select(a[k].i < b[k].i, a[k].f, b[k].f));
      case OP_IMAX: BITS(v_select(a[k].i < b[k].i, b[k].f, a[k].f));
      case OP_UMIN: BITS(v_select(a[k].u < b[k].u, a[k].f, b[k].f));
      case OP_UMAX: BITS(v_select(a[k].u < b[k].u, b[k].f, a[k].f));
      case OP_SELECT: BITS(v_select(a[k].i, b[k].f, c[k].f));
      case OP_EVAL:
         run_eval(p, &p->evals[op->imm], reg, groups, mask, op->masked);
         continue;

      case OP_FSELECT: RESULT(v_select((vi)x, y, z), v_select((vi)x, ye, ze));
      case OP_FNEG: RESULT(-x, xe);
      case OP_FABS: RESULT(v_abs(x), xe);
      case OP_FADD: RESULT(x + y, xe + ye + (v_abs(x) + v_abs(y)) * SUM + TINY);
      case OP_FSUB: RESULT(x - y, xe + ye + (v_abs(x) + v_abs(y)) * SUM + TINY);
      case OP_FMUL: RESULT(x * y, v_abs(x) * ye + v_abs(y) * xe + xe * ye + v_abs(r) * ROUNDING + TINY);
      case OP_FMAD:
         RESULT(x * y + z, v_abs(x) * ye + v_abs(y) * xe + xe * ye + ze +
                           (v_abs(x * y) + v_abs(z)) * (SUM + ROUNDING) + TINY);
      case OP_FDIV:
         /* (a divisor that may be 0: anything) */
         RESULT(x / y, v_select(v_abs(y) - ye > FLT_MIN,
                                (xe + v_abs(r) * ye) / (v_abs(y) - ye) + v_abs(r) * DIVISION + TINY,
                                (vf){ INFINITY, INFINITY, INFINITY, INFINITY }));
      case OP_FMIN:
      case OP_FMAX:
      case OP_FSAT:
         /* a NaN is dropped by some and kept by others. (The two distances are added, where the
          * larger would do: a distance that is not a number stays one.) */
         EACH {
            const vf x = a[k].f, y = op->code == OP_FSAT ? (vf){ 0 } : b[k].f;
            const vf xe = ae[k].f, ye = be[k].f, one = { 1, 1, 1, 1 };
            vf r = v_select(op->code == OP_FMIN ? x < y : x > y, x, y);
            if (op->code == OP_FSAT)
               r = v_select(r < one, r, one);
            de[k].f = v_select((x == x) & (y == y), xe + ye,
                               (vf){ INFINITY, INFINITY, INFINITY, INFINITY });
            d[k].f = r;
         }
         break;
      case OP_FSQRT:
         /* (the root of what the GPU may have below 0 is no number; a denormal's worth is not) */
         RESULT_1(sqrtf(x), x < 0 || x - xe < -0x1p-100f ? INFINITY : (r > 0 ? fminf(xe / r, sqrtf(xe)) : sqrtf(xe)) +
                                               r * DIVISION + 0x1p-62f);
      case OP_FRSQ:
         RESULT_1(1 / sqrtf(x), x - xe > FLT_MIN ? 0.5f * xe / ((x - xe) * sqrtf(x - xe)) + r * DIVISION
                                                 : INFINITY);
      case OP_FFLOOR: STEPPED(floorf);
      case OP_FCEIL: STEPPED(ceilf);
      case OP_FTRUNC: STEPPED(truncf);
      case OP_FROUND: STEPPED(rintf);
      case OP_FFRACT:
         RESULT_1(x - floorf(x), floorf(x - xe) == floorf(x + xe) ? xe + ROUNDING
                                  : xe < 1 ? 1 : INFINITY);
      /* (the GPU brings the angle into one turn itself, by a product that is rounded) */
      case OP_FSIN: RESULT_1(sinf(x), xe + SINE + fabsf(x) * DIVISION);
      case OP_FCOS: RESULT_1(cosf(x), xe + SINE + fabsf(x) * DIVISION);
      case OP_FEXP2:
         /* 2^e - 1 is at most e for e in 0..1 */
         RESULT_1(exp2f(x), xe <= 1 ? r * (xe + (8 + fabsf(x)) * DIVISION) + TINY : INFINITY);
      case OP_FLOG2:
         RESULT_1(log2f(x), x - xe > FLT_MIN ? 1.4427f * xe / (x - xe) + (1 + fabsf(r)) * DIVISION
                                             : INFINITY);
      case OP_FHALF:
         RESULT_1(_mesa_half_to_float(_mesa_float_to_half(x)),
                  xe == 0 && r == x && (r == 0 || fabsf(r) >= LEAST_HALF)
                     ? 0 : xe + fabsf(r) * HALF + LEAST_HALF);
      case OP_I2F:
         EACH {
            d[k].f = __builtin_convertvector(a[k].i, vf);
            de[k].f = v_select(v_abs(d[k].f) > 0x1p24f, v_abs(d[k].f) * ROUNDING, (vf){ 0 });
         }
         break;
      case OP_U2F:
         EACH {
            d[k].f = __builtin_convertvector(a[k].u, vf);
            de[k].f = v_select(d[k].f > 0x1p24f, d[k].f * ROUNDING, (vf){ 0 });
         }
         break;

      case OP_F2I:
      case OP_F2U:
         for (unsigned i = 0; i < groups * 4; i++) {
            const float x = a[i / 4].fs[i % 4], xe = ae[i / 4].fs[i % 4], t = truncf(x);
            const bool whole = op->code == OP_F2I;
            const bool in = whole ? t >= -0x1p31f && t < 0x1p31f : t >= 0 && t < 0x1p32f;
            if (!in || truncf(x - xe) != t || truncf(x + xe) != t)
               close[i % 4] |= mask[i / 4].us[i % 4];
            d[i / 4].us[i % 4] = !in ? 0 : whole ? (uint32_t)(int32_t)t : (uint32_t)t;
         }
         break;
      case OP_FLT: COMPARED(<);
      case OP_FGE: COMPARED(>=);
      case OP_FEQ: COMPARED(==);
      case OP_FNE: COMPARED(!=);
      }

      if (op->masked) {
         union lanes *to = REG(op->d), *to_off = REG(op->de);
         EACH to[k].u = (d[k].u & mask[k].u) | (to[k].u & ~mask[k].u);
         if (op->de != REG_ALL)
            EACH to_off[k].u = (de[k].u & mask[k].u) | (to_off[k].u & ~mask[k].u);
      }
   }
   if (outside)
      return RWA_BOUNDS_READ;
   if (v_any(close))
      return RWA_BOUNDS_CLOSE;

   for (unsigned i = 0; i < draw->count; i++) {
#define OUT(n, off) REG(p->position[n][off])[i / 4].fs[i % 4]
      out[i] = (struct rwa_bounds_vertex){ OUT(0, 0), OUT(1, 0), OUT(2, 0),
                                           OUT(0, 1), OUT(1, 1), OUT(2, 1) };
#undef OUT
   }
   return RWA_BOUNDS_NARROWED;
}

/* -- around a run ------------------------------------------------------------------------------ */

void
air_bounds_caller(const unsigned *scissor, const float viewport[4], const unsigned size[2], unsigned box[4])
{
   for (unsigned axis = 0; axis < 2; axis++) {
      const float a = viewport[axis], b = viewport[axis] + viewport[2 + axis];
      const float all = (float)size[axis];
      box[axis] = scissor ? MIN2(scissor[axis], size[axis]) : 0;
      box[2 + axis] = scissor ? (unsigned)MIN2((uint64_t)scissor[axis] + scissor[2 + axis], size[axis]) : size[axis];
      /* (a viewport that is not a number cuts nothing, and will place no vertex) */
      if (isfinite(a) && isfinite(b)) {
         box[axis] = MAX2(box[axis], (unsigned)CLAMP(floorf(MIN2(a, b)), 0.0f, all));
         box[2 + axis] = MIN2(box[2 + axis], (unsigned)CLAMP(ceilf(MAX2(a, b)), 0.0f, all));
      }
   }
}

unsigned
air_bounds_vertices(const struct rwa_draw *draw, const void *indices, unsigned index_size, bool strip,
                    unsigned instances, uint32_t *vertex, uint32_t *instance)
{
   unsigned count = 0;

   for (unsigned i = 0; i < draw->vertex_count; i++) {
      uint32_t v = draw->vertex_start + i;
      if (index_size) {
         v = index_size == 2 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i];
         if (strip && v == (index_size == 2 ? UINT16_MAX : UINT32_MAX))
            continue;      /* (it cuts the strip, and names no vertex) */
         v += (uint32_t)draw->base_vertex;
         unsigned known = 0;
         while (known < count && vertex[known] != v)
            known++;
         if (known < count)
            continue;
      }
      instance[count] = 0;
      vertex[count++] = v;
   }
   const unsigned once = count;
   for (unsigned i = 1; i < instances; i++) {
      for (unsigned k = 0; k < once; k++) {
         instance[count] = i;
         vertex[count++] = vertex[k];
      }
   }
   return count;
}

/* The furthest a vertex may be from the attachment's corner, in texels, and the vaguest its place
 * may be: past them nothing would be gained, or the GPU's own clipping would have a say. */
#define FURTHEST 32768.0f
#define VAGUEST  32.0f

enum rwa_bounds
air_bounds_narrow(const struct rwa_bounds_vertex *vertex, unsigned count, const float viewport[4],
                  const unsigned caller[4], unsigned box[4])
{
   /* the transform rwa_render_draw gives Gallium: y points up */
   const float scale[2] = { viewport[2] / 2.0f, -(viewport[3] / 2.0f) };
   const float centre[2] = { viewport[0] + viewport[2] / 2.0f, viewport[1] + viewport[3] / 2.0f };
   float low[2] = { INFINITY, INFINITY }, high[2] = { -INFINITY, -INFINITY };

   for (unsigned i = 0; i < count; i++) {
      const struct rwa_bounds_vertex *v = &vertex[i];
      const float clip[2] = { v->x, v->y }, off[2] = { v->x_off, v->y_off };
      const float least = v->w - v->w_off;
      /* (written so that what is not a number fails) */
      if (!(least > 1e-6f) || !(v->w < 1e30f))
         return RWA_BOUNDS_NOWHERE;
      for (unsigned axis = 0; axis < 2; axis++) {
         const float ndc = clip[axis] / v->w, place = ndc * scale[axis];
         const float at = place + centre[axis];
         const float vague = (off[axis] + fabsf(ndc) * v->w_off) / least * fabsf(scale[axis]) +
                             (fabsf(place) + fabsf(centre[axis])) * (2 * DIVISION);
         if (!(fabsf(at) < FURTHEST) || !(vague < VAGUEST))
            return RWA_BOUNDS_NOWHERE;
         low[axis] = MIN2(low[axis], at - vague);
         high[axis] = MAX2(high[axis], at + vague);
      }
   }
   for (unsigned axis = 0; axis < 2; axis++) {
      const int from = (int)caller[axis], to = (int)caller[2 + axis];
      /* one texel more: the GPU places a vertex on a grid of its own, 256 to a texel, and an
       * MSAA sample is not at the texel's centre */
      box[axis] = (unsigned)CLAMP((int)floorf(low[axis]) - 1, from, to);
      box[2 + axis] = (unsigned)CLAMP((int)ceilf(high[axis]) + 1, from, to);
   }
   if (air_bounds_area(box) == 0) {
      /* Nothing of the draw is inside. It is made all the same, over one texel it does not touch:
       * its vertex stage runs and the queries around it count it. (An empty scissor is not this:
       * V3D takes the last texel of one for -1, which is the whole attachment.) */
      box[0] = caller[0];
      box[1] = caller[1];
      box[2] = box[0] + 1;
      box[3] = box[1] + 1;
   }
   /* (an eighth less is not worth one of the sixteen rectangles V3D's driver keeps for a job) */
   return air_bounds_area(box) <= air_bounds_area(caller) / 8 * 7 ? RWA_BOUNDS_NARROWED : RWA_BOUNDS_WIDE;
}

const char *
air_bounds_name(enum rwa_bounds how)
{
   static const char *const names[RWA_BOUNDS_COUNT] = {
      [RWA_BOUNDS_NARROWED] = "narrowed",
      [RWA_BOUNDS_COVERED] = "the pass draws as wide already",
      [RWA_BOUNDS_SMALL] = "its own rectangle is small",
      [RWA_BOUNDS_PRIMITIVE] = "it draws points or lines",
      [RWA_BOUNDS_MANY] = "it has too many vertices",
      [RWA_BOUNDS_STAGE] = "its vertex stage is not followed",
      [RWA_BOUNDS_BUFFER] = "a buffer it reads is not mapped",
      [RWA_BOUNDS_GPU_WROTE] = "the GPU wrote a buffer it reads",
      [RWA_BOUNDS_READ] = "it reads outside a buffer",
      [RWA_BOUNDS_CLOSE] = "a rounding decides what it does",
      [RWA_BOUNDS_LONG] = "it loops for too long",
      [RWA_BOUNDS_NOWHERE] = "a vertex cannot be placed",
      [RWA_BOUNDS_WIDE] = "its vertices are as wide as its own rectangle",
   };
   return how < RWA_BOUNDS_COUNT ? names[how] : "no such answer";
}
