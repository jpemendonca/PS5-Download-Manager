# The torrent probe. From the repo root, for the PC and for the PS5:
#   make -f tools/torrent_probe/probe.mk host
#   make -f tools/torrent_probe/probe.mk ps5
P := tools/torrent_probe/probe.cpp
C := src/log.c src/util.c
WRAP := -Wl,--wrap=pthread_create -Wl,--gc-sections
ifeq ($(MAKECMDGOALS),ps5)
include tools/mk/ps5.mk
ps5: $(TORRENT_A) $(GEN)/certs_pem.h
	@mkdir -p $(BUILD)/probe dist
	for f in $(C); do $(CC) -std=c11 -O2 -Wall -Wextra -Isrc -c -o $(BUILD)/probe/$$(basename $$f .c).o $$f || exit 1; done
	$(CXX) $(LDFLAGS) $(WRAP) -O2 -Wall -Wextra $(TORRENT_CXX) -Isrc -I$(GEN) -o dist/PS5DM-torrent-probe.elf $(P) $(BUILD)/probe/*.o \
	    -Wl,--start-group $(TORRENT_A) -Wl,--end-group
else
include Makefile
host: $(TORRENT_A)
	@mkdir -p $(BUILD)/probe $(GEN)
	python3 tools/embed_web.py assets/certs/mozilla-roots.pem $(GEN)/certs_pem.h CERTS_PEM
	for f in $(C); do $(CC_HOST) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE -Isrc -c -o $(BUILD)/probe/$$(basename $$f .c).o $$f || exit 1; done
	$(DEPS_CXX) $(WRAP) -O2 -g -Wall -Wextra $(TORRENT_CXX) -Isrc -I$(GEN) -o $(BUILD)/probe/probe $(P) $(BUILD)/probe/*.o \
	    -Wl,--start-group $(TORRENT_A) -Wl,--end-group -lpthread -ldl
endif
.PHONY: host ps5
