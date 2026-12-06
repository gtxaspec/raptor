/*
 * rvd_model_conf.h -- [motion] keys of the yolo detector
 *
 * A model's own keys come from its model.conf (thingino-ai
 * docs/model-conf.md): X.conf, or X.bin.conf, beside [motion] model = X.bin.
 * They are defaults: a key with a value in raptor.conf's [motion] wins, and
 * an empty value there counts as unset (the web UI writes empty fields).
 *
 * A value that is out of range or malformed is logged and left out (the
 * default is used instead); one that does not fit is cut. Each one counts
 * in warnings. An unknown preprocess is the one value that is refused.
 */

#ifndef RVD_MODEL_CONF_H
#define RVD_MODEL_CONF_H

#include <stddef.h>

#include <raptor_hal.h>
#include <rss_common.h>

typedef struct {
	rss_config_t *own;  /* raptor.conf */
	rss_config_t *side; /* the model's conf, NULL = none */
	char path[256];	    /* side's path */
	const char *from;   /* where the last value came from (for messages) */
	int used;	    /* keys whose value came from side */
	int overridden;	    /* keys side has that raptor.conf set */
	int warnings;	    /* values left out or cut, each logged */
} rvd_model_conf_t;

/* Load the conf beside model, if there is one. */
void rvd_model_conf_open(rvd_model_conf_t *mc, rss_config_t *own, const char *model);

/* Log how many keys came from the model's conf and free it. */
void rvd_model_conf_close(rvd_model_conf_t *mc);

/* [motion] key: raptor.conf, else the model's conf; NULL = unset in both.
 * Probes store nothing in either config. Valid until close. */
const char *rvd_model_key(rvd_model_conf_t *mc, const char *key);

/* Unset or empty = stretch; RSS_ERR for any other name than stretch or
 * letterbox. Whether the backend does that fit is its call. */
int rvd_model_preprocess(const char *s, rss_ivs_preprocess_t *out);

/*
 * Fill jp's num_classes, conf/nms thresholds, class_threshold, anchors and
 * preprocess, and split class_names into names (size bytes, the strings)
 * and name[] (per class id, NULL = none). RSS_ERR on an unknown preprocess.
 */
int rvd_model_keys(rvd_model_conf_t *mc, rss_ivs_jzdl_param_t *jp, char *names, size_t size,
		   const char *name[RSS_IVS_MAX_CLASSES]);

#endif
