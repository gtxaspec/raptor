/* rod_canvas.h -- size OSD bitmaps for the frame reaching the OSD group. */
#ifndef ROD_CANVAS_H
#define ROD_CANVAS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <rss_common.h>

static inline const char *rod_canvas_rotation(rss_config_t *cfg, int s)
{
	/* When stream1 is disabled, slot 1 can belong to a second sensor. */
	if (s == 0 || (s == 1 && rss_config_get_bool(cfg, "stream1", "enabled", true)))
		return rss_config_get_str(cfg, s == 0 ? "stream0" : "stream1", "rotation", "0");
	return "0";
}

/* Clip text, images and receipts to the output. The detection overlay
 * always occupies the entire canvas. Keep source sizes for font scaling. */
static inline void rod_region_size(int width, int height, const char *rotation, bool full_frame,
				   uint32_t *w, uint32_t *h)
{
	if (strcmp(rotation, "90") == 0 || strcmp(rotation, "270") == 0) {
		int tmp = width;
		width = height;
		height = tmp;
	}
	if (full_frame || (width > 0 && *w > (uint32_t)width))
		*w = (uint32_t)width;
	if (full_frame || (height > 0 && *h > (uint32_t)height))
		*h = (uint32_t)height;
}

#endif /* ROD_CANVAS_H */
