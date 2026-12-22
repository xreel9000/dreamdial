# SPDX-License-Identifier: MPL-2.0
# mbedtls.mk - builds the vendored mbedTLS 4.1.x (third_party/mbedtls) with
# our config (port/mbedtls/dpc_*_config.h). Included by the main Makefile;
# expects BUILD, HARDEN and CC. Gives MBEDTLS_INC, MBEDTLS_SRCS,
# MBEDTLS_CFLAGS and the rule for $(BUILD)/libmbedtls.a (or $(MBT_OUT)).

MBT     := third_party/mbedtls
MBT_TF  := $(MBT)/tf-psa-crypto
MBEDTLS_DEFS := -DMBEDTLS_CONFIG_FILE='"dpc_tls_config.h"' \
                -DTF_PSA_CRYPTO_CONFIG_FILE='"dpc_crypto_config.h"'
# public headers (what our code needs)
MBEDTLS_INC := -Iport/mbedtls -I$(MBT)/include -I$(MBT_TF)/include \
               -I$(MBT_TF)/drivers/builtin/include $(MBEDTLS_DEFS)
# private headers (only for building the library itself)
MBT_PRIV_INC := -I$(MBT)/library -I$(MBT_TF)/core -I$(MBT_TF)/dispatch \
                -I$(MBT_TF)/drivers/builtin/src -I$(MBT_TF)/utilities \
                -I$(MBT_TF)/platform -I$(MBT_TF)/extras

MBEDTLS_SRCS := $(wildcard $(MBT)/library/*.c $(MBT_TF)/core/*.c \
                $(MBT_TF)/drivers/builtin/src/*.c $(MBT_TF)/platform/*.c \
                $(MBT_TF)/utilities/*.c $(MBT_TF)/extras/*.c)
MBEDTLS_CFLAGS := -std=c99 -O2 -g $(HARDEN) $(MBEDTLS_INC) $(MBT_PRIV_INC)
MBEDTLS_HDRS := $(wildcard port/mbedtls/*.h)
