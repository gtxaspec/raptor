CC ?= gcc

# Sanitizer selection — `address` (default) or `thread`. ASAN and TSAN
# are mutually exclusive; CI runs both in separate jobs.
# Sanitizer and language flags shared with build-asan.sh: 24 of the
# sources below are also compiled there, and while the two disagreed
# these tests ran without UBSan over code the daemons ran with it.
include ../sanitizer-flags.mk

SAN ?= address
ifeq ($(SAN),thread)
SAN_FLAGS = $(RAPTOR_SAN_THREAD)
else
SAN_FLAGS = $(RAPTOR_SAN_ADDRESS)
endif

CFLAGS = -Wall -Wextra -std=$(RAPTOR_STD) -D_GNU_SOURCE -g $(SAN_FLAGS) $(RAPTOR_SAN_EXTRA) \
         -I../rmr -I../rcd -I../rtd -I../ric -I../rwd -I../rsp -I../rvd -I../../raptor-hal/include \
         -I../../raptor-common/include -I../../raptor-common/third_party/monocypher \
         -I../../raptor-ipc/include -I.
LDFLAGS = $(SAN_FLAGS) -lpthread -lrt -lm -Wl,--wrap=fdatasync,--wrap=fsync,--wrap=pwritev,--wrap=fdopen,--wrap=time,--wrap=write

TEST_SRCS = main.c test_catalog.c test_event.c test_reindex.c test_rtp_info.c test_rsd_net.c test_rsd_conn.c test_rsd_tls_io.c test_rsd_slots.c test_wt_proto.c test_ric_json.c test_nal.c test_prebuf.c test_mux.c test_codec.c test_sdp.c test_ring.c test_rsp.c \
            test_ctrl.c test_sign.c test_storage.c test_timelapse.c test_sendq.c test_idr_recovery.c test_rwd_sendq.c test_rwd_pacer.c test_rwd_rtcp.c test_rad_clock.c test_media_clock.c test_resync.c test_vui.c \
            test_backchannel.c test_config.c test_rhd_slots.c test_gps.c test_rtd_sim.c test_io.c test_ethcam.c test_streams.c \
            test_ring_size.c ../rvd/rvd_ring_size.c \
            test_frame_result.c ../rvd/rvd_frame_result.c \
            test_ivs_poll.c test_ivs_rate.c test_image.c \
            test_rai.c ../rai/rai_state.c \
            test_ivs_raw.c ../rvd/rvd_ivs_raw.c \
            test_osd_pos.c ../rvd/rvd_osd_pos.c \
            test_osd_pool.c ../rvd/rvd_osd_pool.c \
            test_rmd_event.c test_rmd_detect.c test_rmd_track.c test_rmd_tracker.c
LIB_SRCS = ../rmr/rmr_catalog.c ../rmr/rmr_event.c ../rmr/rmr_probe.c ../rmr/rmr_reindex.c ../../raptor-common/src/rss_sei.c ../ric/ric_json.c ../rmd/rmd_track.c ../rmd/rmd_event.c ../rmd/rmd_detect.c ../rmd/rmd_tracker.c ../rmd/rmd_ptz.c ../rsd/rsd_sendq.c ../rsd/rsd_backchannel.c ../rwd/rwd_sendq.c ../rwd/rwd_pacer.c ../rad/rad_clock.c ../rad/rad_resync.c ../rmr/rmr_nal.c ../rmr/rmr_prebuf.c ../rmr/rmr_mux.c ../rmr/rmr_gps.c ../rmr/rmr_io.c ../rcd/rcd_ethcam.c ../rcd/rcd_tsmap.c ../rtd/rtd_nmea.c ../rtd/rtd_sim.c ../rmr/rmr_sign.c ../rmr/rmr_timelapse.c ../../raptor-common/src/rss_media_clock.c ../../raptor-common/src/rss_vui.c ../../raptor-common/src/rss_sign.c ../../raptor-common/src/rss_jpeg.c ../../raptor-common/src/rss_aac.c ../rmr/rmr_storage.c ../rmr/rmr_streams.c \
           ../../raptor-common/src/rss_util.c ../../raptor-common/src/rss_log.c \
           ../../raptor-common/src/cJSON.c \
           ../../raptor-common/third_party/monocypher/monocypher.c \
           ../../raptor-common/third_party/monocypher/monocypher-ed25519.c
CTRL_SRCS = ../rvd/rvd_ctrl.c mock_hal.c \
            ../../raptor-common/src/rss_config.c ../../raptor-common/src/rss_ctrl_cmds.c \
            ../../raptor-common/src/rss_ctrl_client.c
IPC_SRCS = ../../raptor-ipc/src/rss_ring.c ../../raptor-ipc/src/rss_ctrl.c \
           ../../raptor-ipc/src/rss_osd_shm.c ../../raptor-ipc/src/rss_ipc_log.c

# rwd_sdp.c includes rwd.h which pulls in compy+mbedTLS — compile it with
# a minimal shim header instead (only needs rwd_sdp_offer_t + rss_strlcpy).
SDP_SRC = sdp_parse.c
$(SDP_SRC): ../rwd/rwd_sdp.c
	sed '/^int rwd_sdp_generate_answer/,$$d' $< > $@

# Headers too. The suite compiles every source in one command, so there are no
# object files to carry -MMD dependencies -- which means a header change leaves
# the binary silently stale, and a test asserting something about a header goes
# on asserting the old value.
TEST_HDRS = $(wildcard *.h ../*/*.h ../../raptor-hal/include/*.h \
                       ../../raptor-common/include/*.h ../../raptor-ipc/include/*.h)

tests: $(TEST_SRCS) $(LIB_SRCS) $(CTRL_SRCS) $(IPC_SRCS) $(SDP_SRC) $(TEST_HDRS)
	$(CC) $(CFLAGS) -DRWD_H -include ../fuzz/fuzz_rwd_shim.h \
		-o $@ $(TEST_SRCS) $(LIB_SRCS) $(CTRL_SRCS) $(IPC_SRCS) $(SDP_SRC) $(LDFLAGS)

test_slow_rtsp: test_slow_rtsp.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

test: tests
	./tests

clean:
	rm -f tests test_slow_rtsp sdp_parse.c

.PHONY: test clean
