/*
 * rvd_model.h -- the model file rvd loads for detection, and whether it may
 *
 * [motion] model names a path; a file name alone is a file in the image's
 * /usr/share/models. A card is searched for a file of the model's name
 * (/mnt/<device>/models) only when [rai] model_search opts in, and a model
 * found there loads only when its SHA-256 is [motion] model_sha256, unless
 * model_search = card-any, which loads it unchecked with a warning at every
 * load. Every engine parses the model as root, the vendor engines with a
 * closed parser, so a file on removable media is untrusted input
 * (raptor-docs 32-nn-pipeline-design.md, section 5).
 */

#ifndef RVD_MODEL_H
#define RVD_MODEL_H

#include <stddef.h>
#include <stdint.h>

/* The image's models folder, and the folders a card search looks in */
#define RVD_MODEL_IMAGE_DIR "/usr/share/models"
#define RVD_MODEL_CARD_DIRS "/mnt/*/models"

/* the largest model hashed or taken from a card */
#define RVD_MODEL_MAX_BYTES (64L * 1024 * 1024)
#define RVD_MODEL_MAX_TEXT  "64 MiB"

typedef enum {
	RVD_MODEL_SEARCH_IMAGE = 0, /* the path only (default) */
	RVD_MODEL_SEARCH_CARD,	    /* also a card, the model checked against model_sha256 */
	RVD_MODEL_SEARCH_CARD_ANY,  /* also a card, unchecked, with a warning */
} rvd_model_search_t;

/* "image" (or empty), "card" or "card-any"; -1 for anything else */
int rvd_model_search_parse(const char *s, rvd_model_search_t *out);

/*
 * The model to load: model resolved (a file name alone in image_dir); else,
 * when search allows a card, a file of its name in the folders card_dirs (a
 * glob pattern) matches, in their order: a regular file itself, not a
 * symlink, of at most RVD_MODEL_MAX_BYTES. sha256 is the 64 hex digits
 * model_sha256 gives, or NULL or "" for none. When set, the first of those
 * files whose SHA-256 matches loads, the configured one first; when not, the
 * configured file loads as it is, and a card's only under
 * RVD_MODEL_SEARCH_CARD_ANY, with a warning. Logs where the model was found
 * and every refusal with its reason. Writes the path to out and returns 0, or
 * returns -1 (also when the path does not fit in out).
 */
int rvd_model_resolve(const char *model, rvd_model_search_t search, const char *sha256,
		      const char *image_dir, const char *card_dirs, char *out, size_t size);

/* SHA-256 of the file at path into out (32 bytes); 0, or -1 if it cannot be read */
int rvd_model_sha256_file(const char *path, uint8_t out[32]);

/* SHA-256 of a buffer into out (32 bytes) */
void rvd_model_sha256(const void *data, size_t len, uint8_t out[32]);

#endif /* RVD_MODEL_H */
