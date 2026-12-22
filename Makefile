# PS5 Download Manager
#   make test   host tests (clang)
#   make        the PS5 payload (needs PS5_PAYLOAD_SDK)

BUILD := build/host
GEN := $(BUILD)/gen
CC_HOST := clang
HFLAGS := -std=c11 -Wall -Wextra -Werror -Wframe-larger-than=8192 -O1 -g -Isrc -I$(GEN) -D_DEFAULT_SOURCE

CORE := src/util.c src/log.c src/json.c src/ui_text.c src/http.c src/fs.c src/history.c src/exhistory.c src/settings.c src/resolve.c src/torbox.c src/dl.c

.PHONY: all ps5 test clean

all: ps5

DEPS_CC := $(CC_HOST)
DEPS_BUILD := $(BUILD)/deps
include tools/mk/deps.mk
DEPS_CXX := clang++
DEPS_AR := ar
OSSL_TARGET := linux-x86_64
include tools/mk/torrent.mk
ARC := src/arc.c src/arc_rar.c src/arc_7z.c src/arc_zip.c src/extract.c
HDEPS := $(DEPS_INC) -DHAVE_CONFIG_H -D__LIBARCHIVE_BUILD

ps5:
ifndef PS5_PAYLOAD_SDK
	$(error PS5_PAYLOAD_SDK is undefined: export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk)
endif
	$(MAKE) -f tools/mk/ps5.mk

test: $(DEPS_O)
	@mkdir -p $(GEN)
	python3 tools/embed_web.py web/index.html $(GEN)/web_index.h HTML_INDEX
	python3 tools/embed_web.py web/start.html $(GEN)/web_start.h HTML_START
	for f in web/art/*; do n=$$(basename $$f); python3 tools/embed_web.py $$f $(GEN)/art_$${n%.*}_$${n##*.}.h ART_$${n%.*}; done
	$(CC_HOST) $(HFLAGS) src/json.c src/http.c src/log.c tests/test_parse.c -lpthread -o $(BUILD)/test_parse
	./$(BUILD)/test_parse
	$(CC_HOST) $(HFLAGS) src/http.c src/log.c src/resolve.c tests/test_resolve.c -lpthread -o $(BUILD)/test_resolve
	./$(BUILD)/test_resolve
	$(CC_HOST) $(HFLAGS) src/util.c src/log.c src/json.c src/fs.c tests/test_fs.c -lpthread -o $(BUILD)/test_fs
	./$(BUILD)/test_fs > $(BUILD)/test_fs.out || (cat $(BUILD)/test_fs.out; false)
	grep checks $(BUILD)/test_fs.out
	$(CC_HOST) $(HFLAGS) $(CORE) tests/test_dl_local.c -lpthread -o $(BUILD)/test_dl_local
	./$(BUILD)/test_dl_local > $(BUILD)/test_dl_local.out || (grep -E "FAIL|checks" $(BUILD)/test_dl_local.out; false)
	grep checks $(BUILD)/test_dl_local.out
	$(CC_HOST) $(HFLAGS) $(HDEPS) $(CORE) $(ARC) src/pkg.c src/catch.c src/saved.c src/update.c src/web.c src/launcher.c src/main.c $(DEPS_O) -lpthread -o $(BUILD)/ps5dm_host
	$(CC_HOST) $(HFLAGS) $(HDEPS) src/util.c src/log.c src/json.c src/ui_text.c src/fs.c src/exhistory.c $(ARC) tests/test_extract.c $(DEPS_O) -lpthread -o $(BUILD)/test_extract
	./$(BUILD)/test_extract tests/archives > $(BUILD)/test_extract.out || (grep -E "FAIL|checks" $(BUILD)/test_extract.out; false)
	grep checks $(BUILD)/test_extract.out
	$(CC_HOST) $(HFLAGS) src/util.c src/log.c src/json.c src/fs.c src/settings.c tests/test_settings.c -lpthread -o $(BUILD)/test_settings
	./$(BUILD)/test_settings
	$(CC_HOST) $(HFLAGS) $(CORE) src/pkg.c tests/test_pkg.c -lpthread -o $(BUILD)/test_pkg
	./$(BUILD)/test_pkg
	$(CC_HOST) $(HFLAGS) $(CORE) src/catch.c src/saved.c tests/test_catch.c -lpthread -o $(BUILD)/test_catch
	./$(BUILD)/test_catch
	$(CC_HOST) $(HFLAGS) $(CORE) tests/test_torbox.c -lpthread -o $(BUILD)/test_torbox
	./$(BUILD)/test_torbox
	$(CC_HOST) $(HFLAGS) src/util.c src/log.c src/json.c src/http.c src/fs.c src/saved.c tests/test_saved.c -lpthread -o $(BUILD)/test_saved
	./$(BUILD)/test_saved
	$(CC_HOST) $(HFLAGS) $(HDEPS) src/util.c src/log.c src/json.c src/ui_text.c src/http.c src/fs.c src/update.c tests/test_update.c $(DEPS_O) -lpthread -o $(BUILD)/test_update
	./$(BUILD)/test_update
	@if command -v node > /dev/null; then node tests/test_curl.js; else echo 'test_curl: skipped, no node here'; fi
	python3 tools/check_i18n.py

clean:
	rm -rf build
