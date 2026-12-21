# The libraries of the extractor, as object files in DEPS_O. Needs tools/get-deps.sh first.
# Set DEPS_CC, DEPS_BUILD (and DEPS_FLAGS) before including it.

TP   := third_party
LA   := $(TP)/libarchive-3.8.11/libarchive
XZ   := $(TP)/xz-5.8.4/src
Z    := $(TP)/zlib-1.3.2
ZSTD := $(TP)/zstd-1.5.7/lib
MBED := $(TP)/mbedtls-3.6.8

DEPS_INC := -Isrc/deps -I$(LA) -I$(XZ)/liblzma/api -I$(Z) -I$(ZSTD) -I$(MBED)/include \
            -DMBEDTLS_CONFIG_FILE='"psdm_mbedtls.h"'

LA_C := $(addprefix $(LA)/archive_, acl.c check_magic.c crc32.c cryptor.c random.c hmac.c entry.c entry_sparse.c \
        entry_stat.c entry_strmode.c entry_xattr.c options.c ppmd7.c ppmd8.c rb.c read.c read_add_passphrase.c \
        read_open_memory.c read_set_options.c read_support_filter_none.c read_support_format_7zip.c \
        read_support_format_rar.c read_support_format_rar5.c read_support_format_tar.c read_support_format_zip.c string.c string_sprintf.c time.c \
        util.c virtual.c blake2s_ref.c blake2sp_ref.c)
XZ_L := $(XZ)/liblzma
XZ_C := $(addprefix $(XZ_L)/common/, common.c filter_common.c filter_decoder.c easy_preset.c vli_decoder.c vli_size.c \
        block_decoder.c block_header_decoder.c block_util.c index_hash.c stream_decoder.c stream_flags_common.c \
        stream_flags_decoder.c alone_decoder.c auto_decoder.c lzip_decoder.c index.c index_decoder.c filter_flags_decoder.c) \
        $(addprefix $(XZ_L)/check/, check.c crc32_fast.c crc64_fast.c sha256.c) \
        $(addprefix $(XZ_L)/delta/, delta_common.c delta_decoder.c) $(XZ_L)/lz/lz_decoder.c \
        $(addprefix $(XZ_L)/lzma/, lzma_decoder.c lzma2_decoder.c lzma_encoder_presets.c) \
        $(addprefix $(XZ_L)/simple/, arm.c arm64.c armthumb.c ia64.c powerpc.c riscv.c simple_coder.c simple_decoder.c sparc.c x86.c)
Z_C  := $(addprefix $(Z)/, adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c)
ZSTD_C := $(wildcard $(ZSTD)/common/*.c $(ZSTD)/decompress/*.c)
MBED_C := $(addprefix $(MBED)/library/, aes.c aesni.c constant_time.c md.c pkcs5.c platform.c platform_util.c sha1.c sha256.c version.c)

DEPS_C := $(LA_C) $(XZ_C) $(Z_C) $(ZSTD_C) $(MBED_C)
DEPS_O := $(patsubst $(TP)/%.c,$(DEPS_BUILD)/%.o,$(DEPS_C))

# Third-party code: its warnings are not ours to fix
$(DEPS_BUILD)/%.o: $(TP)/%.c src/deps/config.h src/deps/psdm_mbedtls.h tools/mk/deps.mk
	@mkdir -p $(dir $@)
	@$(DEPS_CC) -O2 -w $(DEPS_FLAGS) -DHAVE_CONFIG_H -DLIBARCHIVE_STATIC -DLZMA_API_STATIC -DZSTD_DISABLE_ASM=1 $(DEPS_INC) \
	    -I$(XZ)/common -I$(XZ_L)/common -I$(XZ_L)/check -I$(XZ_L)/lz -I$(XZ_L)/lzma -I$(XZ_L)/rangecoder -I$(XZ_L)/delta \
	    -I$(XZ_L)/simple -I$(MBED)/library -c -o $@ $<

