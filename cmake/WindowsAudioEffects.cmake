# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
include(FetchContent)
FetchContent_Declare(windows_rnnoise
    URL https://codeload.github.com/xiph/rnnoise/tar.gz/refs/tags/v0.2
    URL_HASH SHA256=e4a17eb1493b7551f9f7781d2acc67b8847d6ed7c4b64db0fd62c017021ae1ec)
FetchContent_Declare(windows_rnnoise_model
    URL https://media.xiph.org/rnnoise/models/rnnoise_data-0b50c45.tar.gz
    URL_HASH SHA256=4ac81c5c0884ec4bd5907026aaae16209b7b76cd9d7f71af582094a2f98f4b43)
FetchContent_Declare(windows_speexdsp
    URL https://codeload.github.com/xiph/speexdsp/tar.gz/refs/tags/SpeexDSP-1.2.1
    URL_HASH SHA256=d17ca363654556a4ff1d02cc13d9eb1fc5a8642c90b40bd54ce266c3807b91a7)
FetchContent_MakeAvailable(windows_rnnoise windows_rnnoise_model windows_speexdsp)

set(rnnoise_sources denoise rnn pitch kiss_fft celt_lpc nnet nnet_default parse_lpcnet_weights rnnoise_tables)
list(TRANSFORM rnnoise_sources PREPEND "${windows_rnnoise_SOURCE_DIR}/src/")
list(TRANSFORM rnnoise_sources APPEND ".c")
add_library(windows_rnnoise STATIC ${rnnoise_sources} "${windows_rnnoise_model_SOURCE_DIR}/src/rnnoise_data.c")
target_include_directories(windows_rnnoise SYSTEM PUBLIC "${windows_rnnoise_SOURCE_DIR}/include"
    PRIVATE "${windows_rnnoise_SOURCE_DIR}/src" "${windows_rnnoise_model_SOURCE_DIR}/src")
target_compile_definitions(windows_rnnoise PRIVATE RNNOISE_BUILD OPUS_X86_MAY_HAVE_SSE2 _CRT_SECURE_NO_WARNINGS)

set(speex_sources preprocess filterbank fftwrap smallft mdf)
list(TRANSFORM speex_sources PREPEND "${windows_speexdsp_SOURCE_DIR}/libspeexdsp/")
list(TRANSFORM speex_sources APPEND ".c")
add_library(windows_speexdsp STATIC ${speex_sources})
target_include_directories(windows_speexdsp SYSTEM PUBLIC "${windows_speexdsp_SOURCE_DIR}/include"
    PRIVATE "${windows_speexdsp_SOURCE_DIR}/win32")
target_compile_definitions(windows_speexdsp PRIVATE HAVE_CONFIG_H _CRT_SECURE_NO_WARNINGS)
