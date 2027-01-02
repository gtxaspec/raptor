/*
 * rai_input.h -- a ring frame as the model's image input
 *
 * The input tensor says what it takes: RGB (RSS_NN_U8) or NV12. An NV12 input
 * of the frame's size takes the frame as it is; any other gets it resized.
 * Host-tested (tests/test_rai_input.c).
 */

#ifndef RAI_INPUT_H
#define RAI_INPUT_H

#include <stdint.h>

#include <raptor_hal_nn.h>

typedef struct {
	rss_nn_resize_t *rs; /* NULL: frames go in as they are */
	uint8_t *buf;	     /* the resized frame */
} rai_input_t;

/* For w x h NV12 frames; -1 when the input is no image rai can make. */
int rai_input_setup(rai_input_t *inp, const rss_nn_tensor_t *in, int w, int h);
/* What hal_nn_run takes for this frame, good until the next one; NULL on failure. */
const void *rai_input_frame(rai_input_t *inp, const uint8_t *nv12);
void rai_input_free(rai_input_t *inp);

#endif /* RAI_INPUT_H */
