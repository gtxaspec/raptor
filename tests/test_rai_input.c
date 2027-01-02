/*
 * rai's model input: which frames go in as they are, and what the others are
 * resized to. libraptor_hal_nn's resize is a stand-in that says what it was
 * asked for.
 */

#include "greatest.h"

#include <stdlib.h>
#include <string.h>

#include "../rai/rai_input.h"

struct rss_nn_resize {
	int sw, sh;
	size_t bytes;
};

static int g_made, g_freed, g_refuse, g_fail;

rss_nn_resize_t *hal_nn_resize_for(const rss_nn_tensor_t *in, int sw, int sh)
{
	rss_nn_resize_t *r = g_refuse ? NULL : malloc(sizeof(*r));

	if (r) {
		*r = (rss_nn_resize_t){sw, sh, in->bytes};
		g_made++;
	}
	return r;
}

int hal_nn_resize_nv12(rss_nn_resize_t *r, const uint8_t *nv12, uint8_t *dst)
{
	memset(dst, nv12[0] + 1, r->bytes);
	return g_fail ? RSS_ERR : RSS_OK;
}

void hal_nn_resize_free(rss_nn_resize_t *r)
{
	g_freed += r != NULL;
	free(r);
}

static rss_nn_tensor_t image(rss_nn_dtype_t dtype, int w, int h)
{
	rss_nn_tensor_t t = {.dtype = dtype, .rank = 3, .dims = {h, w, 3}};

	t.bytes = (size_t)w * h * 3 / (dtype == RSS_NN_NV12 ? 2 : 1);
	g_made = g_freed = g_refuse = g_fail = 0;
	return t;
}

TEST rai_input_nv12_same_size_is_the_frame(void)
{
	rss_nn_tensor_t in = image(RSS_NN_NV12, 64, 32);
	uint8_t frame[1] = {7};
	rai_input_t inp;

	ASSERT_EQ(0, rai_input_setup(&inp, &in, 64, 32));
	ASSERT_EQ((const void *)frame, rai_input_frame(&inp, frame));
	ASSERT_EQ(0, g_made);
	ASSERT_EQ(NULL, inp.buf);
	rai_input_free(&inp);
	PASS();
}

/* The size turned on its side is another size. */
TEST rai_input_others_are_resized(void)
{
	static const struct {
		rss_nn_dtype_t dtype;
		int w, h;
	} c[] = {{RSS_NN_NV12, 96, 54}, {RSS_NN_NV12, 64, 30}, {RSS_NN_NV12, 62, 32},
		 {RSS_NN_NV12, 32, 64}, {RSS_NN_U8, 96, 54},   {RSS_NN_U8, 64, 32}};

	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		rss_nn_tensor_t in = image(c[i].dtype, 64, 32);
		uint8_t frame[1] = {7};
		const uint8_t *got;
		rai_input_t inp;

		ASSERT_EQ(0, rai_input_setup(&inp, &in, c[i].w, c[i].h));
		ASSERT_EQ(1, g_made);
		ASSERT_EQ(c[i].w, inp.rs->sw);
		ASSERT_EQ(c[i].h, inp.rs->sh);
		got = rai_input_frame(&inp, frame);
		ASSERT(got && got != frame);
		ASSERT_EQ(8, got[0]);
		ASSERT_EQ(8, got[in.bytes - 1]);
		rai_input_free(&inp);
		ASSERT_EQ(1, g_freed);
		rai_input_free(&inp); /* again: model_free() runs on every way out */
		ASSERT_EQ(1, g_freed);
	}
	PASS();
}

TEST rai_input_refusals(void)
{
	rss_nn_tensor_t in = image(RSS_NN_F32, 64, 32);
	uint8_t frame[1] = {7};
	rai_input_t inp;

	ASSERT_EQ(-1, rai_input_setup(&inp, &in, 64, 32));
	in = image(RSS_NN_NV12, 64, 32);
	in.rank = 2;
	ASSERT_EQ(-1, rai_input_setup(&inp, &in, 64, 32));
	in = image(RSS_NN_NV12, 64, 32);
	g_refuse = 1;
	ASSERT_EQ(-1, rai_input_setup(&inp, &in, 96, 54));
	ASSERT_EQ(NULL, inp.buf);
	in = image(RSS_NN_NV12, 64, 32);
	g_fail = 1;
	ASSERT_EQ(0, rai_input_setup(&inp, &in, 96, 54));
	ASSERT_EQ(NULL, rai_input_frame(&inp, frame));
	rai_input_free(&inp);
	PASS();
}

SUITE(rai_input_suite)
{
	RUN_TEST(rai_input_nv12_same_size_is_the_frame);
	RUN_TEST(rai_input_others_are_resized);
	RUN_TEST(rai_input_refusals);
}
