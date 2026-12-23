SRCS := rmd_main.c rmd_actions.c rmd_event.c rmd_detect.c rmd_track.c rmd_tracker.c rmd_ptz.c
OBJS := $(SRCS:.c=.o)
BIN  := rmd

all: $(BIN)

$(BIN): $(OBJS)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $^ $(LIBS) $(LDFLAGS)

%.o: %.c
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(BIN)

-include $(OBJS:.o=.d)

.PHONY: all clean
