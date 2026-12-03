# mbedtls.cmake — Mbed TLS, the one library this project uses (Step 19).
#
# What comes from it: SHA-256, AES, elliptic curves (P-256), X.509
# certificates, and the TLS / DTLS handshakes. Everything else is written by
# hand in src/.
#
# Version: the SAME release ESP-IDF 6.2 ships (4.1.1), so the desktop and the
# ESP32 run the same crypto code. Mbed TLS 4 has two parts:
#
#   tfpsacrypto   the algorithms, behind the PSA Crypto API (psa_generate_key,
#                 psa_hash_compute, psa_sign_hash ...). The old per-algorithm
#                 API (mbedtls_sha256(), mbedtls_ecdsa_...) is gone in 4.x.
#   mbedx509      certificates
#   mbedtls       TLS and DTLS
#
# The first configure downloads the release archive (7 MB) into the build
# folder and checks its SHA-256 against the value published on the release
# page. To build without network access, point CMake at an unpacked copy:
#
#   cmake -B build -DFETCHCONTENT_SOURCE_DIR_MBEDTLS=/path/to/mbedtls-4.1.1
#
# This file is included BEFORE the project's own warning and C++ flags are
# set, so those do not apply to the library's C code.
#
# Linked by wr_base (PUBLIC), so every library of ours can use it: the WebRTC
# stack for DTLS and SRTP, the CMAF recorder for its TLS client.

include(FetchContent)

set(WR_MBEDTLS_VERSION 4.1.1)
FetchContent_Declare(mbedtls
  URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${WR_MBEDTLS_VERSION}/mbedtls-${WR_MBEDTLS_VERSION}.tar.bz2
  URL_HASH SHA256=3359a349e23db3d5536fcee032ae7b2ecbfc08972fab643089b5cbf2a375c98c
)

# Only the three static libraries: no sample programs, no tests of theirs.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)   # a newer compiler must not break our build
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
# Our additions to the default configuration (on the ESP32: sdkconfig options
# of the same names, see esp32/mbedtls.defaults).
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_LIST_DIR}/mbedtls_user_config.h" CACHE FILEPATH "" FORCE)

FetchContent_GetProperties(mbedtls)
if(NOT mbedtls_POPULATED)
  FetchContent_Populate(mbedtls)
  # EXCLUDE_FROM_ALL: build only what our targets link.
  add_subdirectory(${mbedtls_SOURCE_DIR} ${mbedtls_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()

# What our libraries link.
set(WR_MBEDTLS_LIBS mbedtls mbedx509 tfpsacrypto)
