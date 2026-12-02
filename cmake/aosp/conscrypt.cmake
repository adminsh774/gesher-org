# Conscrypt's native library, libjavacrypto (external/conscrypt's
# common/src/jni, as Android.bp's libjavacrypto builds it), over BoringSSL
# (cmake/aosp/boringssl.cmake), and Gesher's networking pieces in compat/net
# (docs/network.md, ADR 0037), linked into dalvikvm.
#
# compat/net/javacrypto.cc registers it as the built-in library
# libjavacrypto.so, which Conscrypt's NativeCryptoJni loads; its JNI_OnLoad
# first brings the system CA certificates up to date from the host's trust
# store (compat/net/trust_store.cc on Windows, trust_store_darwin.cc on
# macOS). Conscrypt's sources are patched to take the
# POSIX side of their #ifdefs (gesher-base) rather than their own Windows
# ports, and to register their natives through System V thunks
# (patches/external/conscrypt).

set(_cs "${AOSP_DIR}/external/conscrypt")
set(_net "${CMAKE_SOURCE_DIR}/compat/net")
file(GLOB _cs_srcs "${_cs}/common/src/jni/main/cpp/conscrypt/*.cc")
list(SORT _cs_srcs)

if(APPLE)
  set(_trust_store_src ${_net}/trust_store_darwin.cc)
else()
  set(_trust_store_src ${_net}/trust_store.cc)
endif()
add_library(conscrypt_jni OBJECT ${_cs_srcs}
  ${_net}/javacrypto.cc ${_trust_store_src} ${_net}/fd_bio.cc)
target_include_directories(conscrypt_jni PRIVATE ${_cs}/common/src/jni/main/include
  ${_net}/include ${_net})
# STATIC_LIB: JNI_OnLoad_conscrypt instead of JNI_OnLoad; JNI_JARJAR_PREFIX:
# the platform's com.android.org.conscrypt classes, as Android.bp sets it.
target_compile_definitions(conscrypt_jni PRIVATE STATIC_LIB JNI_JARJAR_PREFIX=com/android/)
target_compile_options(conscrypt_jni PRIVATE -Wall -Wextra -Wno-unused-parameter
  -Wno-missing-field-initializers)
target_link_libraries(conscrypt_jni PUBLIC nativehelper log boringssl_ssl
  $<$<NOT:$<PLATFORM_ID:Darwin>>:crypt32>
  $<$<PLATFORM_ID:Darwin>:-framework Security>
  $<$<PLATFORM_ID:Darwin>:-framework CoreFoundation>)

target_link_libraries(dalvikvm PRIVATE conscrypt_jni)

# The trust-store tests exercise the Windows implementation's internals.
if(NOT APPLE)
# The system CA directory holds only certificates; its manifest is next to it.
add_executable(trust_store_layout_test ${CMAKE_SOURCE_DIR}/tests/native/trust_store_layout_test.cc
  ${_net}/trust_store.cc)
target_include_directories(trust_store_layout_test PRIVATE ${_net}/include ${_net})
target_compile_options(trust_store_layout_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(trust_store_layout_test PRIVATE boringssl_crypto crypt32)

# The user-added CAs: which of Windows' roots were installed on this PC, and
# cacerts-added laid out as Android's TrustedCertificateStore keeps it.
add_executable(trust_store_user_test ${CMAKE_SOURCE_DIR}/tests/native/trust_store_user_test.cc
  ${_net}/trust_store.cc)
target_include_directories(trust_store_user_test PRIVATE ${_net}/include ${_net})
target_compile_options(trust_store_user_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(trust_store_user_test PRIVATE boringssl_crypto crypt32)

# com.gesher.net.WindowsNetworks's natives (the built-in library libgesher_net.so).
# Windows-only for now: the Darwin network natives (SystemConfiguration,
# Bonjour, CoreWLAN) come with the framework slice.
# Windows' networks for the connectivity service, and the INTERNET permission's
# switch (<gesher/inet.h>), plus the libgesher_nsd.so multicast query transport, the
# libgesher_wifi.so WLAN reader and the libgesher_cellular.so Mobile Broadband reader.
add_library(gesher_net_natives OBJECT ${_net}/windows_networks.cc ${_net}/windows_nsd.cc
  ${_net}/windows_wifi.cc ${_net}/windows_cellular.cc ${_net}/cost_events_win.cc)
target_include_directories(gesher_net_natives PRIVATE ${_net}/include)
target_compile_options(gesher_net_natives PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(gesher_net_natives PUBLIC nativehelper iphlpapi ole32 oleaut32 ws2_32)
target_link_libraries(dalvikvm PRIVATE gesher_net_natives)
endif()
