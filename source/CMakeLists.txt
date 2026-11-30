cmake_minimum_required(VERSION 3.20)
project(MicThingy C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)   # miniaudio uses a few GNU extensions on Linux
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------- hardening
# Stack canaries in every function with a local buffer (ours and the vendored libraries: they parse audio files and
# device names); Windows: ASLR (64-bit, high entropy) + DEP spelled out; Linux: read-only relocations, no lazy binding.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
  add_compile_options(-fstack-protector-strong)
  add_link_options(-fstack-protector-strong)
  if(WIN32)
    add_link_options(-static -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va)   # -static: no libssp / libgcc DLL next to the .exe
  elseif(UNIX AND NOT APPLE)
    add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
  endif()
endif()

# ---------------------------------------------------------------- RNNoise
# Upstream has no CMake support; build the portable (non-RTCD) C path.
# Weights are compiled in (src/rnnoise_data.c), so rnnoise_create(NULL) works.
set(RNN ${CMAKE_SOURCE_DIR}/third_party/rnnoise)
add_library(rnnoise STATIC
  ${RNN}/src/denoise.c
  ${RNN}/src/rnn.c
  ${RNN}/src/pitch.c
  ${RNN}/src/kiss_fft.c
  ${RNN}/src/celt_lpc.c
  ${RNN}/src/nnet.c
  ${RNN}/src/nnet_default.c
  ${RNN}/src/parse_lpcnet_weights.c
  ${RNN}/src/rnnoise_data.c
  ${RNN}/src/rnnoise_tables.c)
target_include_directories(rnnoise PUBLIC ${RNN}/include PRIVATE ${RNN}/src)
target_compile_definitions(rnnoise PRIVATE RNNOISE_BUILD DISABLE_DEBUG_FLOAT)   # int8 weights only: 3-4x faster, 8 MB smaller
if(NOT MSVC)
  target_compile_options(rnnoise PRIVATE -O3 -w)
endif()
if(UNIX)
  target_link_libraries(rnnoise PUBLIC m)
endif()

# x86-64: RNNoise's own run-time CPU dispatch (SSE4.1 / AVX2+FMA kernels for the network layers);
# the portable C path stays as the fallback and is chosen on other CPUs. Opt out: -DVF_RNNOISE_SIMD=OFF.
option(VF_RNNOISE_SIMD "Use RNNoise's SSE4.1/AVX2 kernels with run-time dispatch (x86-64)" ON)
if(VF_RNNOISE_SIMD AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64" AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
  target_sources(rnnoise PRIVATE ${RNN}/src/x86/x86cpu.c ${RNN}/src/x86/x86_dnn_map.c
                                 ${RNN}/src/x86/nnet_sse4_1.c ${RNN}/src/x86/nnet_avx2.c)
  set_source_files_properties(${RNN}/src/x86/nnet_sse4_1.c PROPERTIES COMPILE_OPTIONS "-msse4.1")
  set_source_files_properties(${RNN}/src/x86/nnet_avx2.c PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
  target_compile_definitions(rnnoise PRIVATE RNN_ENABLE_X86_RTCD OPUS_HAVE_RTCD OPUS_X86_MAY_HAVE_SSE4_1
                             OPUS_X86_MAY_HAVE_AVX2 CPU_INFO_BY_C)
  target_include_directories(rnnoise PRIVATE ${RNN}/src/x86)
  message(STATUS "mic thingy: RNNoise SIMD dispatch enabled")
endif()

# ---------------------------------------------------------------- miniaudio
add_library(miniaudio STATIC src/audio/miniaudio_impl.c)
target_include_directories(miniaudio PUBLIC ${CMAKE_SOURCE_DIR}/third_party/miniaudio)
if(NOT MSVC)
  target_compile_options(miniaudio PRIVATE -w)
endif()
if(UNIX)
  target_link_libraries(miniaudio PUBLIC pthread m ${CMAKE_DL_LIBS})
endif()

# ---------------------------------------------------------------- core lib
add_library(vfcore STATIC
  src/dsp/biquad.c
  src/dsp/minphase.c
  src/dsp/simd.c
  src/dsp/fx_highpass.c
  src/dsp/fx_rnnoise.c
  src/dsp/fft960.c
  src/dsp/nn.c
  src/dsp/nn_weights.c
  src/dsp/erbdf.c
  src/dsp/erbdf_weights.c
  src/dsp/dfnet_sota.c
  src/dsp/dfnet_sota_weights.c
  src/dsp/fx_nn.c
  src/dsp/fx_gate.c
  src/dsp/fx_compressor.c
  src/dsp/fx_eq3.c
  src/dsp/fx_limiter.c
  src/dsp/fx_hum.c
  src/dsp/fx_guard.c
  src/dsp/fx_warmth.c
  src/dsp/fx_deesser.c
  src/dsp/fx_agc.c
  src/dsp/fx_breath.c
  src/dsp/fx_dereverb.c
  src/dsp/fx_voice.c
  src/dsp/fx_aec.c
  src/dsp/anc.c
  src/dsp/chain.c
  src/dsp/pipeline.c
  src/dsp/spectrum.c
  src/audio/engine.c
  src/audio/devices.c
  src/audio/sink.c
  src/audio/monitor.c
  src/audio/sysaudio.c
  src/audio/vmic_shm.c
  src/app/soundboard.c
  src/app/settings_ext.c
  src/app/recorder.c
  src/app/hotkeys.c
  src/app/stats.c
  src/app/calibrate.c
  src/app/undo.c
  src/app/theme.c
  src/app/look.c
  src/app/automute.c
  src/app/appwatch.c
  src/app/howl.c
  src/app/update.c
  src/app/abtest.c
  src/util/thread.c
  src/util/cmdline.c
  src/util/console.c
  src/util/ringbuf.c
  src/util/wavio.c
  src/util/ini.c
  src/util/platform.c
  src/util/sha256.c
  src/app/session.c
  src/app/settings.c
  src/app/i18n.c
  src/app/icon_art.c
  src/app/overlay.c)
target_include_directories(vfcore PUBLIC src)
target_link_libraries(vfcore PUBLIC rnnoise miniaudio)
if(WIN32)
  target_link_libraries(vfcore PUBLIC ole32 uuid shell32)   # winhttp is loaded at run time (app/update.c)
endif()

# Virtual microphone: PipeWire on Linux, stub elsewhere (Windows uses VB-Cable).
option(VF_PIPEWIRE "Build the PipeWire virtual microphone (Linux)" ${UNIX})
if(VF_PIPEWIRE AND UNIX AND NOT APPLE)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
  target_sources(vfcore PRIVATE src/audio/vmic_pipewire.c)
  target_link_libraries(vfcore PUBLIC PkgConfig::PIPEWIRE)
  # SPA headers use GNU extensions that -Wpedantic flags.
  set_source_files_properties(src/audio/vmic_pipewire.c PROPERTIES COMPILE_OPTIONS "-Wno-pedantic")
  message(STATUS "mic thingy: PipeWire virtual microphone enabled")
else()
  target_sources(vfcore PRIVATE src/audio/vmic_stub.c)
endif()
if(MSVC)
  target_compile_options(vfcore PRIVATE /W4)
else()
  target_compile_options(vfcore PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------- executables
# Windows resources: the icon (assets/mic-thingy.ico, generated by tools/make_icon.c)
set(VF_RESOURCES "")
if(WIN32)
  enable_language(RC)
  set(VF_ICON_PATH "${CMAKE_SOURCE_DIR}/assets/mic-thingy.ico")
  configure_file(assets/mic-thingy.rc.in ${CMAKE_BINARY_DIR}/mic-thingy.rc @ONLY)
  # Own object library: windres breaks on the target include paths when the project
  # path contains spaces ("mic thingy"), and the resource needs none.
  add_library(vf_resources OBJECT ${CMAKE_BINARY_DIR}/mic-thingy.rc)
  # the .rc only names the .ico, so rebuild the resource whenever the icon file changes
  set_source_files_properties(${CMAKE_BINARY_DIR}/mic-thingy.rc PROPERTIES OBJECT_DEPENDS ${VF_ICON_PATH})
  set(VF_RESOURCES $<TARGET_OBJECTS:vf_resources>)
endif()

add_executable(mic-thingy-cli src/main_cli.c ${VF_RESOURCES})
target_link_libraries(mic-thingy-cli PRIVATE vfcore)
if(NOT MSVC)
  target_compile_options(mic-thingy-cli PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------- GUI (raylib + raygui)
option(VF_GUI "Build the raylib GUI (mic-thingy)" ON)
if(VF_GUI)
  # raylib without its audio module: raudio embeds its own miniaudio, which would
  # clash with ours, and mic thingy does all audio itself.
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_GAMES OFF CACHE BOOL "" FORCE)
  set(CUSTOMIZE_BUILD ON CACHE BOOL "" FORCE)
  set(SUPPORT_MODULE_RAUDIO OFF CACHE BOOL "" FORCE)
  set(USE_AUDIO OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/raylib EXCLUDE_FROM_ALL)
  if(TARGET raylib AND NOT MSVC)
    target_compile_options(raylib PRIVATE -w)
  endif()
  add_executable(mic-thingy src/main_gui.c src/app/tray.c src/app/win_chrome.c ${VF_RESOURCES})
  target_include_directories(mic-thingy PRIVATE third_party/raygui)
  target_link_libraries(mic-thingy PRIVATE vfcore raylib)
  if(WIN32)
    target_link_libraries(mic-thingy PRIVATE shell32 user32 gdi32)   # dwmapi / winmm: loaded at run time (app/win_chrome.c)
    set_target_properties(mic-thingy PROPERTIES WIN32_EXECUTABLE ON)   # no console window
  endif()
  if(NOT MSVC)
    # raygui itself triggers a few warnings; keep our own code strict elsewhere.
    target_compile_options(mic-thingy PRIVATE -Wall -Wno-unused-function -Wno-unused-parameter
                                               -Wno-unused-but-set-variable)
  endif()
endif()

# ---------------------------------------------------------------- tests
enable_testing()
add_executable(test_dsp tests/test_dsp.c)
target_link_libraries(test_dsp PRIVATE vfcore)
if(NOT MSVC)
  target_compile_options(test_dsp PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME dsp COMMAND test_dsp)
add_executable(test_fx tests/test_fx.c)
target_link_libraries(test_fx PRIVATE vfcore)
if(NOT MSVC)
  target_compile_options(test_fx PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME fx COMMAND test_fx)
add_executable(test_app tests/test_app.c)
target_link_libraries(test_app PRIVATE vfcore)
if(NOT MSVC)
  target_compile_options(test_app PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME app COMMAND test_app)

# ---------------------------------------------------------------- offline tools
add_executable(mic-thingy-file tools/vf_file.c)
target_link_libraries(mic-thingy-file PRIVATE vfcore)
add_executable(vf-eval tools/vf_eval.c)
target_link_libraries(vf-eval PRIVATE vfcore)
add_executable(vf-latency tools/vf_latency.c)
target_link_libraries(vf-latency PRIVATE vfcore)
add_executable(make_icon tools/make_icon.c src/app/icon_art.c)
target_include_directories(make_icon PRIVATE src third_party/raylib/src)
if(NOT MSVC)
  target_compile_options(make_icon PRIVATE -w)   # stb_image_write
endif()
if(UNIX)
  target_link_libraries(make_icon PRIVATE m)
endif()
add_executable(vf-bench tools/vf_bench.c)
target_link_libraries(vf-bench PRIVATE vfcore)
add_executable(fuzz-ini tools/fuzz_ini.c)
target_link_libraries(fuzz-ini PRIVATE vfcore)
add_test(NAME fuzz_ini COMMAND fuzz-ini --iterations 30000 --seed 1)
add_executable(vf-record tools/vf_record.c)
target_link_libraries(vf-record PRIVATE vfcore)
add_executable(vf-loop tools/vf_loop.c)
target_link_libraries(vf-loop PRIVATE vfcore)
if(UNIX)
  target_link_libraries(vf-loop PRIVATE m)
endif()
add_executable(vf-synth tools/vf_synth.c)
target_link_libraries(vf-synth PRIVATE vfcore)
if(UNIX)
  target_link_libraries(vf-synth PRIVATE m)
endif()
foreach(t mic-thingy-file vf-eval vf-latency vf-record vf-loop vf-synth vf-bench fuzz-ini)
  if(NOT MSVC)
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endforeach()
