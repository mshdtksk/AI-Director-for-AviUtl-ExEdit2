cmake_minimum_required(VERSION 3.20)
project(AIDirector LANGUAGES CXX)

add_library(AIDirector SHARED
    src/plugin.cpp
    src/host_tools.cpp
    src/llm.cpp
    src/media.cpp
    src/catalog.cpp
    src/audio.cpp
)

target_include_directories(AIDirector PRIVATE
    third_party/aviutl2_sdk_mirror/include
    third_party
)
target_compile_features(AIDirector PRIVATE cxx_std_20)
# SDKのヘッダーがstdint.hの型を前提にしている為 /FI で読み込む
target_compile_options(AIDirector PRIVATE /FIstdint.h /utf-8 /W3 /EHsc)
target_compile_definitions(AIDirector PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(AIDirector PRIVATE winhttp crypt32 comctl32 comdlg32 ole32 windowscodecs mfplat mfreadwrite mfuuid)

# 配布物にVC++ランタイムのインストールを要求しないよう静的リンクする
set_property(TARGET AIDirector PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# AviUtl2の汎用プラグインの拡張子
set_target_properties(AIDirector PROPERTIES SUFFIX ".aux2")

# 単体検証用ハーネス (AviUtl2本体を起動せずにツール処理とAIとの往復を確認する)
add_executable(aidirector_tests tests/harness.cpp src/host_tools.cpp src/llm.cpp src/media.cpp src/catalog.cpp src/audio.cpp)
target_include_directories(aidirector_tests PRIVATE third_party/aviutl2_sdk_mirror/include third_party)
target_compile_features(aidirector_tests PRIVATE cxx_std_20)
target_compile_options(aidirector_tests PRIVATE /FIstdint.h /utf-8 /W3 /EHsc)
target_compile_definitions(aidirector_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(aidirector_tests PRIVATE winhttp crypt32 ole32 windowscodecs mfplat mfreadwrite mfuuid)

# MP4 / MOV などを読み込む入力プラグイン (Media Foundation)
add_library(MFVideoReader SHARED src/mf_input.cpp)
target_include_directories(MFVideoReader PRIVATE third_party/aviutl2_sdk_mirror/include)
target_compile_features(MFVideoReader PRIVATE cxx_std_20)
target_compile_options(MFVideoReader PRIVATE /FIstdint.h /utf-8 /W3 /EHsc)
target_compile_definitions(MFVideoReader PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS NOMINMAX)
target_link_libraries(MFVideoReader PRIVATE ole32 mfplat mfreadwrite mfuuid)
set_property(TARGET MFVideoReader PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set_target_properties(MFVideoReader PROPERTIES SUFFIX ".aui2")

add_executable(mfinput_test tests/mfinput_test.cpp)
target_include_directories(mfinput_test PRIVATE third_party/aviutl2_sdk_mirror/include)
target_compile_features(mfinput_test PRIVATE cxx_std_20)
target_compile_options(mfinput_test PRIVATE /FIstdint.h /utf-8 /W3 /EHsc)
target_compile_definitions(mfinput_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS NOMINMAX)
target_link_libraries(mfinput_test PRIVATE ole32 mfplat mfreadwrite mfuuid)
