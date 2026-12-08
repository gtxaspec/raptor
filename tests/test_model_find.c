/*
 * test_model_find.c -- the model file rvd loads: the configured path, a file
 * name alone in the image's folder, a card only on opt-in, and the SHA-256
 * pin a card's model needs
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greatest.h"
#include "rss_common.h"
#include "../rvd/rvd_model.h"

#define SHA_CARD  "be97d165168e7da30e1b469f954fa78b40467347128822fd7f2b7431ac0ba891"
#define SHA_IMAGE "13397f974212c6104128d9e9cf9d5804cb02b9cadb156aabc1f2f6265f77b08b"
#define SHA_OTHER "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

static char root[64];
static char dir_img[128], pat_cards[128], log_path[128];
static char log_text[4096];

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (f) {
		fputs(text, f);
		fclose(f);
	}
}

/*
 * <root>/img (the image's folder): img.bin, both.bin
 * <root>/mnt/mmcblk0p1/models (a card): card.bin, both.bin, dir.bin/
 */
static void setup(void *arg)
{
	char p[256];

	(void)arg;
	snprintf(root, sizeof(root), "/tmp/rvd-model-XXXXXX");
	if (!mkdtemp(root))
		return;
	snprintf(dir_img, sizeof(dir_img), "%s/img", root);
	snprintf(pat_cards, sizeof(pat_cards), "%s/mnt/*/models", root);
	snprintf(log_path, sizeof(log_path), "%s/log", root);
	mkdir(dir_img, 0755);
	snprintf(p, sizeof(p), "%s/mnt", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/card.bin", root);
	write_file(p, "card model");
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/both.bin", root);
	write_file(p, "card model");
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/dir.bin", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/img/img.bin", root);
	write_file(p, "image model");
	snprintf(p, sizeof(p), "%s/img/both.bin", root);
	write_file(p, "image model");
}

static void teardown(void *arg)
{
	char cmd[128];

	(void)arg;
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	if (system(cmd) != 0)
		fprintf(stderr, "could not remove %s\n", root);
}

/* rvd_model_resolve() over the test folders, its log kept in log_text */
static int resolve(const char *model, rvd_model_search_t search, const char *sha, char *out,
		   size_t size)
{
	FILE *f;
	size_t n = 0;
	int ret;

	unlink(log_path);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_FILE, log_path);
	ret = rvd_model_resolve(model, search, sha, dir_img, pat_cards, out, size);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	f = fopen(log_path, "r");
	if (f) {
		n = fread(log_text, 1, sizeof(log_text) - 1, f);
		fclose(f);
	}
	log_text[n] = '\0';
	return ret;
}

static int count(const char *haystack, const char *needle)
{
	int n = 0;

	for (const char *p = strstr(haystack, needle); p; p = strstr(p + 1, needle))
		n++;
	return n;
}

static int sha_hex(const char *hex, const void *data, size_t len)
{
	uint8_t d[32];
	char got[65];

	rvd_model_sha256(data, len, d);
	for (int i = 0; i < 32; i++)
		snprintf(got + 2 * i, 3, "%02x", d[i]);
	return strcmp(hex, got);
}

/* FIPS 180-4 test vectors, and the padding's edges at 55, 63, 64 and 119 bytes */
TEST model_sha256_vectors(void)
{
	static char a[1000000];

	memset(a, 'a', sizeof(a));
	ASSERT_EQ(0, sha_hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "",
			     0));
	ASSERT_EQ(0, sha_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
			     "abc", 3));
	ASSERT_EQ(0, sha_hex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
			     "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56));
	ASSERT_EQ(0, sha_hex("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", a,
			     sizeof(a)));
	ASSERT_EQ(0, sha_hex("9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318", a,
			     55));
	ASSERT_EQ(0, sha_hex("7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34", a,
			     63));
	ASSERT_EQ(0, sha_hex("ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb", a,
			     64));
	ASSERT_EQ(0, sha_hex("31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb", a,
			     119));
	PASS();
}

/* a file longer than the read chunk hashes as its bytes do */
TEST model_sha256_file(void)
{
	char p[256];
	uint8_t d[32], want[32];
	char hex[65];
	size_t n = 200001;
	uint8_t *buf = malloc(n);
	FILE *f;

	ASSERT(buf != NULL);
	for (size_t i = 0; i < n; i++)
		buf[i] = (uint8_t)(i % 251);
	snprintf(p, sizeof(p), "%s/big.bin", root);
	f = fopen(p, "wb");
	ASSERT(f != NULL);
	ASSERT_EQ(n, fwrite(buf, 1, n, f));
	fclose(f);
	ASSERT_EQ(0, rvd_model_sha256_file(p, d));
	rvd_model_sha256(buf, n, want);
	free(buf);
	ASSERT_MEM_EQ(want, d, sizeof(d));
	for (int i = 0; i < 32; i++)
		snprintf(hex + 2 * i, 3, "%02x", d[i]);
	ASSERT_STR_EQ("be1df2e91a4a6124274d4d6ddbf01709451d4d2cc676e5968bcb40c9177fcd9a", hex);
	snprintf(p, sizeof(p), "%s/none.bin", root);
	ASSERT_EQ(-1, rvd_model_sha256_file(p, d));
	PASS();
}

TEST model_search_values(void)
{
	rvd_model_search_t s = RVD_MODEL_SEARCH_CARD_ANY;

	ASSERT_EQ(0, rvd_model_search_parse(NULL, &s));
	ASSERT_EQ(RVD_MODEL_SEARCH_IMAGE, s);
	ASSERT_EQ(0, rvd_model_search_parse("card", &s));
	ASSERT_EQ(RVD_MODEL_SEARCH_CARD, s);
	ASSERT_EQ(0, rvd_model_search_parse("", &s));
	ASSERT_EQ(RVD_MODEL_SEARCH_IMAGE, s);
	ASSERT_EQ(0, rvd_model_search_parse("card-any", &s));
	ASSERT_EQ(RVD_MODEL_SEARCH_CARD_ANY, s);
	ASSERT_EQ(0, rvd_model_search_parse("image", &s));
	ASSERT_EQ(RVD_MODEL_SEARCH_IMAGE, s);
	ASSERT_EQ(-1, rvd_model_search_parse("Card", &s));
	ASSERT_EQ(-1, rvd_model_search_parse("yes", &s));
	PASS();
}

TEST model_path_as_it_is(void)
{
	char want[256], out[256];

	snprintf(want, sizeof(want), "%s/img/both.bin", root);
	ASSERT_EQ(0, resolve(want, RVD_MODEL_SEARCH_IMAGE, NULL, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	/* a path the config names on a card is the config's choice: no search, no pin needed */
	snprintf(want, sizeof(want), "%s/mnt/mmcblk0p1/models/card.bin", root);
	ASSERT_EQ(0, resolve(want, RVD_MODEL_SEARCH_IMAGE, "", out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	PASS();
}

/* a file name alone is the image's */
TEST model_name_alone_is_the_image(void)
{
	char want[256], out[256];

	snprintf(want, sizeof(want), "%s/img/img.bin", root);
	ASSERT_EQ(0, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, NULL, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	PASS();
}

/* by default a card is never searched: not for a name alone, not for a missing
 * path, not even when model_sha256 names the card's file */
TEST model_default_never_searches_a_card(void)
{
	char out[256] = "";

	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_IMAGE, NULL, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "searched only with [rai] model_search = card"));
	ASSERT_EQ(0, count(log_text, "mmcblk0p1"));
	ASSERT_EQ(-1, resolve("/usr/share/models/card.bin", RVD_MODEL_SEARCH_IMAGE, NULL, out,
			      sizeof(out)));
	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_IMAGE, SHA_CARD, out, sizeof(out)));
	ASSERT_EQ(0, count(log_text, "mmcblk0p1"));
	ASSERT_STR_EQ("", out);
	PASS();
}

/* model_search = card: a card's model with the matching SHA-256 loads */
TEST model_card_with_its_hash(void)
{
	char want[256], out[256];

	snprintf(want, sizeof(want), "%s/mnt/mmcblk0p1/models/card.bin", root);
	ASSERT_EQ(0, resolve("card.bin", RVD_MODEL_SEARCH_CARD, SHA_CARD, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	ASSERT_EQ(1, count(log_text, "found on a card (SHA-256 checked)"));
	/* the default path's model, missing from the image, found on a card; hex in capitals */
	ASSERT_EQ(0, resolve("/usr/share/models/card.bin", RVD_MODEL_SEARCH_CARD,
			     "BE97D165168E7DA30E1B469F954FA78B40467347128822FD7F2B7431AC0BA891",
			     out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	/* a card that came up under another device name */
	ASSERT_EQ(0, resolve("/mnt/mmcblk1p1/models/card.bin", RVD_MODEL_SEARCH_CARD, SHA_CARD, out,
			     sizeof(out)));
	ASSERT_STR_EQ(want, out);
	PASS();
}

/* model_search = card without model_sha256: a card's model is refused */
TEST model_card_without_a_hash_refused(void)
{
	char out[256] = "";

	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_CARD, NULL, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "loads only with [motion] model_sha256"));
	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_CARD, "", out, sizeof(out)));
	ASSERT_STR_EQ("", out);
	PASS();
}

/* a SHA-256 that does not match is refused: on a card, under card-any, in the image */
TEST model_hash_mismatch_refused(void)
{
	char out[256] = "";

	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_CARD, SHA_OTHER, out, sizeof(out)));
	ASSERT_EQ(1,
		  count(log_text, "has SHA-256 " SHA_CARD ", not [motion] model_sha256: refused"));
	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_CARD, SHA_IMAGE, out, sizeof(out)));
	ASSERT_EQ(-1, resolve("card.bin", RVD_MODEL_SEARCH_CARD_ANY, SHA_OTHER, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "refused"));
	ASSERT_EQ(-1, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, SHA_CARD, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "refused"));
	ASSERT_STR_EQ("", out);
	/* and the image's model with its own SHA-256 loads */
	ASSERT_EQ(0, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, SHA_IMAGE, out, sizeof(out)));
	PASS();
}

/* model_search = card-any: a card's model loads unchecked, with a warning every load */
TEST model_card_any_warns(void)
{
	char want[256], out[256];

	snprintf(want, sizeof(want), "%s/mnt/mmcblk0p1/models/card.bin", root);
	for (int i = 0; i < 2; i++) {
		ASSERT_EQ(0,
			  resolve("card.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
		ASSERT_STR_EQ(want, out);
		ASSERT_EQ(1, count(log_text, "[WARN "));
		ASSERT_EQ(1, count(log_text,
				   "loads unchecked from a card ([rai] model_search = card-any)"));
	}
	/* no warning when it does not come from a card */
	ASSERT_EQ(0, resolve("img.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	ASSERT_EQ(0, count(log_text, "[WARN "));
	PASS();
}

/* with a pin, a copy of the name that does not match gives way to one that does:
 * the image's first, then a card's, when a card is allowed */
TEST model_pin_picks_the_matching_copy(void)
{
	char want[256], out[256] = "";

	snprintf(want, sizeof(want), "%s/mnt/mmcblk0p1/models/both.bin", root);
	ASSERT_EQ(0, resolve("both.bin", RVD_MODEL_SEARCH_CARD, SHA_CARD, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	ASSERT_EQ(1, count(log_text, "has SHA-256 " SHA_IMAGE));
	snprintf(want, sizeof(want), "%s/img/both.bin", root);
	ASSERT_EQ(0, resolve("both.bin", RVD_MODEL_SEARCH_CARD, SHA_IMAGE, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	ASSERT_EQ(0, count(log_text, "[WARN "));
	/* no card allowed: the image's copy is refused and no card is read */
	out[0] = '\0';
	ASSERT_EQ(-1, resolve("both.bin", RVD_MODEL_SEARCH_IMAGE, SHA_CARD, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "no copy matches [motion] model_sha256"));
	ASSERT_EQ(0, count(log_text, "mmcblk0p1"));
	ASSERT_STR_EQ("", out);
	PASS();
}

/* a card's file is taken only as a regular file itself: not through a symlink,
 * not a FIFO, not over the size cap (a sparse file here) */
TEST model_card_regular_files_only(void)
{
	char p[256], t[256], out[256] = "";
	FILE *f;

	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/link.bin", root);
	snprintf(t, sizeof(t), "%s/img/img.bin", root);
	ASSERT_EQ(0, symlink(t, p));
	ASSERT_EQ(-1, resolve("link.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	ASSERT_EQ(-1, resolve("link.bin", RVD_MODEL_SEARCH_CARD, SHA_IMAGE, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "nor a file of its name in"));
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/fifo.bin", root);
	ASSERT_EQ(0, mkfifo(p, 0644));
	ASSERT_EQ(-1, resolve("fifo.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/big.bin", root);
	f = fopen(p, "w");
	ASSERT(f != NULL);
	ASSERT_EQ(0, ftruncate(fileno(f), RVD_MODEL_MAX_BYTES + 1));
	fclose(f);
	ASSERT_EQ(-1, resolve("big.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	ASSERT_STR_EQ("", out);
	/* a configured path over the cap loads as configured, but is not hashed */
	ASSERT_EQ(0, resolve(p, RVD_MODEL_SEARCH_IMAGE, NULL, out, sizeof(out)));
	ASSERT_EQ(-1, resolve(p, RVD_MODEL_SEARCH_IMAGE, SHA_CARD, out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "is over 64 MiB: refused"));
	/* nor is a FIFO the config names opened to be hashed */
	snprintf(p, sizeof(p), "%s/mnt/mmcblk0p1/models/fifo.bin", root);
	ASSERT_EQ(-1, resolve(p, RVD_MODEL_SEARCH_IMAGE, SHA_CARD, out, sizeof(out)));
	PASS();
}

/* with a card allowed, the image's model still comes first */
TEST model_image_before_card(void)
{
	char want[256], out[256];

	snprintf(want, sizeof(want), "%s/img/both.bin", root);
	ASSERT_EQ(0, resolve("both.bin", RVD_MODEL_SEARCH_CARD, NULL, out, sizeof(out)));
	ASSERT_STR_EQ(want, out);
	ASSERT_EQ(0, count(log_text, "[WARN "));
	PASS();
}

TEST model_not_found(void)
{
	char out[256] = "";

	ASSERT_EQ(-1, resolve("/usr/share/models/gone.bin", RVD_MODEL_SEARCH_CARD, SHA_CARD, out,
			      sizeof(out)));
	ASSERT_EQ(1, count(log_text, "nor a file of its name in"));
	ASSERT_EQ(-1, resolve("", RVD_MODEL_SEARCH_CARD, NULL, out, sizeof(out)));
	ASSERT_EQ(-1, resolve("/usr/share/models/", RVD_MODEL_SEARCH_CARD, NULL, out, sizeof(out)));
	/* a folder of the model's name is not a model */
	ASSERT_EQ(-1, resolve("dir.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	ASSERT_STR_EQ("", out);
	PASS();
}

/* a name with glob characters matches nothing but itself */
TEST model_no_wildcards(void)
{
	char out[256];

	ASSERT_EQ(-1, resolve("*.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	ASSERT_EQ(-1, resolve("/x/c?rd.bin", RVD_MODEL_SEARCH_CARD_ANY, NULL, out, sizeof(out)));
	PASS();
}

/* a model_sha256 that is not 64 hex digits loads nothing */
TEST model_bad_hash_value(void)
{
	char out[256];

	ASSERT_EQ(-1, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, "abc", out, sizeof(out)));
	ASSERT_EQ(1, count(log_text, "not 64 hex digits"));
	ASSERT_EQ(-1, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE,
			      "g3397f974212c6104128d9e9cf9d5804cb02b9cadb156aabc1f2f6265f77b08b",
			      out, sizeof(out)));
	ASSERT_EQ(-1, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, SHA_IMAGE "0", out, sizeof(out)));
	PASS();
}

/* a path longer than the HAL's model_path is refused, not cut short */
TEST model_too_long(void)
{
	char out[8];

	ASSERT_EQ(-1, resolve("img.bin", RVD_MODEL_SEARCH_IMAGE, NULL, out, sizeof(out)));
	PASS();
}

SUITE(model_find_suite)
{
	RUN_TEST(model_sha256_vectors);
	RUN_TEST(model_search_values);
	SET_SETUP(setup, NULL);
	SET_TEARDOWN(teardown, NULL);
	RUN_TEST(model_sha256_file);
	RUN_TEST(model_path_as_it_is);
	RUN_TEST(model_name_alone_is_the_image);
	RUN_TEST(model_default_never_searches_a_card);
	RUN_TEST(model_card_with_its_hash);
	RUN_TEST(model_card_without_a_hash_refused);
	RUN_TEST(model_hash_mismatch_refused);
	RUN_TEST(model_card_any_warns);
	RUN_TEST(model_pin_picks_the_matching_copy);
	RUN_TEST(model_card_regular_files_only);
	RUN_TEST(model_image_before_card);
	RUN_TEST(model_not_found);
	RUN_TEST(model_no_wildcards);
	RUN_TEST(model_bad_hash_value);
	RUN_TEST(model_too_long);
	SET_SETUP(NULL, NULL);
	SET_TEARDOWN(NULL, NULL);
}
