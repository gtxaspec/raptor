SRCS := rmr_main.c rmr_gps.c rmr_io.c rmr_mux.c rmr_nal.c rmr_prebuf.c rmr_sign.c rmr_storage.c rmr_streams.c rmr_timelapse.c \
        rmr_catalog.c rmr_event.c rmr_probe.c rmr_reindex.c
OBJS := $(SRCS:.c=.o)
BIN  := rmr

all: $(BIN)

$(BIN): $(OBJS)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $^ $(LIBS) -lm -lpthread $(LDFLAGS)

%.o: %.c
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(BIN)

-include $(OBJS:.o=.d)

.PHONY: all clean
