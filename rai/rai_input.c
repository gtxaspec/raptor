/*
 * rai_input.c -- a ring frame as the model's image input (rai_input.h)
 */

#include <stdlib.h>

#include "rai_input.h"

int rai_input_setup(rai_input_t *inp, const rss_nn_tensor_t *in, int w, int h)
{
	inp->rs = NULL;
	inp->buf = NULL;
	if ((in->dtype != RSS_NN_U8 && in->dtype != RSS_NN_NV12) || in->rank != 3)
		return -1;
	if (in->dtype == RSS_NN_NV12 && in->dims[1] == w && in->dims[0] == h)
		return 0;
	inp->rs = hal_nn_resize_for(in, w, h);
	inp->buf = malloc(in->bytes);
	if (!inp->rs || !inp->buf) {
		rai_input_free(inp);
		return -1;
	}
	return 0;
}

const void *rai_input_frame(rai_input_t *inp, const uint8_t *nv12)
{
	if (!inp->rs)
		return nv12;
	return hal_nn_resize_nv12(inp->rs, nv12, inp->buf) == RSS_OK ? inp->buf : NULL;
}

void rai_input_free(rai_input_t *inp)
{
	hal_nn_resize_free(inp->rs);
	free(inp->buf);
	inp->rs = NULL;
	inp->buf = NULL;
}
