CC     := clang
# compy's cmake deps (interface99, slice99, etc.) live in build/_deps/
COMPY_DEPS := $(wildcard ../../compy/build/_deps/*-src) \
              $(wildcard ../../compy/build/_deps/*-src/include)
CFLAGS := -g -fsanitize=fuzzer,address -I../rwd -I../../raptor-common/include \
          -I../../raptor-ipc/include -I../../compy/include \
          $(addprefix -I,$(COMPY_DEPS)) -I.
LDFLAGS := -fsanitize=fuzzer,address -lm

# raptor-common sources needed by SDP/auth harnesses
COMMON_SRCS := ../../raptor-common/src/rss_util.c \
               ../../raptor-common/src/rss_log.c \
               ../../raptor-common/src/rss_http.c \
               ../../raptor-common/src/cJSON.c

TARGETS := fuzz_sdp fuzz_stun fuzz_http_auth fuzz_wt_json fuzz_rcd_rtsp

all: $(TARGETS)

# SDP parser: extract parse function from rwd_sdp.c, compile with shim.
# sed strips everything after rwd_sdp_generate_answer (the answer generator
# needs full rwd_client_t/rwd_server_t which we don't want to pull in).
fuzz_sdp: fuzz_sdp_parse.c $(COMMON_SRCS)
	sed '/^int rwd_sdp_generate_answer/,$$d' ../rwd/rwd_sdp.c > /tmp/fuzz_sdp_src.c
	$(CC) $(CFLAGS) -DRWD_H -include fuzz_rwd_shim.h -o $@ $< /tmp/fuzz_sdp_src.c $(COMMON_SRCS) $(LDFLAGS)

# STUN: compile rwd_ice.c against minimal shim (no compy/mbedTLS).
# rwd_ice references rwd_sockaddr_equal, which lives in rwd_main.c
# next to main() and the epoll loop. Extract just that function rather
# than copying it into the shim: a hand-copied declaration is what
# silently broke this harness once already.
fuzz_stun: fuzz_stun_parse.c ../rwd/rwd_ice.c $(COMMON_SRCS)
	{ echo '#include <sys/socket.h>'; echo '#include <netinet/in.h>'; \
	  echo '#include <string.h>'; echo '#include <stdbool.h>'; \
	  awk '/^bool rwd_sockaddr_equal/,/^}/' ../rwd/rwd_main.c; } > /tmp/fuzz_stun_helpers.c
	$(CC) $(CFLAGS) -DRWD_H -include fuzz_stun_shim.h -o $@ $^ \
		/tmp/fuzz_stun_helpers.c $(LDFLAGS)

# HTTP auth: needs raptor-common (base64, auth check)
fuzz_http_auth: fuzz_http_auth.c $(COMMON_SRCS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# WebTorrent tracker ids: header-only, untrusted tracker messages
fuzz_wt_json: fuzz_wt_json.c ../rwd/rwd_wt_proto.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# rcd's RTSP client: responses, SDP, SPS, the depacketizer, URLs (what a
# network camera sends); rcd_rtsp.c needs raptor-common's base64
fuzz_rcd_rtsp: fuzz_rcd_rtsp.c ../rcd/rcd_rtp.c ../rcd/rcd_rtsp.c $(COMMON_SRCS)
	$(CC) $(CFLAGS) -fsanitize=undefined -I../rcd -o $@ $^ $(LDFLAGS) -fsanitize=undefined

clean:
	rm -f $(TARGETS)

.PHONY: all clean
