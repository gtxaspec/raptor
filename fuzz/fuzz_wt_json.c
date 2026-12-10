/*
 * Fuzz target for the WebTorrent tracker id reader (rwd_wt_proto.h):
 * wt_json_get_bin parses tracker messages, which arrive before any
 * authentication. Every id it decodes must re-encode and decode to the
 * same bytes.
 *
 * Build:  make -C fuzz
 * Run:    ./fuzz/fuzz_wt_json corpus/wt_json/
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rwd_wt_proto.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static const char *const keys[] = {"offer_id", "peer_id", "info_hash"};
	char *msg = malloc(size + 1);
	if (!msg)
		return 0;
	memcpy(msg, data, size);
	msg[size] = '\0';

	for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
		uint8_t id[64], back[64];
		int n = wt_json_get_bin(msg, keys[k], id, sizeof(id));
		if (n < 0)
			continue;
		char lit[sizeof(id) * 6 + 3];
		char wrap[sizeof(lit) + 32];
		if (!wt_bin_json_literal(id, (size_t)n, lit, sizeof(lit)))
			abort();
		snprintf(wrap, sizeof(wrap), "{\"%s\":%s}", keys[k], lit);
		if (wt_json_get_bin(wrap, keys[k], back, sizeof(back)) != n ||
		    memcmp(id, back, (size_t)n) != 0)
			abort();
	}
	free(msg);
	return 0;
}
