# The real end-to-end playback harness (tests/ampplay_host.c): the real guest
# daemon over qemu, the real Apple store, the player's own producer, decoder
# and streambridge. Needs a guest tree on this host ([applemusic]
# translate_root pointed at it) and credentials the daemon can sign in with.
# Local only -- this is a manual tool, not a CI gate.
#
#   make -f hostplay.mk hostplay
#   /tmp/opencode/amp_host_play

CC ?= cc
ROOT := ..
include Makefile
BUILD := .build/hostplay

.PHONY: hostplay
hostplay: $(BUILD)/amp_host_play

$(BUILD)/amp_host_play: ampplay_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
						$(ROOT)/src/system/decode/decode.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ ampplay_host.c support.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c

.PHONY: ampkeep_host
ampkeep_host: $(BUILD)/ampkeep_host

$(BUILD)/ampkeep_host: test_ampkeep_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
					   $(ROOT)/src/system/streaming/ampkeep.c $(ROOT)/src/system/streaming/ampkeep.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ test_ampkeep_host.c support.c \
		$(ROOT)/src/system/streaming/ampkeep.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c

KEEP_STUBS = -Dgui_notify_popup(...)=((void)0)

.PHONY: ampguest_fetch
ampguest_fetch: $(BUILD)/ampguest_fetch

# The guest-tree fetch over the real network, the real URL and sha256 gate:
# the device's own download path. See test_ampguest_fetch.c for the knobs.
$(BUILD)/ampguest_fetch: test_ampguest_fetch.c $(ROOT)/src/system/streaming/ampguest.c \
						 $(ROOT)/src/system/core/config.c $(ROOT)/src/system/core/sha256.c \
						 $(ROOT)/src/system/core/lang.c $(ROOT)/src/system/core/json.c \
						 $(ROOT)/src/system/core/utils.c $(ROOT)/src/system/image/tinfl.c \
						 $(ROOT)/src/system/net/http.c $(ROOT)/src/system/net/tls.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		-o $@ test_ampguest_fetch.c $(ROOT)/src/system/streaming/ampguest.c \
		$(ROOT)/src/system/core/config.c $(ROOT)/src/system/core/sha256.c \
		$(ROOT)/src/system/core/lang.c $(ROOT)/src/system/core/json.c \
		$(ROOT)/src/system/core/utils.c $(ROOT)/src/system/image/tinfl.c \
		$(ROOT)/src/system/net/http.c $(ROOT)/src/system/net/tls.c \
		$(LDFLAGS) -lssl -lcrypto $(LDLIBS)
