# SPDX-License-Identifier: MPL-2.0
# dreamdial-core: the portable C core of DreamPi (PPP + NAT + modem control).
# C99, no outside libraries. Hardening flags are on for every build.
#
#   make            build/libdpcore.a + build/liblwip.a
#   make test       unit tests (also run under AddressSanitizer + UBSan)
#   make fuzz       libFuzzer targets (clang)

CC      ?= cc
BUILD   := build
VMU_SRCS := src/services/vmu.c src/services/vmu_util.c src/services/vmu_format.c src/services/vmu_page.c src/services/vmu_app.c
SRCS    := src/net/hdlc.c src/net/nat.c src/platform/plat_posix.c src/app/log.c src/modem/modem.c src/modem/callsound.c src/net/link.c src/net/dcnet.c src/net/saturn.c src/app/daemon.c src/net/dnsq.c $(VMU_SRCS) src/util/json.c src/net/upnp.c src/net/shaper.c src/net/dcnat.c src/modem/sip.c src/modem/softcall.c src/app/softdaemon.c src/modem/apple.c src/app/advice.c src/util/logs.c
LIBS    := -lpthread -lm
OBJS    := $(SRCS:src/%.c=$(BUILD)/%.o)
# without the softmodem (tests that build the core from source and don't need SoftV90)
NOSV_SRCS := $(filter-out src/modem/softcall.c src/app/softdaemon.c src/modem/apple.c,$(SRCS))
HDRS    := $(wildcard src/*/*.h)

WARN    := -Wall -Wextra -Wshadow -Wformat=2 -Wvla -Wpointer-arith -Wstrict-prototypes \
           -Wmissing-prototypes -Wno-unused-parameter
HARDEN  := -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c99 $(WARN) $(HARDEN)
LDFLAGS += -pie -Wl,-z,relro,-z,now -Wl,-z,noexecstack

.DEFAULT_GOAL := all
SAN     := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all

# lwIP (BSD licence, third_party/lwip, patched: third_party/patches/lwip-dreamdial.patch)
LWIPDIR := third_party/lwip/src
include $(LWIPDIR)/Filelists.mk
LWIP_SRCS := $(COREFILES) $(CORE4FILES) $(PPPFILES)
LWIP_OBJS := $(LWIP_SRCS:third_party/lwip/src/%.c=$(BUILD)/lwip/%.o)
LWIP_INC  := -Iport -I$(LWIPDIR)/include
LWIP_CFLAGS := -std=c99 -O2 -g $(HARDEN) $(LWIP_INC) -Wall -Wno-address

$(BUILD)/lwip/%.o: third_party/lwip/src/%.c port/lwipopts.h port/dpc_hooks.h port/arch/cc.h
	@mkdir -p $(dir $@)
	$(CC) $(LWIP_CFLAGS) -c -o $@ $<

$(BUILD)/liblwip.a: $(LWIP_OBJS)
	rm -f $@
	ar rcs $@ $^

# mbedTLS 4.1 LTS (Apache-2.0, third_party/mbedtls, unmodified; our settings
# in port/mbedtls/) for the HTTPS client
include port/mbedtls/mbedtls.mk
MBEDTLS_OBJS := $(MBEDTLS_SRCS:third_party/mbedtls/%.c=$(BUILD)/mbedtls/%.o)

$(BUILD)/mbedtls/%.o: third_party/mbedtls/%.c $(MBEDTLS_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c -o $@ $<

$(BUILD)/mbedtls/dpc_entropy.o: port/mbedtls/dpc_entropy.c $(MBEDTLS_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c -o $@ $<

$(BUILD)/libmbedtls.a: $(MBEDTLS_OBJS) $(BUILD)/mbedtls/dpc_entropy.o
	rm -f $@
	ar rcs $@ $^

# the HTTPS client (needs mbedTLS; kept out of SRCS so the rest builds without it)
HTTPS_SRCS := src/net/http.c src/net/https.c src/services/dcnow.c
HTTPS_OBJS := $(HTTPS_SRCS:src/%.c=$(BUILD)/https/%.o)
HTTPS_LIBS := $(BUILD)/libdphttps.a $(BUILD)/libmbedtls.a

$(BUILD)/https/%.o: src/%.c $(HDRS) $(MBEDTLS_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(MBEDTLS_INC) -c -o $@ $<

$(BUILD)/libdphttps.a: $(HTTPS_OBJS)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_http: tests/test_http.c src/net/http.c src/net/http.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_http.c src/net/http.c

$(BUILD)/test_http_san: tests/test_http.c src/net/http.c src/net/http.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_http.c src/net/http.c

$(BUILD)/test_https: tests/test_https.c $(HTTPS_LIBS) $(BUILD)/libdpcore.a
	$(CC) $(CFLAGS) $(MBEDTLS_INC) $(LDFLAGS) -o $@ $< $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

# our code under ASan/UBSan, mbedTLS itself plain
$(BUILD)/test_https_san: tests/test_https.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(HDRS) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(MBEDTLS_INC) -o $@ tests/test_https.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_lwip_ppp: tests/test_lwip_ppp.c $(BUILD)/liblwip.a $(BUILD)/libdpcore.a $(HTTPS_LIBS)
	$(CC) $(CFLAGS) $(LWIP_INC) $(LDFLAGS) -o $@ $< $(BUILD)/liblwip.a $(BUILD)/libdpcore.a $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

$(BUILD)/test_lwip_ppp_san: tests/test_lwip_ppp.c $(LWIP_SRCS) $(NOSV_SRCS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) $(MBEDTLS_INC) -Wno-address -o $@ tests/test_lwip_ppp.c $(LWIP_SRCS) $(NOSV_SRCS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a $(LIBS)

all: $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(BUILD)/libsoftv90.a $(BUILD)/dreamdial-core $(BUILD)/dreamdial-gui

# SoftV90, the softmodem (../src: dsp, modem, api), plus our menus (src/modem/softv90.c).
# Its own warning set: api.c is the ctypes export list, so no prototypes there.
SV_SRCS := $(wildcard ../src/dsp/*.c ../src/modem/*.c) ../src/api/api.c
SV_OBJS := $(SV_SRCS:../src/%.c=$(BUILD)/sv/%.o) $(BUILD)/sv/softv90.o
SV_HDRS := $(wildcard ../src/*/*.h) src/modem/softv90.h
SV_CFLAGS := -std=c99 -O2 -g $(HARDEN) -I../src -Wall -Wextra -Wno-unused-parameter -Wno-missing-prototypes

$(BUILD)/sv/%.o: ../src/%.c $(SV_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(SV_CFLAGS) -c -o $@ $<

$(BUILD)/sv/softv90.o: src/modem/softv90.c src/modem/softv90.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/libsoftv90.a: $(SV_OBJS)
	rm -f $@
	ar rcs $@ $^

# the program: main + lwIP glue (real clock)
$(BUILD)/dreamdial-core: src/app/main.c src/net/glue.c $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(BUILD)/libsoftv90.a $(HTTPS_LIBS)
	$(CC) $(CFLAGS) $(LWIP_INC) $(MBEDTLS_INC) $(LDFLAGS) -o $@ src/app/main.c src/net/glue.c $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(BUILD)/libsoftv90.a $(APPLE_LIBS) $(LIBS)

$(BUILD)/%.o: src/%.c $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LWIP_INC) -c -o $@ $<

# The Apple USB Modem (src/modem/apple.c + src/modem/rtline.c, which has src/modem/applemodem.c inside) needs
# libusb-1.0. Found by pkg-config: built in; not found (or Windows): apple.c says so at run time.
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
USB_LIBS   := $(shell pkg-config --libs libusb-1.0 2>/dev/null)
ifneq ($(USB_LIBS),)
APPLE_OBJS := $(BUILD)/modem/rtline.o
APPLE_LIBS := $(USB_LIBS)
APPLE_TESTS := $(BUILD)/test_apple_usb $(BUILD)/test_apple_usb_san
$(BUILD)/test_apple_usb_san: USB_SAN := $(SAN)
$(APPLE_TESTS): tests/test_apple_usb.c src/modem/rtline.c src/modem/applemodem.c $(HDRS) $(BUILD)/libsoftv90.a
	$(CC) -O1 -g -std=c11 $(USB_SAN) $(USB_CFLAGS) -Wall -Wextra -Wno-unused-function -Wno-unused-variable \
	  -Wno-unused-parameter -o $@ $< $(BUILD)/libsoftv90.a $(USB_LIBS) $(LIBS)
$(BUILD)/modem/apple.o: src/modem/apple.c $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DDPC_APPLE -c -o $@ $<
# callsound.c: a Conexant modem's own sound; POSIX + libusb
$(BUILD)/modem/callsound.o: src/modem/callsound.c $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(USB_CFLAGS) -D_DEFAULT_SOURCE -DDPC_CALLSOUND -c -o $@ $<
# rtline.c / applemodem.c are C11 + GNU (pthreads, libusb), shared with src/hw/rtline.py's librtline.so
$(BUILD)/modem/rtline.o: src/modem/rtline.c src/modem/applemodem.c src/modem/apple_timing.h src/modem/softv90.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -std=c11 $(HARDEN) $(USB_CFLAGS) -Wall -Wextra -Wno-unused-function -Wno-unused-variable \
	  -Wno-unused-parameter -c -o $@ $<
endif

$(BUILD)/libdpcore.a: $(OBJS) $(APPLE_OBJS)
	rm -f $@
	ar rcs $@ $^

# dreamdial-gui: the app's backend (serves dreamdial/web/index.html, runs dreamdial-core)
FEEDS_SRCS := src/services/feeds.c src/services/feeds_util.c src/services/feeds_sites.c src/services/feeds_games.c src/services/feeds_events.c src/services/feeds_play.c src/services/feeds_news.c src/services/feeds_update.c
GUI_SRCS := src/util/json.c src/util/file.c src/util/logs.c src/modem/ata.c src/modem/ata_gs.c src/modem/ata_obi.c src/modem/ata_sipura.c src/modem/ata_guide.c $(FEEDS_SRCS) src/services/playlog.c src/services/dcnow_site.c src/util/md5.c src/gui/speaker.c src/gui/gui_ctl.c src/gui/gui_http.c src/gui/gui_main.c
GUI_INFO := $(shell git log -1 --format='%h %cd' --date=short 2>/dev/null)
GUI_DEFS := -DGUI_BUILD_INFO='"$(GUI_INFO)"'
# changes with the commit, so Settings > About never names an older one
$(BUILD)/gui_info: FORCE
	@mkdir -p $(BUILD)
	@echo '$(GUI_INFO)' | cmp -s - $@ || echo '$(GUI_INFO)' > $@
FORCE:

$(BUILD)/dreamdial-gui: $(BUILD)/gui_info $(GUI_SRCS) $(HDRS) $(HTTPS_LIBS) $(BUILD)/libdpcore.a
	$(CC) $(CFLAGS) $(MBEDTLS_INC) $(GUI_DEFS) $(LDFLAGS) -o $@ $(GUI_SRCS) $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

# runs the feed parsers for tests/feeds_crosscheck.py (checked against dreamdial_games.py)
$(BUILD)/feeds_tool: tests/feeds_tool.c $(FEEDS_SRCS) src/services/dcnow_site.c src/util/md5.c src/util/json.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libmbedtls.a $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(MBEDTLS_INC) -o $@ tests/feeds_tool.c $(FEEDS_SRCS) src/services/dcnow_site.c src/util/md5.c src/util/json.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/dreamdial-gui-san: $(GUI_SRCS) $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/modem/modem.c $(VMU_SRCS) src/platform/plat_posix.c $(HDRS) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(MBEDTLS_INC) -o $@ $(GUI_SRCS) $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/modem/modem.c $(VMU_SRCS) src/platform/plat_posix.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/fake_engine: tests/fake_engine.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/fake_engine.c

ATA_TEST_SRCS := src/modem/ata.c src/modem/ata_gs.c src/modem/ata_obi.c src/modem/ata_sipura.c src/modem/ata_guide.c src/util/file.c src/util/md5.c src/util/json.c src/net/http.c src/platform/plat_posix.c

$(BUILD)/test_ata: tests/test_ata.c $(ATA_TEST_SRCS) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_ata.c $(ATA_TEST_SRCS) $(LIBS)

$(BUILD)/test_ata_san: tests/test_ata.c $(ATA_TEST_SRCS) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_ata.c $(ATA_TEST_SRCS) $(LIBS)

$(BUILD)/test_json: tests/test_json.c src/util/json.c src/util/json.h src/util/buf.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_json.c src/util/json.c -lm

$(BUILD)/test_json_san: tests/test_json.c src/util/json.c src/util/json.h src/util/buf.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_json.c src/util/json.c -lm

$(BUILD)/test_nat: tests/test_nat.c $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(HTTPS_LIBS)
	$(CC) $(CFLAGS) $(LWIP_INC) $(LDFLAGS) -o $@ $< $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

$(BUILD)/test_nat_san: tests/test_nat.c $(LWIP_SRCS) $(NOSV_SRCS) $(HDRS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) $(MBEDTLS_INC) -Wno-address -o $@ tests/test_nat.c $(LWIP_SRCS) $(NOSV_SRCS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_daemon: tests/test_daemon.c src/net/glue.c $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(HTTPS_LIBS)
	$(CC) $(CFLAGS) $(LWIP_INC) $(LDFLAGS) -o $@ tests/test_daemon.c src/net/glue.c $(BUILD)/libdpcore.a $(BUILD)/liblwip.a $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

$(BUILD)/test_daemon_san: tests/test_daemon.c src/net/glue.c $(LWIP_SRCS) $(NOSV_SRCS) $(HDRS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) $(MBEDTLS_INC) -Wno-address -o $@ tests/test_daemon.c src/net/glue.c $(LWIP_SRCS) $(NOSV_SRCS) src/net/http.c src/net/https.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_vmu: tests/test_vmu.c $(BUILD)/libdpcore.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/libdpcore.a $(LIBS)

$(BUILD)/test_vmu_san: tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_upnp: tests/test_upnp.c src/net/upnp.c src/platform/plat_posix.c src/net/upnp.h src/platform/plat.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_upnp.c src/net/upnp.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_upnp_san: tests/test_upnp.c src/net/upnp.c src/platform/plat_posix.c src/net/upnp.h src/platform/plat.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_upnp.c src/net/upnp.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_shaper: tests/test_shaper.c src/net/shaper.c src/net/shaper.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_shaper.c src/net/shaper.c

$(BUILD)/test_shaper_san: tests/test_shaper.c src/net/shaper.c src/net/shaper.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_shaper.c src/net/shaper.c

DCNET_TEST := tests/test_dcnet.c src/net/dcnet.c src/net/hdlc.c src/platform/plat_posix.c
$(BUILD)/test_dcnet: $(DCNET_TEST)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LWIP_INC) $(LDFLAGS) -o $@ $(DCNET_TEST) -lpthread

$(BUILD)/test_dcnet_san: $(DCNET_TEST)
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) -o $@ $(DCNET_TEST) -lpthread

$(BUILD)/test_callsound: tests/test_callsound.c src/modem/callsound.c
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -Wall -Wextra -o $@ tests/test_callsound.c src/modem/callsound.c -lm

SATURN_TEST := tests/test_saturn.c src/net/saturn.c src/net/http.c src/net/https.c src/net/dnsq.c src/util/json.c src/app/log.c src/platform/plat_posix.c
$(BUILD)/test_saturn: $(SATURN_TEST) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LWIP_INC) $(MBEDTLS_INC) $(LDFLAGS) -o $@ $(SATURN_TEST) $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_saturn_san: $(SATURN_TEST) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) $(MBEDTLS_INC) -o $@ $(SATURN_TEST) $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_dcnat: tests/test_dcnat.c src/net/dcnat.c src/net/dcnat.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LWIP_INC) $(LDFLAGS) -o $@ tests/test_dcnat.c src/net/dcnat.c

$(BUILD)/test_dcnat_san: tests/test_dcnat.c src/net/dcnat.c src/net/dcnat.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(LWIP_INC) -o $@ tests/test_dcnat.c src/net/dcnat.c

$(BUILD)/test_dcnow: tests/test_dcnow.c $(HTTPS_LIBS) $(BUILD)/libdpcore.a
	$(CC) $(CFLAGS) $(MBEDTLS_INC) $(LDFLAGS) -o $@ $< $(HTTPS_LIBS) $(BUILD)/libdpcore.a $(LIBS)

$(BUILD)/test_dcnow_san: tests/test_dcnow.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(HDRS) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) $(MBEDTLS_INC) -o $@ tests/test_dcnow.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libmbedtls.a $(LIBS)

$(BUILD)/test_ec: tests/test_ec.c ../src/modem/ec.c ../src/modem/ec.h
	$(CC) $(CFLAGS) -I../src $(LDFLAGS) -o $@ tests/test_ec.c ../src/modem/ec.c $(LIBS)

$(BUILD)/test_ec_san: tests/test_ec.c ../src/modem/ec.c ../src/modem/ec.h
	$(CC) -std=c99 -O1 -g $(SAN) -I../src -o $@ tests/test_ec.c ../src/modem/ec.c $(LIBS)

$(BUILD)/test_slip: tests/test_slip.c $(BUILD)/libsoftv90.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/libsoftv90.a $(LIBS)

$(BUILD)/test_softv90_loop: tests/test_softv90_loop.c $(BUILD)/libsoftv90.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/libsoftv90.a $(LIBS)

$(BUILD)/test_apple_wait_san: WAIT_SAN := $(SAN)
$(BUILD)/test_apple_wait $(BUILD)/test_apple_wait_san: tests/test_apple_wait.c src/modem/apple.c $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(WAIT_SAN) $(LDFLAGS) -o $@ $< -lm

$(BUILD)/test_apple: tests/test_apple.c src/modem/apple.c src/modem/apple.h src/modem/apple_timing.h src/modem/softcall.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_apple.c src/modem/apple.c -lm

$(BUILD)/test_apple_san: tests/test_apple.c src/modem/apple.c src/modem/apple.h src/modem/apple_timing.h src/modem/softcall.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_apple.c src/modem/apple.c -lm

$(BUILD)/test_softcall: tests/test_softcall.c src/modem/softcall.c src/modem/softcall.h src/modem/softv90.h src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_softcall.c src/modem/softcall.c src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a $(LIBS)

$(BUILD)/test_softcall_san: tests/test_softcall.c src/modem/softcall.c src/modem/softcall.h src/modem/softv90.h src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_softcall.c src/modem/softcall.c src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a $(LIBS)

# the DSP thread and its owner share queues and flags: ThreadSanitizer
$(BUILD)/test_softcall_tsan: tests/test_softcall.c src/modem/softcall.c src/modem/softcall.h src/modem/softv90.h src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a
	$(CC) -std=c99 -O1 -g -fsanitize=thread -o $@ tests/test_softcall.c src/modem/softcall.c src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libsoftv90.a $(LIBS)

$(BUILD)/test_sip: tests/test_sip.c src/modem/sip.c src/modem/sip.h src/app/log.c src/platform/plat_posix.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_sip.c src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_sip_san: tests/test_sip.c src/modem/sip.c src/modem/sip.h src/app/log.c src/platform/plat_posix.c
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_sip.c src/modem/sip.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_logs: tests/test_logs.c src/util/logs.c src/util/logs.h src/platform/plat_posix.c src/platform/plat.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DLOGS_MAX_REC_BYTES=3000 $(LDFLAGS) -o $@ tests/test_logs.c src/util/logs.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_logs_san: tests/test_logs.c src/util/logs.c src/util/logs.h src/platform/plat_posix.c src/platform/plat.h
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -DLOGS_MAX_REC_BYTES=3000 -o $@ tests/test_logs.c src/util/logs.c src/platform/plat_posix.c $(LIBS)

ADVICE_DEPS := tests/test_advice.c src/app/advice.c src/app/log.c src/platform/plat_posix.c
$(BUILD)/test_advice: $(ADVICE_DEPS) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_advice.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_advice_san: $(ADVICE_DEPS) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=c99 -O1 -g $(SAN) -o $@ tests/test_advice.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_modem: tests/test_modem.c src/modem/modem.c src/app/log.c src/platform/plat_posix.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_modem.c src/modem/modem.c src/app/log.c src/platform/plat_posix.c $(LIBS)

$(BUILD)/test_plat: tests/test_plat.c src/platform/plat_posix.c src/platform/plat.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_plat.c src/platform/plat_posix.c $(LIBS)

# Every test program rebuilds when any header changes (several rules above
# list only some headers, which let a stale test pass).
TEST_BINS := $(addprefix $(BUILD)/,test_advice test_advice_san test_logs test_logs_san test_lwip_ppp test_lwip_ppp_san test_nat test_nat_san \
      test_daemon test_daemon_san test_plat test_vmu test_vmu_san test_upnp test_upnp_san test_shaper test_shaper_san \
      test_http test_http_san test_https test_https_san test_dcnat test_dcnat_san test_dcnet test_dcnet_san test_saturn test_saturn_san test_callsound test_dcnow test_dcnow_san \
      test_softv90_loop test_sip test_sip_san test_softcall test_softcall_san test_softcall_tsan test_apple \
      test_apple_san test_json test_json_san fake_engine test_ata test_ata_san feeds_tool)
$(TEST_BINS): $(HDRS) $(SV_HDRS)

test: $(BUILD)/test_slip $(BUILD)/test_ec $(BUILD)/test_ec_san $(BUILD)/test_advice $(BUILD)/test_advice_san $(BUILD)/test_logs $(BUILD)/test_logs_san $(BUILD)/test_lwip_ppp $(BUILD)/test_lwip_ppp_san $(BUILD)/test_nat $(BUILD)/test_nat_san \
      $(BUILD)/test_daemon $(BUILD)/test_daemon_san $(BUILD)/test_plat $(BUILD)/test_modem $(BUILD)/dreamdial-core \
      $(BUILD)/test_vmu $(BUILD)/test_vmu_san $(BUILD)/test_upnp $(BUILD)/test_upnp_san \
      $(BUILD)/test_shaper $(BUILD)/test_shaper_san $(BUILD)/test_http $(BUILD)/test_http_san \
      $(BUILD)/test_https $(BUILD)/test_https_san $(BUILD)/test_dcnat $(BUILD)/test_dcnat_san $(BUILD)/test_dcnet $(BUILD)/test_dcnet_san \
      $(BUILD)/test_saturn $(BUILD)/test_saturn_san $(BUILD)/test_callsound \
      $(BUILD)/test_dcnow $(BUILD)/test_dcnow_san $(BUILD)/test_softv90_loop \
      $(BUILD)/test_sip $(BUILD)/test_sip_san $(BUILD)/test_softcall $(BUILD)/test_softcall_san $(BUILD)/test_softcall_tsan \
      $(BUILD)/test_apple $(BUILD)/test_apple_san $(BUILD)/test_apple_wait $(BUILD)/test_apple_wait_san $(APPLE_TESTS) \
      $(BUILD)/test_json $(BUILD)/test_json_san $(BUILD)/dreamdial-gui $(BUILD)/dreamdial-gui-san $(BUILD)/fake_engine \
      $(BUILD)/test_ata $(BUILD)/test_ata_san $(BUILD)/feeds_tool
	$(BUILD)/test_plat
	$(BUILD)/test_slip
	$(BUILD)/test_ec
	$(BUILD)/test_ec_san
	$(BUILD)/test_modem
	$(BUILD)/test_advice ../dreamdial/60-dreampi-modems.rules
	$(BUILD)/test_advice_san ../dreamdial/60-dreampi-modems.rules
	$(BUILD)/test_logs
	$(BUILD)/test_logs_san
	$(BUILD)/test_json
	$(BUILD)/test_json_san
	$(BUILD)/test_ata
	$(BUILD)/test_ata_san
	python3 -I tests/test_gui.py $(BUILD)/dreamdial-gui $(BUILD)/fake_engine
	python3 -I tests/test_gui.py $(BUILD)/dreamdial-gui-san $(BUILD)/fake_engine
	$(BUILD)/test_sip
	$(BUILD)/test_sip_san
	$(BUILD)/test_softv90_loop
	$(BUILD)/test_softcall
	$(BUILD)/test_softcall_san
	$(BUILD)/test_softcall_tsan
	$(BUILD)/test_apple
	$(BUILD)/test_apple_san
	$(BUILD)/test_apple_wait
	$(BUILD)/test_apple_wait_san
ifneq ($(APPLE_TESTS),)
	$(BUILD)/test_apple_usb
	$(BUILD)/test_apple_usb_san
endif
	$(BUILD)/test_dcnat
	$(BUILD)/test_dcnat_san
	$(BUILD)/test_dcnet
	$(BUILD)/test_dcnet_san
	$(BUILD)/test_saturn
	$(BUILD)/test_saturn_san
	$(BUILD)/test_callsound
	$(BUILD)/test_dcnow
	$(BUILD)/test_dcnow_san
	$(BUILD)/test_http
	$(BUILD)/test_http_san
	$(BUILD)/test_https
	$(BUILD)/test_https_san
	$(BUILD)/test_shaper
	$(BUILD)/test_shaper_san
	$(BUILD)/test_upnp
	$(BUILD)/test_upnp_san
	$(BUILD)/test_vmu
	$(BUILD)/test_vmu_san
	python3 -I tests/vmu_crosscheck.py $(BUILD)/test_vmu
	python3 -I tests/feeds_crosscheck.py $(BUILD)/feeds_tool $(BUILD)/feeds-live
	python3 -I tests/update_check.py $(BUILD)/feeds_tool
	$(BUILD)/test_daemon --external - -- $(BUILD)/dreamdial-core --gui --pap --no-fixes --no-dcnow --no-redirects --dial-tone uk --vmu-dir $(BUILD)/vmu-test/nested/vmu --log-file $(BUILD)/test-core.log --dns {dns} --device {dev}
	$(BUILD)/test_nat
	$(BUILD)/test_nat_san
	$(BUILD)/test_lwip_ppp
	$(BUILD)/test_lwip_ppp_san
	$(BUILD)/test_daemon
	$(BUILD)/test_daemon_san

FUZZCC ?= clang
# fuzz build: fake sockets (fuzz/plat_fake.c), never the real network
FUZZ_SRCS := src/net/hdlc.c src/net/nat.c fuzz/plat_fake.c
$(BUILD)/fuzz_lwip_ppp: fuzz/fuzz_lwip_ppp.c $(FUZZ_SRCS) $(HDRS) $(LWIP_SRCS) port/lwipopts.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -DLWIP_TESTMODE=1 $(LWIP_INC) -Wno-address -o $@ fuzz/fuzz_lwip_ppp.c $(FUZZ_SRCS) $(LWIP_SRCS)

$(BUILD)/fuzz_vmu: fuzz/fuzz_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c $(HDRS)
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c -lm

$(BUILD)/fuzz_vmu_import: fuzz/fuzz_vmu_import.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c $(HDRS)
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_vmu_import.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_posix.c -lm

$(BUILD)/fuzz_feeds: fuzz/fuzz_feeds.c $(FEEDS_SRCS) src/util/json.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(HDRS) $(BUILD)/libmbedtls.a
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined $(MBEDTLS_INC) -o $@ fuzz/fuzz_feeds.c $(FEEDS_SRCS) src/util/json.c $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_posix.c $(BUILD)/libmbedtls.a -lm -lpthread

$(BUILD)/fuzz_upnp: fuzz/fuzz_upnp.c src/net/upnp.c fuzz/plat_fake.c src/net/upnp.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_upnp.c src/net/upnp.c fuzz/plat_fake.c

$(BUILD)/fuzz_shaper: fuzz/fuzz_shaper.c src/net/shaper.c src/net/shaper.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_shaper.c src/net/shaper.c

$(BUILD)/fuzz_http: fuzz/fuzz_http.c src/net/http.c src/net/http.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_http.c src/net/http.c

$(BUILD)/fuzz_dcnat: fuzz/fuzz_dcnat.c src/net/dcnat.c src/net/dcnat.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined $(LWIP_INC) -o $@ fuzz/fuzz_dcnat.c src/net/dcnat.c

$(BUILD)/fuzz_ata: fuzz/fuzz_ata.c $(ATA_TEST_SRCS) $(HDRS)
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_ata.c $(ATA_TEST_SRCS) $(LIBS)

$(BUILD)/fuzz_json: fuzz/fuzz_json.c src/util/json.c src/util/json.h src/util/buf.h
	@mkdir -p $(BUILD)
	$(FUZZCC) -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined -o $@ fuzz/fuzz_json.c src/util/json.c -lm

fuzz: $(BUILD)/fuzz_json $(BUILD)/fuzz_ata $(BUILD)/fuzz_dcnat $(BUILD)/fuzz_lwip_ppp $(BUILD)/fuzz_vmu $(BUILD)/fuzz_vmu_import $(BUILD)/fuzz_feeds $(BUILD)/fuzz_upnp $(BUILD)/fuzz_shaper $(BUILD)/fuzz_http

# fuzz_vmu with a read-only save folder holding a few saves (uploads can't write)
FUZZ_SECS ?= 60
fuzz-vmu-run: $(BUILD)/fuzz_vmu
	mkdir -p $(BUILD)/fuzz-vmu $(BUILD)/fuzz-vmu-corpus
	chmod -R u+w $(BUILD)/fuzz-vmu
	mkdir -p $(BUILD)/fuzz-vmu/Main
	cp tests/vmu-saves/*.VM? $(BUILD)/fuzz-vmu/
	cp tests/vmu-saves/*.VM? $(BUILD)/fuzz-vmu/Main/
	printf '{"name": "Main", "colour": "blue", "size": 200}' > $(BUILD)/fuzz-vmu/Main/vmu.json
	chmod -R a-w $(BUILD)/fuzz-vmu
	$(BUILD)/fuzz_vmu -max_total_time=$(FUZZ_SECS) -max_len=8192 $(BUILD)/fuzz-vmu-corpus fuzz/vmu-seeds

# ---- Windows: MinGW-w64 cross build. Headers at the XP API level, so nothing
# newer than XP sneaks in; Windows 7+ is the first target.
WIN64CC ?= x86_64-w64-mingw32-gcc
WIN32CC ?= i686-w64-mingw32-gcc
WIN_SRCS := $(filter-out src/platform/plat_posix.c,$(SRCS)) src/platform/plat_win32.c src/app/main.c src/net/glue.c $(HTTPS_SRCS) $(SV_SRCS) src/modem/softv90.c
WIN_CFLAGS := -std=c99 -O2 -mcrtdll=msvcrt-os -fstack-protector-strong -D_FORTIFY_SOURCE=2 -D_WIN32_WINNT=0x0501 \
              -D__USE_MINGW_ANSI_STDIO=1 $(LWIP_INC) -I../src -Wall -Wno-address
# the softmodem's maths in SSE2 (Pentium 4 and up): 40 % less CPU than the old x87 way
WIN32_SSE := -msse2 -mfpmath=sse -mstackrealign
WIN_LDFLAGS := -static -mcrtdll=msvcrt-os -Wl,--dynamicbase,--nxcompat
WIN_LIBS := -lws2_32 -lsetupapi -liphlpapi -lrpcrt4 -lwinmm -ladvapi32 -lcrypt32 -lshell32 -lssp

build/win64/dreamdial-core.exe: $(WIN_SRCS) $(HDRS) $(SV_HDRS) $(LWIP_SRCS) port/lwipopts.h port/dpc_hooks.h port/arch/cc.h build/win64/libmbedtls.a build/win64/core_res.o
	@mkdir -p build/win64
	$(WIN64CC) $(WIN_CFLAGS) $(MBEDTLS_INC) $(WIN_LDFLAGS) -Wl,--high-entropy-va -o $@ $(WIN_SRCS) $(LWIP_SRCS) build/win64/core_res.o build/win64/libmbedtls.a $(WIN_LIBS)

build/win32/dreamdial-core.exe: $(WIN_SRCS) $(HDRS) $(SV_HDRS) $(LWIP_SRCS) port/lwipopts.h port/dpc_hooks.h port/arch/cc.h build/win32/libmbedtls.a build/win32/core_res.o
	@mkdir -p build/win32
	$(WIN32CC) $(WIN_CFLAGS) $(WIN32_SSE) $(MBEDTLS_INC) $(WIN_LDFLAGS) -Wl,--large-address-aware -o $@ $(WIN_SRCS) $(LWIP_SRCS) build/win32/core_res.o build/win32/libmbedtls.a $(WIN_LIBS)

WIN_GUI_SRCS := src/modem/modem.c $(GUI_SRCS) $(HTTPS_SRCS) src/net/dnsq.c src/app/log.c $(VMU_SRCS) src/platform/plat_win32.c

build/win64/fake_engine.exe: tests/fake_engine.c
	@mkdir -p build/win64
	$(WIN64CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/fake_engine.c

# only DreamDial.exe shows the icon in its folder, so it's easy to spot; the windows load theirs (win_icon.h)
build/win32/core_res.o: port/win/core.rc port/win/utf8.manifest
	@mkdir -p build/win32
	i686-w64-mingw32-windres -I port/win -o $@ port/win/core.rc
build/win32/app_res.o: port/win/app.rc port/win/dreamdial.ico port/win/utf8.manifest
	@mkdir -p build/win32
	i686-w64-mingw32-windres -I port/win -o $@ port/win/app.rc
build/win64/core_res.o: port/win/core.rc port/win/utf8.manifest
	@mkdir -p build/win64
	x86_64-w64-mingw32-windres -I port/win -o $@ port/win/core.rc
build/win64/app_res.o: port/win/app.rc port/win/dreamdial.ico port/win/utf8.manifest
	@mkdir -p build/win64
	x86_64-w64-mingw32-windres -I port/win -o $@ port/win/app.rc

# the window on Windows: a native frame holding the bundled browser (XP and up)
build/win32/window_res.o: port/win/window.rc port/win/dreamdial.ico port/win/utf8.manifest
	@mkdir -p build/win32
	i686-w64-mingw32-windres -I port/win -o $@ port/win/window.rc
build/win64/window_res.o: port/win/window.rc port/win/dreamdial.ico port/win/utf8.manifest
	@mkdir -p build/win64
	x86_64-w64-mingw32-windres -I port/win -o $@ port/win/window.rc
build/win32/dreamdial-window.exe: src/gui/win_window.c src/gui/win_icon.h build/win32/window_res.o
	$(WIN32CC) -std=c99 -O2 -Wall -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -mwindows -static -o $@ src/gui/win_window.c build/win32/window_res.o
build/win64/dreamdial-window.exe: src/gui/win_window.c src/gui/win_icon.h build/win64/window_res.o
	$(WIN64CC) -std=c99 -O2 -Wall -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -mwindows -static -o $@ src/gui/win_window.c build/win64/window_res.o

# the window on Windows 10 and 11: Microsoft's WebView2
WEBVIEW_FLAGS := -std=c99 -O2 -Wall -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -mwindows -static -isystem third_party/webview2
build/win32/dreamdial-webview.exe: src/gui/win_webview.c src/gui/win_icon.h build/win32/window_res.o third_party/webview2/WebView2.h
	$(WIN32CC) $(WEBVIEW_FLAGS) -o $@ src/gui/win_webview.c build/win32/window_res.o -lole32 -lshell32 -luuid
	cp third_party/webview2/x86/WebView2Loader.dll build/win32/
build/win64/dreamdial-webview.exe: src/gui/win_webview.c src/gui/win_icon.h build/win64/window_res.o third_party/webview2/WebView2.h
	$(WIN64CC) $(WEBVIEW_FLAGS) -o $@ src/gui/win_webview.c build/win64/window_res.o -lole32 -lshell32 -luuid
	cp third_party/webview2/x64/WebView2Loader.dll build/win64/

build/win32/fake_engine.exe: tests/fake_engine.c
	@mkdir -p build/win32
	$(WIN32CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/fake_engine.c

build/win64/dreamdial-gui.exe: $(WIN_GUI_SRCS) $(HDRS) build/win64/app_res.o build/win64/libmbedtls.a $(BUILD)/gui_info
	@mkdir -p build/win64
	$(WIN64CC) $(WIN_CFLAGS) $(MBEDTLS_INC) $(GUI_DEFS) $(WIN_LDFLAGS) -Wl,--high-entropy-va -o $@ $(WIN_GUI_SRCS) build/win64/app_res.o build/win64/libmbedtls.a $(WIN_LIBS)

build/win32/dreamdial-gui.exe: $(WIN_GUI_SRCS) $(HDRS) build/win32/app_res.o build/win32/libmbedtls.a $(BUILD)/gui_info
	@mkdir -p build/win32
	$(WIN32CC) $(WIN_CFLAGS) $(MBEDTLS_INC) $(GUI_DEFS) $(WIN_LDFLAGS) -Wl,--large-address-aware -o $@ $(WIN_GUI_SRCS) build/win32/app_res.o build/win32/libmbedtls.a $(WIN_LIBS)

build/win64/test_plat.exe: tests/test_plat.c src/platform/plat_win32.c src/platform/plat.h
	@mkdir -p build/win64
	$(WIN64CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/test_plat.c src/platform/plat_win32.c $(WIN_LIBS)

build/win32/test_plat.exe: tests/test_plat.c src/platform/plat_win32.c src/platform/plat.h
	@mkdir -p build/win32
	$(WIN32CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/test_plat.c src/platform/plat_win32.c $(WIN_LIBS)

build/win64/test_vmu.exe: tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_win32.c $(HDRS)
	@mkdir -p build/win64
	$(WIN64CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_win32.c $(WIN_LIBS)

build/win32/test_vmu.exe: tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_win32.c $(HDRS)
	@mkdir -p build/win32
	$(WIN32CC) $(WIN_CFLAGS) $(WIN_LDFLAGS) -o $@ tests/test_vmu.c $(VMU_SRCS) src/util/json.c src/app/log.c src/platform/plat_win32.c $(WIN_LIBS)

# mbedTLS + the HTTPS client, per Windows target
define WIN_TLS
build/$(1)/mbedtls/%.o: third_party/mbedtls/%.c $$(MBEDTLS_HDRS)
	@mkdir -p $$(dir $$@)
	$$($(2)) $$(filter-out -fPIE -D_FORTIFY_SOURCE=3,$$(MBEDTLS_CFLAGS)) -D_WIN32_WINNT=0x0501 -mcrtdll=msvcrt-os -c -o $$@ $$<

build/$(1)/mbedtls/dpc_entropy.o: port/mbedtls/dpc_entropy.c $$(MBEDTLS_HDRS)
	@mkdir -p $$(dir $$@)
	$$($(2)) $$(filter-out -fPIE -D_FORTIFY_SOURCE=3,$$(MBEDTLS_CFLAGS)) -D_WIN32_WINNT=0x0501 -mcrtdll=msvcrt-os -c -o $$@ $$<

build/$(1)/libmbedtls.a: $$(MBEDTLS_SRCS:third_party/mbedtls/%.c=build/$(1)/mbedtls/%.o) build/$(1)/mbedtls/dpc_entropy.o
	rm -f $$@
	ar rcs $$@ $$^

build/$(1)/test_https.exe: tests/test_https.c $$(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_win32.c $$(HDRS) build/$(1)/libmbedtls.a
	$$($(2)) $$(WIN_CFLAGS) $$(MBEDTLS_INC) $$(WIN_LDFLAGS) -o $$@ tests/test_https.c $$(HTTPS_SRCS) src/net/dnsq.c src/app/log.c src/platform/plat_win32.c build/$(1)/libmbedtls.a $$(WIN_LIBS)
endef
$(eval $(call WIN_TLS,win64,WIN64CC))
$(eval $(call WIN_TLS,win32,WIN32CC))

win: build/win64/dreamdial-gui.exe build/win32/dreamdial-gui.exe build/win64/fake_engine.exe build/win32/fake_engine.exe build/win64/test_https.exe build/win32/test_https.exe build/win64/dreamdial-core.exe build/win32/dreamdial-core.exe build/win64/test_plat.exe build/win32/test_plat.exe \
     build/win64/test_vmu.exe build/win32/test_vmu.exe build/win64/dreamdial-window.exe build/win32/dreamdial-window.exe \
     build/win64/dreamdial-webview.exe build/win32/dreamdial-webview.exe

# Windows checks under Wine, in a private prefix (build/wineprefix): the
# platform layer, then a whole fake call against each .exe on COM42 (a
# pseudo-terminal the test plays the modem and the Dreamcast on)
WINE_ENV := WINEPREFIX="$(CURDIR)/build/wineprefix" WINEDEBUG=-all
WINE_CALL = $(BUILD)/test_daemon --external "$(CURDIR)/build/wineprefix/dosdevices/com42" -- \
            wine $(1) --gui --pap --no-fixes --no-dcnow --no-redirects --dial-tone japan --log-file build/test-core-win.log --dns {dns} --device COM42

wintest: win $(BUILD)/test_daemon
	@test -d build/wineprefix || $(WINE_ENV) wineboot -i >/dev/null 2>&1
	@touch build/wineprefix/dreamdial-tests-only
	$(WINE_ENV) wine build/win64/test_plat.exe
	$(WINE_ENV) wine build/win32/test_plat.exe
	$(WINE_ENV) wine build/win64/test_vmu.exe
	$(WINE_ENV) wine build/win32/test_vmu.exe
	$(WINE_ENV) wine build/win64/test_https.exe
	$(WINE_ENV) wine build/win32/test_https.exe
	$(WINE_ENV) $(call WINE_CALL,build/win64/dreamdial-core.exe)
	$(WINE_ENV) $(call WINE_CALL,build/win32/dreamdial-core.exe)
	$(WINE_ENV) python3 -I tests/test_gui.py --wine build/win64/dreamdial-gui.exe build/win64/fake_engine.exe
	$(WINE_ENV) python3 -I tests/test_gui.py --wine build/win32/dreamdial-gui.exe build/win32/fake_engine.exe

clean:
	rm -rf $(BUILD)

.PHONY: FORCE all test fuzz fuzz-vmu-run clean win wintest
