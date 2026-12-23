/*
 * tests/dtv_hevc_vectors_gen.c: makes tests/fixtures/dtv_hevc_fifo.h -- the command FIFOs of a few
 * small pictures, written by Pectin's own command emitters (media/hevc/lib/emit.c: its CABAC
 * context writer, its messages, its parameters, its regions and its waits), for the host test of
 * the HEVC decoder's cores (tests/dtv_hevc_host.c).
 *
 * NOT built by the tests: it needs Pectin's tree, which is read only and not in the repository.
 * To make the fixture again, at Pectin commit 83945a2:
 *
 *   clang -std=gnu11 -I<pectin>/media/hevc/lib tests/dtv_hevc_vectors_gen.c -o /tmp/dtv_hevc_gen
 *   /tmp/dtv_hevc_gen > tests/fixtures/dtv_hevc_fifo.h
 *
 * The headers of each picture are filled by hand the way an encoder of the Main profile fills
 * them (the defaults are Pectin's parser's, params.c), so that the emitters write exactly what
 * they write for such a picture; the slice data itself is not decoded here, only pointed at.
 * What comes out is checked by the test with Pectin's own checker (hfe_check_fifo), which is
 * the kernel's, and run in the model of the decoder.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emit.c"

#define MH_BITSTREAM_BASE HFE_MIN_IOVA /* 0x10000: where a program's bitstream counts from */

#define PICTURES 5

struct vector {
	const char *name;
	uint32_t width, height, depth, log2_ctb;
	int32_t poc;
	uint8_t frame, write_motion, has_collocated, collocated, ref_count;
	uint8_t ref_frame[HFE_MAX_REFS];
	int32_t ref_poc[HFE_MAX_REFS];
	uint32_t config2, segments, bitstream_bytes, data_offset;
	uint32_t count;
	uint64_t fifo[2048];
} v[PICTURES];

static void set_parameters(struct hfe_sps *s, struct hfe_pps *p, uint32_t width, uint32_t height,
			   uint32_t depth, uint32_t log2_ctb, int wavefront)
{
	memset(s, 0, sizeof *s);
	memset(p, 0, sizeof *p);
	s->max_sub_layers = 1;
	s->width = (uint16_t)width;
	s->height = (uint16_t)height;
	s->depth_luma = s->depth_chroma = (uint8_t)depth;
	s->log2_min_cb = 3;
	s->log2_ctb = (uint8_t)log2_ctb;
	s->log2_min_tb = 2;
	s->log2_max_tb = (uint8_t)(log2_ctb < 5 ? log2_ctb : 5);
	s->ctb_cols = (uint16_t)((width + (1u << log2_ctb) - 1u) >> log2_ctb);
	s->ctb_rows = (uint16_t)((height + (1u << log2_ctb) - 1u) >> log2_ctb);
	s->depth_inter = s->depth_intra = (uint8_t)(log2_ctb - s->log2_min_tb);
	s->amp = 1;
	s->sao = 1;
	s->pcm = 0;
	s->pcm_depth_luma = s->pcm_depth_chroma = 1; /* without PCM, the smallest legal values */
	s->log2_min_pcm = s->log2_max_pcm = 3;
	s->chroma_idc = 1;
	s->temporal_mvp = 1;
	s->strong_intra = 1;
	p->sps_id = 0;
	p->sign_hiding = 1;
	p->refs0 = 1;
	p->refs1 = 1;
	p->init_qp = 26;
	p->wavefront = (uint8_t)wavefront;
	p->cols = p->rows = p->uniform = 1;
	p->across_slices = 1;
	p->log2_merge = 2;
}

/* One picture, as decoder.c's start_picture, slice and hfe_finish do it: one or two slices. */
static void picture(struct vector *out, const char *name, uint32_t width, uint32_t height,
		    uint32_t depth, uint32_t log2_ctb, int wavefront, int type, int two_slices,
		    uint8_t frame, int32_t poc, uint8_t ref_count, const uint8_t *ref_frame,
		    const int32_t *ref_poc)
{
	struct hfe_decoder d;
	struct hfe_fifo f;
	struct hfe_sps *s = &d.sps[0];
	struct hfe_pps *p = &d.pps[0];
	struct hfe_slice h;

	memset(&d, 0, sizeof d);
	set_parameters(s, p, width, height, depth, log2_ctb, wavefront);
	memset(out, 0, sizeof *out);
	out->name = name;
	out->width = width;
	out->height = height;
	out->depth = depth;
	out->log2_ctb = log2_ctb;
	out->poc = poc;
	out->frame = frame;
	out->ref_count = ref_count;
	for (unsigned i = 0; i < HFE_MAX_REFS; i++) {
		out->ref_frame[i] = ref_frame[i];
		out->ref_poc[i] = ref_poc[i];
	}
	out->bitstream_bytes = 4096;
	out->data_offset = 10;

	memset(&h, 0, sizeof h);
	h.pps_id = 0;
	h.type = (uint8_t)type;
	h.nal_type =
	    type == SLICE_I ? NAL_IDR_W_RADL : 7u; /* RADL_R, an odd type: its motion is stored */
	h.qp = 26;
	h.sao_luma = h.sao_chroma = 1;
	h.across_slices = p->across_slices;
	h.data_offset = out->data_offset;
	h.data_bytes = 2000;
	d.picture.serial = 1;
	d.picture.poc = poc;
	d.picture.width = s->width;
	d.picture.height = s->height;
	d.picture.ctb_rows = s->ctb_rows;
	d.picture.depth = s->depth_luma;
	d.picture.log2_ctb = s->log2_ctb;
	d.picture.slot = frame;
	d.picture.ref_count = ref_count;
	for (unsigned i = 0; i < HFE_MAX_REFS; i++) {
		d.picture.ref_slot[i] =
		    i < ref_count ? ref_frame[i] : ref_frame[ref_count ? ref_count - 1u : 0u];
		d.picture.ref_poc[i] = ref_poc[i];
	}
	if (type != SLICE_I) {
		h.refs[0] = p->refs0;
		h.refs[1] = 0;
		h.list[0][0] = 0;
		h.temporal_mvp = 1;
		h.from_l0 = 1;
		h.collocated = 0;
		h.max_merge = 2;
		d.picture.has_collocated = 1;
		d.picture.collocated = 0;
		out->has_collocated = 1;
		out->collocated = 0;
	}
	/* decoder.c: motion is stored when temporal prediction may use the picture, an IDR
	 * included. */
	d.picture.write_motion = s->temporal_mvp && ((h.nal_type & 1u) || h.nal_type >= 16u ||
						     h.temporal_id + 1u < s->max_sub_layers);
	out->write_motion = d.picture.write_motion;
	out->config2 = d.picture.config2 =
	    hfe_config2(s, p, h.temporal_mvp, d.picture.write_motion);
	d.col_bd[1] = s->ctb_cols;
	d.row_bd[1] = s->ctb_rows;
	d.busy = 1;
	f.entry = out->fifo;
	f.capacity = sizeof out->fifo / sizeof out->fifo[0];
	f.count = 0;
	hfe_emit_segment(&d, &f, s, p, &h, MH_BITSTREAM_BASE);
	d.picture.segments = 1;
	if (two_slices) {
		/* A slice a CTB row: each starts at x = 0, which wavefront allows. */
		struct hfe_slice second = h;
		uint32_t ts = s->ctb_cols, x = (ts - 1u) % s->ctb_cols, y = (ts - 1u) / s->ctb_cols;

		hfe_emit_end(&d, &f, s, p, x, y, false);
		second.address = s->ctb_cols;
		second.data_offset = 2000;
		hfe_emit_segment(&d, &f, s, p, &second, MH_BITSTREAM_BASE);
		d.picture.segments = 2;
		ts = (uint32_t)s->ctb_cols * s->ctb_rows;
		hfe_emit_end(&d, &f, s, p, (ts - 1u) % s->ctb_cols, (ts - 1u) / s->ctb_cols, true);
	} else {
		uint32_t ts = (uint32_t)s->ctb_cols * s->ctb_rows;

		hfe_emit_end(&d, &f, s, p, (ts - 1u) % s->ctb_cols, (ts - 1u) / s->ctb_cols, true);
	}
	out->segments = d.picture.segments;
	out->count = f.count;
	if (f.count > f.capacity) {
		fprintf(stderr, "%s: %u commands, over the vector\n", name, f.count);
		exit(1);
	}
}

int main(void)
{
	static const uint8_t no_refs[HFE_MAX_REFS] = {0};
	static const int32_t no_pocs[HFE_MAX_REFS] = {0};
	static const uint8_t ref0[HFE_MAX_REFS] = {0};
	static const int32_t poc0[HFE_MAX_REFS] = {0};
	unsigned i, j;

	picture(&v[0], "intra 64x64, one CTB, 8 bits", 64, 64, 8, 6, 0, SLICE_I, 0, 0, 0, 0,
		no_refs, no_pocs);
	picture(&v[1], "intra 128x64, CTB 32, wavefront", 128, 64, 8, 5, 1, SLICE_I, 0, 1, 1, 0,
		no_refs, no_pocs);
	picture(&v[2], "intra 128x64, CTB 32, wavefront, two slices", 128, 64, 8, 5, 1, SLICE_I, 1,
		2, 2, 0, no_refs, no_pocs);
	picture(&v[3], "predicted 128x64, CTB 32, wavefront, collocated frame 0", 128, 64, 8, 5, 1,
		SLICE_P, 0, 3, 3, 1, ref0, poc0);
	picture(&v[4], "intra 64x64, CTB 16, wavefront, 10 bits", 64, 64, 10, 4, 1, SLICE_I, 0, 4,
		4, 0, no_refs, no_pocs);

	printf("/*\n");
	printf(" * tests/fixtures/dtv_hevc_fifo.h: the command FIFOs of small pictures, for "
	       "tests/dtv_hevc_host.c.\n");
	printf(" *\n");
	printf(" * GENERATED by tests/dtv_hevc_vectors_gen.c from Pectin's own command emitters\n");
	printf(" * (media/hevc/lib/emit.c at commit 83945a2, MIT): do not edit.  Each picture's "
	       "headers were filled\n");
	printf(" * by hand the way an encoder of the Main profile fills them; the commands are "
	       "what Pectin's\n");
	printf(" * emitters write for them.  The addresses are the ones a program writes: it "
	       "counts from\n");
	printf(" * MH_BITSTREAM_BASE.\n");
	printf(" */\n");
	printf("#ifndef DTV_HEVC_FIFO_H\n#define DTV_HEVC_FIFO_H\n\n");
	printf("#include <stdint.h>\n\n");
	printf("/* What a program submits with one FIFO: the fields of its struct mh_job "
	       "(dtv_hevc_uapi.h) that the\n");
	printf(" * check looks at, and where the slice data lies in the bitstream buffer. */\n");
	printf("struct dtv_hevc_fifo_vector {\n");
	printf("    const char *name;\n");
	printf("    uint32_t width, height, depth, log2_ctb;\n");
	printf("    int32_t poc;\n");
	printf("    uint8_t frame, write_motion, has_collocated, collocated, ref_count;\n");
	printf("    uint8_t ref_frame[16];\n");
	printf("    int32_t ref_poc[16];\n");
	printf("    uint32_t config2, segments, bitstream_bytes, data_offset;\n");
	printf("    uint32_t count; /* commands */\n");
	printf("    const uint64_t *fifo;\n");
	printf("};\n");
	for (i = 0; i < PICTURES; i++) {
		printf("\nstatic const uint64_t kHevcFifo%u[%u] = {\n", i, v[i].count);
		for (j = 0; j < v[i].count; j++) {
			printf("    0x%016llx,%s", (unsigned long long)v[i].fifo[j],
			       (j % 4) == 3u || j + 1u == v[i].count ? "\n" : " ");
		}
		printf("};\n");
	}
	printf("\n/* What a program submits with each FIFO: the fields of its struct mh_job. */\n");
	printf("static const struct dtv_hevc_fifo_vector kHevcVectors[%u] = {\n", PICTURES);
	for (i = 0; i < PICTURES; i++) {
		printf("    {.name = \"%s\", .width = %u, .height = %u, .depth = %u, .log2_ctb = "
		       "%u, .poc = %d,\n",
		       v[i].name, v[i].width, v[i].height, v[i].depth, v[i].log2_ctb, v[i].poc);
		printf("     .frame = %u, .write_motion = %u, .has_collocated = %u, .collocated = "
		       "%u, .ref_count = %u,\n",
		       v[i].frame, v[i].write_motion, v[i].has_collocated, v[i].collocated,
		       v[i].ref_count);
		printf("     .ref_frame = {");
		for (j = 0; j < HFE_MAX_REFS; j++) {
			printf("%s%u", j ? ", " : "", v[i].ref_frame[j]);
		}
		printf("}, .ref_poc = {");
		for (j = 0; j < HFE_MAX_REFS; j++) {
			printf("%s%d", j ? ", " : "", v[i].ref_poc[j]);
		}
		printf("},\n");
		printf("     .config2 = 0x%08x, .segments = %u, .bitstream_bytes = %u, "
		       ".data_offset = %u, .count = %u,\n",
		       v[i].config2, v[i].segments, v[i].bitstream_bytes, v[i].data_offset,
		       v[i].count);
		printf("     .fifo = kHevcFifo%u},\n", i);
	}
	printf("};\n\n#endif /* DTV_HEVC_FIFO_H */\n");
	return 0;
}
