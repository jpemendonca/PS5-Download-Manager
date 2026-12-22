# The torrent engine: OpenSSL and libtorrent as static libraries in TORRENT_A. Needs tools/get-deps.sh first.
# Set DEPS_CC, DEPS_CXX, DEPS_AR, DEPS_BUILD and OSSL_TARGET (and DEPS_FLAGS) before including it.

LT    := $(TP)/libtorrent-rasterbar-2.1.3
BOOST := $(TP)/boost-1.93.0
OSSL  := $(TP)/openssl-3.5.10

OSSL_B    := $(DEPS_BUILD)/openssl
OSSL_A    := $(OSSL_B)/libssl.a $(OSSL_B)/libcrypto.a
TORRENT_A := $(DEPS_BUILD)/libtorrent.a $(OSSL_A)

# libtorrent's own makefiles set these: the library and torrent.cpp must agree on every one of them.
# TORRENT_USE_LIBCRYPTO also keeps it off getrandom(), which the PS5 SDK does not have.
TORRENT_DEFS := -DTORRENT_ABI_VERSION=100 -DTORRENT_USE_OPENSSL -DTORRENT_USE_LIBCRYPTO -DTORRENT_SSL_PEERS \
                -DOPENSSL_NO_SSL2 -DOPENSSL_NO_SSL3 -DOPENSSL_NO_TLS1 -DOPENSSL_NO_TLS1_1 -DOPENSSL_NO_DTLS1 \
                -DTORRENT_USE_RTC=0 -DTORRENT_USE_I2P=0 -DTORRENT_HAVE_MMAP=0 -DTORRENT_HAVE_MAP_VIEW_OF_FILE=0 \
                -DTORRENT_DISABLE_LOGGING -DTORRENT_DISABLE_MUTABLE_TORRENTS -DTORRENT_DISABLE_STREAMING \
                -DTORRENT_DISABLE_SHARE_MODE -DTORRENT_DISABLE_SUPERSEEDING -DTORRENT_DISABLE_PREDICTIVE_PIECES \
                -DBOOST_ASIO_NO_DEPRECATED -DBOOST_SYSTEM_USE_UTF8
# System headers, so that their warnings are not ours
TORRENT_INC  := -isystem $(LT)/include -isystem $(BOOST) -isystem $(OSSL_B)/include -isystem $(OSSL)/include
TORRENT_CXX  := -std=c++17 $(TORRENT_DEFS) $(TORRENT_INC)

# torrent.cpp gives libtorrent's threads a bigger stack
TORRENT_LD   := -Wl,--wrap=pthread_create -Wl,--gc-sections

LT_C := $(wildcard $(LT)/src/*.cpp $(LT)/src/kademlia/*.cpp $(LT)/src/ed25519/*.cpp) \
        $(LT)/deps/try_signal/try_signal.cpp $(LT)/deps/try_signal/signal_error_code.cpp
LT_O := $(patsubst $(LT)/%.cpp,$(DEPS_BUILD)/libtorrent/%.o,$(LT_C))

$(OSSL_B)/Makefile: tools/mk/torrent.mk
	@mkdir -p $(OSSL_B)
	cd $(OSSL_B) && CC="$(DEPS_CC)" AR="$(DEPS_AR)" RANLIB="$(DEPS_AR) s" perl $(abspath $(OSSL))/Configure $(OSSL_TARGET) \
	    no-shared no-tests no-apps no-docs no-module no-legacy no-engine no-dso no-async no-ssl3 no-dtls no-comp no-quic \
	    no-ui-console no-autoload-config no-srp no-psk no-cms no-ts no-cmp no-ocsp no-ct no-weak-ssl-ciphers no-idea \
	    no-seed no-camellia no-aria no-sm2 no-sm3 no-sm4 no-gost no-bf no-cast no-rc2 no-whirlpool no-ml-dsa no-slh-dsa \
	    no-secure-memory --prefix=/nonexistent --openssldir=/data/ps5dm/ssl -w > configure.log

$(OSSL_B)/libssl.a: $(OSSL_B)/Makefile
	$(MAKE) -C $(OSSL_B) build_generated > $(OSSL_B)/build.log
	$(MAKE) -C $(OSSL_B) libcrypto.a libssl.a >> $(OSSL_B)/build.log
$(OSSL_B)/libcrypto.a: $(OSSL_B)/libssl.a ;

# Third-party code: its warnings are not ours to fix
$(DEPS_BUILD)/libtorrent/%.o: $(LT)/%.cpp tools/mk/torrent.mk | $(OSSL_B)/libssl.a
	@mkdir -p $(dir $@)
	@$(DEPS_CXX) -O2 -w $(DEPS_FLAGS) $(TORRENT_CXX) -DTORRENT_BUILDING_LIBRARY -DBOOST_EXCEPTION_DISABLE \
	    -DBOOST_ASIO_HAS_STD_CHRONO -D_FILE_OFFSET_BITS=64 \
	    -ffunction-sections -fdata-sections -I$(LT)/deps/try_signal -c -o $@ $<

$(DEPS_BUILD)/libtorrent.a: $(LT_O)
	@rm -f $@
	@$(DEPS_AR) rcs $@ $(LT_O)
