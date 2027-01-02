cmake_minimum_required(VERSION 3.20)
project(valid_analyzer LANGUAGES CXX)

# The appliance (spec 5.2c): one C++ application. This file builds the core
# library, the generator, the network input and output, the `valid`
# executable and the tests.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# windows.h (via winsock2.h) defines min/max macros that break std::max;
# MSVC defines M_PI only with _USE_MATH_DEFINES.
if(WIN32)
  add_compile_definitions(NOMINMAX _USE_MATH_DEFINES)
endif()
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()
# No -ffast-math / /fp:fast anywhere: the decoder must match the Python
# reference to 1 us, which needs strict IEEE double arithmetic.

# The web UI page, compiled into the binary (spec 9.1).
set(VALID_WEB_ASSETS "${CMAKE_CURRENT_BINARY_DIR}/web_assets.cpp")
add_custom_command(
  OUTPUT "${VALID_WEB_ASSETS}"
  COMMAND "${CMAKE_COMMAND}" -DIN="${CMAKE_CURRENT_SOURCE_DIR}/web/index.html"
          -DOUT="${VALID_WEB_ASSETS}" -DNAME=kIndexHtml -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/index.html" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake"
  COMMENT "Embedding web/index.html")

# The voice-ident word clips (src/gen/voice.cpp), compiled into the binary.
set(VALID_VOICE_ASSETS "${CMAKE_CURRENT_BINARY_DIR}/voice_assets.cpp")
add_custom_command(
  OUTPUT "${VALID_VOICE_ASSETS}"
  COMMAND "${CMAKE_COMMAND}" -DIN="${CMAKE_CURRENT_SOURCE_DIR}/assets/voice/words.bin"
          -DOUT="${VALID_VOICE_ASSETS}" -DNS=valid::gen::assets -DNAME=kVoiceWords
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bin.cmake"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/voice/words.bin" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bin.cmake"
  COMMENT "Embedding assets/voice/words.bin")

add_library(valid_core
  src/dsp.cpp
  src/audio.cpp
  src/video.cpp
  src/analysis.cpp
  src/json.cpp
  src/profile.cpp
  src/live.cpp
  src/source.cpp
  src/calibration.cpp
  src/service.cpp
  src/boot.cpp
  src/network.cpp
  src/net/settings.cpp
  src/logfile.cpp
  src/log_writer.cpp
  src/web.cpp
  src/password.cpp
  src/single_instance.cpp
  src/jpeg.cpp
  src/ingest.cpp
  src/idents.cpp
  src/genpanel.cpp
  src/genbridge.cpp
  src/png.cpp
  src/meter.cpp
  src/raster_check.cpp
  src/latency_alert.cpp
  src/blits.cpp
  src/glass.cpp
  src/auto_reader.cpp
  src/qrmon.cpp
  "${VALID_WEB_ASSETS}"
)

# QR codes (Glass and MatchBox, QR Notes.md): the payload format plus
# vendored quirc (finding and reading, ISC) and qrcodegen (drawing, MIT).
# Used by the reader and the generator.
enable_language(C)
set(VALID_QR_VENDOR
  third_party/quirc/decode.c
  third_party/quirc/identify.c
  third_party/quirc/quirc.c
  third_party/quirc/version_db.c
  third_party/qrcodegen/qrcodegen.cpp)
set_source_files_properties(${VALID_QR_VENDOR} PROPERTIES COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>")
add_library(valid_qr src/qr.cpp ${VALID_QR_VENDOR})
target_include_directories(valid_qr PUBLIC include PRIVATE third_party)

# Transport timing against the PTP frame grid (valid/transport.hpp):
# used by every Source and by the generator's output.
add_library(valid_transport src/transport.cpp)
target_include_directories(valid_transport PUBLIC include)

# Wall-clock time (NTP) for absolute latency, and thread priority: shared by
# reader and generator.
add_library(valid_utc src/utc.cpp src/ptp.cpp src/low_priority.cpp)
target_include_directories(valid_utc PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(valid_utc PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(valid_utc PUBLIC ws2_32)
endif()

# The generator (spec 15): sequence synthesis, clock and crosshair, RP 198
# background, ident text (stb_truetype, vendored) and file output.
add_library(valid_gen
  src/gen/format.cpp
  src/gen/audio.cpp
  src/gen/frame.cpp
  src/gen/background.cpp
  src/gen/clock.cpp
  src/gen/text.cpp
  src/gen/timecode_burn.cpp
  src/gen/generator.cpp
  src/gen/file_output.cpp
  src/gen/cli.cpp
  src/gen/loopback.cpp
  src/gen/qr_beacon.cpp
  src/timecode.cpp
  src/gen/voice.cpp
  "${VALID_VOICE_ASSETS}"
)
target_include_directories(valid_gen PUBLIC include PRIVATE third_party)
target_link_libraries(valid_gen PUBLIC Threads::Threads valid_qr valid_utc)
target_include_directories(valid_core PUBLIC include)
find_package(Threads REQUIRED)

# ST 2110 diagnostics (build plan item 10): SDP parsing and the PTP /
# audio flow layout line.
add_library(valid_st2110 src/st2110.cpp)
target_include_directories(valid_st2110 PUBLIC include)

# The generator's output (spec 15.3), whatever sends it.
add_library(valid_playout src/playout/output.cpp src/playout/v210.cpp src/playout/generator_output.cpp)
target_include_directories(valid_playout PUBLIC include)
target_link_libraries(valid_playout PUBLIC valid_gen valid_utc Threads::Threads)

# ST 2110 on a plain network card: the receiver, and a simulated input.
add_library(valid_net src/net/receiver.cpp src/net/merge.cpp src/net/anc.cpp src/net/sound.cpp src/net/stamp_check.cpp src/net/sim_port.cpp src/net/sim_output.cpp
  src/net/card.cpp src/net/card_options.cpp src/net/card_master.cpp src/net/card_picture.cpp)
target_include_directories(valid_net PUBLIC include)
target_link_libraries(valid_net PUBLIC valid_playout valid_transport valid_st2110 valid_core)   # each uses the other: InputFormat

# The network card (net/card.hpp): Intel's Media Transport Library with our patches,
# from deploy/linux/card/build.sh. ON: without it nothing is built.
set(VALID_CARD AUTO CACHE STRING "Support for the network card: ON, OFF, or AUTO if the library is found")
if(NOT VALID_CARD STREQUAL "OFF" AND UNIX AND NOT APPLE)
  find_package(PkgConfig)
  if(PkgConfig_FOUND)
    pkg_check_modules(MTL mtl)
    pkg_check_modules(DPDK libdpdk)
  endif()
endif()
if(MTL_FOUND AND DPDK_FOUND)
  # Without the patches it would follow the first grandmaster for good.
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_INCLUDES ${MTL_INCLUDE_DIRS})
  check_cxx_source_compiles("#include <mtl/mtl_api.h>
    int main() { mtl_init_params p{}; return p.ptp_announce_notify || p.port_params[0].fec_capa || p.ptp_outlier_ns; }" VALID_MTL_PATCHED)
  unset(CMAKE_REQUIRED_INCLUDES)
  if(VALID_MTL_PATCHED)
    # DPDK's headers want its own compiler flags (-march). They stay with these files:
    # anywhere else they would change how the readings are rounded.
    add_library(valid_card OBJECT src/net/card_mtl.cpp src/net/card_mtl_in.cpp src/net/card_mtl_out.cpp)
    target_include_directories(valid_card PRIVATE include)
    target_include_directories(valid_card SYSTEM PRIVATE ${MTL_INCLUDE_DIRS} ${DPDK_INCLUDE_DIRS})
    target_compile_options(valid_card PRIVATE ${DPDK_CFLAGS_OTHER} -ffp-contract=off)
    target_sources(valid_net PRIVATE $<TARGET_OBJECTS:valid_card>)
    target_compile_definitions(valid_net PRIVATE VALID_HAS_MTL)
    target_link_directories(valid_net PUBLIC ${MTL_LIBRARY_DIRS})
    target_link_libraries(valid_net PUBLIC ${MTL_LIBRARIES} rte_ethdev)
    set(VALID_HAS_CARD ON)
  else()
    message(WARNING "The Media Transport Library found lacks VALID's patches (deploy/linux/card/build.sh); it is not used")
  endif()
endif()
if(VALID_CARD STREQUAL "ON" AND NOT VALID_HAS_CARD)
  message(FATAL_ERROR "VALID_CARD is ON, but the Media Transport Library with VALID's patches was not found (deploy/linux/card/build.sh)")
endif()

# NMOS: registers with the plant's registry and takes connections.
add_library(valid_nmos src/nmos/http.cpp src/nmos/node.cpp)
target_include_directories(valid_nmos PUBLIC include)
target_link_libraries(valid_nmos PUBLIC valid_core valid_st2110 valid_utc Threads::Threads)
if(WIN32)
  target_link_libraries(valid_nmos PUBLIC ws2_32)
endif()

target_link_libraries(valid_core PUBLIC Threads::Threads valid_nmos valid_net valid_gen valid_transport valid_st2110 valid_qr valid_utc)
if(WIN32)
  target_link_libraries(valid_core PUBLIC ws2_32)
endif()

enable_testing()

add_executable(test_dsp tests/test_dsp.cpp)
target_link_libraries(test_dsp PRIVATE valid_core)
add_test(NAME dsp COMMAND test_dsp)

add_executable(test_gap_edge tests/test_gap_edge.cpp)
target_link_libraries(test_gap_edge PRIVATE valid_core)
add_test(NAME gap_edge COMMAND test_gap_edge)

add_executable(test_vectors tests/test_vectors.cpp)
target_link_libraries(test_vectors PRIVATE valid_core)
set(VALID_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/vectors" CACHE PATH
    "Vectors exported by python_deprecated/tests/export_vectors.py")
add_test(NAME reference_vectors COMMAND test_vectors "${VALID_VECTORS_DIR}")
set_tests_properties(reference_vectors PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_analysis tests/test_analysis.cpp)
target_link_libraries(test_analysis PRIVATE valid_core)
add_test(NAME reference_analysis COMMAND test_analysis "${VALID_VECTORS_DIR}")
set_tests_properties(reference_analysis PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_profile tests/test_profile.cpp)
target_link_libraries(test_profile PRIVATE valid_core)
add_test(NAME profile COMMAND test_profile "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_replay tests/test_live_replay.cpp)
target_link_libraries(test_live_replay PRIVATE valid_core)
add_test(NAME live_replay COMMAND test_live_replay "${VALID_VECTORS_DIR}")
set_tests_properties(live_replay PROPERTIES SKIP_RETURN_CODE 77)

# The live loop driven from raw pixels: the 720p reference decoded by
# ffmpeg (coded raster restored, as python_deprecated/filemode does), natively and upscaled
# to 1080p. Needs ffmpeg, media/ and the exported vectors; skipped otherwise.
find_program(FFMPEG ffmpeg)
set(VALID_REF_MEDIA "${CMAKE_CURRENT_SOURCE_DIR}/../media/valid_ref_720p5994.mov")
set(VALID_REF_VF "scale=in_range=tv:out_range=pc,pad=1280:720:(ow-iw)/2:(oh-ih)/2")
foreach(fmt "720;1280;720;" "1080;1920;1080;,scale=1920:1080:flags=lanczos")
  list(GET fmt 0 tag)
  list(GET fmt 1 w)
  list(GET fmt 2 h)
  list(GET fmt 3 extra)
  add_test(NAME live_frames_${tag}p COMMAND sh -c
    "[ -x '${FFMPEG}' ] && [ -f '${VALID_REF_MEDIA}' ] && [ -d '${VALID_VECTORS_DIR}/reference_720p5994' ] || exit 77; \
'${FFMPEG}' -v error -i '${VALID_REF_MEDIA}' -map 0:v:0 -vf '${VALID_REF_VF}${extra}' -pix_fmt gray -f rawvideo - | \
'$<TARGET_FILE:test_live_replay>' --frames '${VALID_VECTORS_DIR}/reference_720p5994' ${w} ${h} \
'${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles/valid8_${tag}p5994.json'")
  set_tests_properties(live_frames_${tag}p PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

# The appliance executable (spec 9.3): valid run / analyze / profiles.
add_executable(valid app/main.cpp)
target_link_libraries(valid PRIVATE valid_core valid_gen)

add_executable(test_generator tests/test_generator.cpp)
target_link_libraries(test_generator PRIVATE valid_gen)
add_test(NAME generator COMMAND test_generator)
add_executable(test_voice tests/test_voice.cpp)
target_link_libraries(test_voice PRIVATE valid_gen)
add_test(NAME voice COMMAND test_voice)

# Glass mode: synthetic camera scenes read blind; and a real recording of
# the app through a camera when media/ has it (skipped otherwise).
add_executable(test_glass tests/test_glass.cpp)
target_link_libraries(test_glass PRIVATE valid_core valid_gen)
add_test(NAME glass COMMAND test_glass --profiles "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")
set(VALID_GLASS_MEDIA "${CMAKE_CURRENT_SOURCE_DIR}/../media/Glass through camera.mov")
add_test(NAME glass_camera COMMAND sh -c
  "[ -f \"$1\" ] && command -v ffmpeg >/dev/null || exit 77; exec \"$0\" \"$1\" 80 4"
  $<TARGET_FILE:test_glass> "${VALID_GLASS_MEDIA}")
set_tests_properties(glass_camera PROPERTIES SKIP_RETURN_CODE 77)
# The app's own screen recording: variable frame rate, read at its own
# frame timestamps (every cycle within ~1 ms of truth +0.6 ms; it was read
# as 120 fps CFR before, which scattered the cycles over 7 ms).
set(VALID_GLASS_REF "${CMAKE_CURRENT_SOURCE_DIR}/../media/glass_ref.mov")
add_test(NAME glass_ref COMMAND sh -c
  "[ -f \"$1\" ] && command -v ffmpeg >/dev/null || exit 77; exec \"$0\" \"$1\" 0.6 1"
  $<TARGET_FILE:test_glass> "${VALID_GLASS_REF}")
set_tests_properties(glass_ref PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_loopback tests/test_loopback.cpp)
target_link_libraries(test_loopback PRIVATE valid_core valid_gen)
add_test(NAME loopback COMMAND test_loopback "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Live loop robustness: silent low channels, a tone change without
# silence, impulsive audio and a noise floor, through the loopback.
add_executable(test_logfile tests/test_logfile.cpp)
target_link_libraries(test_logfile PRIVATE valid_core)
add_test(NAME logfile COMMAND test_logfile)

add_executable(test_live_robust tests/test_live_robust.cpp)
target_link_libraries(test_live_robust PRIVATE valid_core valid_gen)
# One test per case, so they can run side by side.
foreach(case odd_channels lost_picture dropout_recovery tone_switch voice_idents stream_stops noisy_picture noisy_audio damaged_picture old_rows digits_in_picture closed_up_sound)
  add_test(NAME live_robust_${case} COMMAND test_live_robust "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()

# Text and brightness that change round the clock, and a hand and a flash that
# do not agree. One test per case.
add_executable(test_text_near_clock tests/test_text_near_clock.cpp)
target_link_libraries(test_text_near_clock PRIVATE valid_core valid_gen)
foreach(case appears captions blinks seconds on_disc fade gain_step no_hand flicker disagree processed processed_flash timecode)
  add_test(NAME text_near_clock_${case} COMMAND test_text_near_clock "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()

# A picture off the centre, and a signal with a flash but no circle.
add_executable(test_clock_place tests/test_clock_place.cpp)
target_link_libraries(test_clock_place PRIVATE valid_core valid_gen)
foreach(case small_move small_start far_start far_move no_circle)
  add_test(NAME clock_place_${case} COMMAND test_clock_place "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()

add_executable(test_live_early_left tests/test_live_early_left.cpp)
target_link_libraries(test_live_early_left PRIVATE valid_core valid_gen)
add_test(NAME live_early_left COMMAND test_live_early_left "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_cuts tests/test_live_cuts.cpp)
target_link_libraries(test_live_cuts PRIVATE valid_core valid_gen)
add_test(NAME live_cuts COMMAND test_live_cuts "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_dropouts tests/test_live_dropouts.cpp)
target_link_libraries(test_live_dropouts PRIVATE valid_core valid_gen)
# One test per kind of fault, so they can run side by side.
foreach(kind swap mute start black shift)
  add_test(NAME live_dropouts_${kind} COMMAND test_live_dropouts "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${kind})
endforeach()

# Tone estimates and QR search on their own threads read what they do on
# the measurement thread.
add_executable(test_background tests/test_background.cpp)
target_link_libraries(test_background PRIVATE valid_core valid_gen)
add_test(NAME background COMMAND test_background "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_rotation tests/test_rotation.cpp)
target_link_libraries(test_rotation PRIVATE valid_core valid_gen)
# Three parts, so they can run side by side; each reads the upright picture too.
foreach(part gamma large small)
  add_test(NAME rotation_${part} COMMAND test_rotation "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${part})
endforeach()

# Reading stability: a one-cycle outlier, a real step, a mono-summed pair,
# and one video epoch per cycle across channels.
add_executable(test_live_stability tests/test_live_stability.cpp)
target_link_libraries(test_live_stability PRIVATE valid_core valid_gen)
add_test(NAME live_stability COMMAND test_live_stability "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Coherence (sub-sample inter-channel delay) and polarity, read blind
# through the loopback.
add_executable(test_coherence tests/test_coherence.cpp)
target_link_libraries(test_coherence PRIVATE valid_core valid_gen)
add_test(NAME coherence COMMAND test_coherence "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# BLITS A/V timing (+/-6 s against the ring's BLITS turn) and tone level,
# read blind through the loopback.
add_executable(test_blits_live tests/test_blits_live.cpp)
target_link_libraries(test_blits_live PRIVATE valid_core valid_gen)
add_test(NAME blits_live COMMAND test_blits_live "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Generator -> file -> `valid analyze`, differential to 0.1 ms on all 16
# channels. Needs ffmpeg; skipped otherwise.
add_test(NAME generator_roundtrip COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/generator_roundtrip.sh"
  "$<TARGET_FILE:valid>" "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_CURRENT_BINARY_DIR}/gen_roundtrip")
set_tests_properties(generator_roundtrip PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_timecode tests/test_timecode.cpp)
target_link_libraries(test_timecode PRIVATE valid_core)
add_test(NAME timecode COMMAND test_timecode)
set_tests_properties(timecode PROPERTIES RUN_SERIAL TRUE)   # against the clock

add_executable(test_format_change tests/test_format_change.cpp)
target_link_libraries(test_format_change PRIVATE valid_core)
add_test(NAME format_change_picture COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" picture)
add_test(NAME format_change_service COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" service)
add_test(NAME format_change_two_inputs COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" service two)

add_executable(test_source_switch tests/test_source_switch.cpp)
target_link_libraries(test_source_switch PRIVATE valid_core)
add_test(NAME source_switch COMMAND test_source_switch "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")
# Latency and Content need generators that run in real time.
set_tests_properties(source_switch PROPERTIES RUN_SERIAL TRUE)

add_executable(test_four_inputs tests/test_four_inputs.cpp)
target_link_libraries(test_four_inputs PRIVATE valid_core)
foreach(case readings timing)
  add_test(NAME four_inputs_${case} COMMAND test_four_inputs "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()
set_tests_properties(four_inputs_timing PROPERTIES RUN_SERIAL TRUE)   # in real time

add_executable(test_playout tests/test_playout.cpp)
target_link_libraries(test_playout PRIVATE valid_core)
foreach(case pictures readings realtime)
  add_test(NAME playout_${case} COMMAND test_playout "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()
set_tests_properties(playout_realtime PROPERTIES RUN_SERIAL TRUE)

add_executable(test_net_receiver tests/test_net_receiver.cpp)
target_link_libraries(test_net_receiver PRIVATE valid_core)
foreach(case clean faults stamps formats service)
  add_test(NAME net_receiver_${case} COMMAND test_net_receiver "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()

add_executable(test_sim_output tests/test_sim_output.cpp)
target_link_libraries(test_sim_output PRIVATE valid_core)
foreach(case picture readings interlaced timing)
  add_test(NAME sim_output_${case} COMMAND test_sim_output "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()
set_tests_properties(sim_output_timing PROPERTIES RUN_SERIAL TRUE)   # against the clock

add_executable(test_net_sound tests/test_net_sound.cpp)
target_link_libraries(test_net_sound PRIVATE valid_net)
add_test(NAME net_sound COMMAND test_net_sound)

add_executable(test_stamp_check tests/test_stamp_check.cpp)
target_link_libraries(test_stamp_check PRIVATE valid_net)
add_test(NAME stamp_check COMMAND test_stamp_check)
set_tests_properties(stamp_check PROPERTIES RUN_SERIAL TRUE)   # partly against the clock

add_executable(test_latency_alert tests/test_latency_alert.cpp)
target_link_libraries(test_latency_alert PRIVATE valid_core)
add_test(NAME latency_alert COMMAND test_latency_alert)
add_test(NAME latency_alert_service COMMAND test_latency_alert "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")
set_tests_properties(latency_alert latency_alert_service PROPERTIES RUN_SERIAL TRUE)   # partly against the clock

add_executable(test_net_service tests/test_net_service.cpp)
target_link_libraries(test_net_service PRIVATE valid_core)
add_test(NAME net_service COMMAND test_net_service "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_test(NAME net_service_output COMMAND test_net_service "${CMAKE_CURRENT_SOURCE_DIR}/.." output)
add_test(NAME net_service_ptp COMMAND test_net_service "${CMAKE_CURRENT_SOURCE_DIR}/.." ptp)
set_tests_properties(net_service net_service_output net_service_ptp PROPERTIES RUN_SERIAL TRUE)   # its generators run in real time

# NMOS against a registry of our own that drops, refuses and fails; and what
# a controller's connections do to the readings ("route").
add_executable(test_nmos tests/test_nmos.cpp)
target_link_libraries(test_nmos PRIVATE valid_core)
add_test(NAME nmos COMMAND test_nmos)
add_test(NAME nmos_route COMMAND test_nmos route "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(nmos nmos_route PROPERTIES RUN_SERIAL TRUE)   # against the clock

# One stream on two network paths (ST 2022-7), and the ancillary data.
add_executable(test_two_paths tests/test_two_paths.cpp)
target_link_libraries(test_two_paths PRIVATE valid_core)
add_test(NAME two_paths COMMAND test_two_paths)
add_test(NAME two_paths_service COMMAND test_two_paths service "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(two_paths_service PROPERTIES RUN_SERIAL TRUE)   # against the clock

# The network card (docs: net/card.hpp). What needs no card and no driver:
add_executable(test_card_picture tests/test_card_picture.cpp)
target_link_libraries(test_card_picture PRIVATE valid_net)
add_test(NAME card_picture COMMAND test_card_picture)
# The plant's recordings are not in the repository.
set(VALID_RECORDINGS "" CACHE PATH "Folder with ST 2110 recordings (*.pcap) for the tests")
add_test(NAME card_picture_recorded COMMAND test_card_picture recorded "${VALID_RECORDINGS}")
set_tests_properties(card_picture_recorded PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_card_master tests/test_card_master.cpp)
target_link_libraries(test_card_master PRIVATE valid_net)
add_test(NAME card_master COMMAND test_card_master)
add_executable(test_card_options tests/test_card_options.cpp)
target_link_libraries(test_card_options PRIVATE valid_net)
add_test(NAME card_options COMMAND test_card_options)
# With the library, over a cable of software: tests/card_cable.sh up. Skipped without it.
if(VALID_HAS_CARD)
  add_executable(test_card tests/test_card.cpp)
  target_link_libraries(test_card PRIVATE valid_core)
  foreach(t IN ITEMS "loop 720p59.94" "loop 1080p29.97 GPM" "loop 1080i59.94" "timecode 720p59.94" "timecode 1080i59.94" "connect 720p59.94" "readings 720p59.94" "master")
    string(REPLACE " " ";" a "${t}")
    string(REPLACE " " "_" n "card_cable_${t}")
    add_test(NAME ${n} COMMAND test_card "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${a})
    set_tests_properties(${n} PROPERTIES RUN_SERIAL TRUE SKIP_RETURN_CODE 77 TIMEOUT 180)
  endforeach()
  add_test(NAME card_cable_program COMMAND test_card "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" program $<TARGET_FILE:valid>)
  set_tests_properties(card_cable_program PROPERTIES RUN_SERIAL TRUE SKIP_RETURN_CODE 77 TIMEOUT 180)
endif()

add_executable(test_missing_sound tests/test_missing_sound.cpp)
target_link_libraries(test_missing_sound PRIVATE valid_core)
add_test(NAME missing_sound COMMAND test_missing_sound "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_interlaced tests/test_interlaced.cpp)
target_link_libraries(test_interlaced PRIVATE valid_core)
add_test(NAME interlaced COMMAND test_interlaced "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" "${CMAKE_CURRENT_SOURCE_DIR}/tests/profiles")

add_executable(test_transport tests/test_transport.cpp)
target_link_libraries(test_transport PRIVATE valid_core)
add_test(NAME transport COMMAND test_transport)

add_executable(test_service tests/test_service.cpp)
target_link_libraries(test_service PRIVATE valid_core valid_gen)
add_test(NAME service COMMAND test_service "${CMAKE_CURRENT_SOURCE_DIR}/..")
# Its inputs run in real time.
set_tests_properties(service PROPERTIES RUN_SERIAL TRUE)
add_test(NAME service_media COMMAND test_service "${CMAKE_CURRENT_SOURCE_DIR}/.." --media)
set_tests_properties(service_media PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_web tests/test_web.cpp)
target_link_libraries(test_web PRIVATE valid_core)
add_test(NAME web COMMAND test_web)
# Timing checks (preview rate, publish latency): a CPU-starved reader thread
# misses frames the server rightly skips, so never share the CPU with other tests.
set_tests_properties(web PROPERTIES RUN_SERIAL TRUE)

add_executable(test_boot tests/test_boot.cpp)
target_link_libraries(test_boot PRIVATE valid_core)
add_test(NAME boot COMMAND test_boot)

add_executable(test_single_instance tests/test_single_instance.cpp)
target_link_libraries(test_single_instance PRIVATE valid_core)
add_test(NAME single_instance COMMAND test_single_instance)

add_executable(test_flash tests/test_flash.cpp)
target_link_libraries(test_flash PRIVATE valid_core)
add_test(NAME flash COMMAND test_flash)

add_executable(test_meter tests/test_meter.cpp)
target_link_libraries(test_meter PRIVATE valid_core)
add_test(NAME meter COMMAND test_meter)

add_executable(test_tone_frequency tests/test_tone_frequency.cpp)
target_link_libraries(test_tone_frequency PRIVATE valid_core)
add_test(NAME tone_frequency COMMAND test_tone_frequency)
add_executable(test_blits tests/test_blits.cpp)
target_link_libraries(test_blits PRIVATE valid_core)
add_test(NAME blits COMMAND test_blits)

add_executable(test_idents tests/test_idents.cpp)
target_link_libraries(test_idents PRIVATE valid_core)
add_test(NAME idents COMMAND test_idents)

# Glass / MatchBox QR: the notes' test vectors, build and parse, drawing
# and finding codes in pictures; and, when the capture logs are next to the
# repo (they hold real device IDs, so never in it), every logged code.
add_executable(test_qr tests/test_qr.cpp)
target_link_libraries(test_qr PRIVATE valid_qr)
add_test(NAME qr COMMAND test_qr)
set(VALID_QR_LOGS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../QR Reader/Readouts" CACHE PATH
    "QR Reader capture logs (QR Notes.md part 8)")
add_test(NAME qr_logs COMMAND test_qr --logs "${VALID_QR_LOGS_DIR}")
set_tests_properties(qr_logs PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_qr_beacon tests/test_qr_beacon.cpp)
target_link_libraries(test_qr_beacon PRIVATE valid_core valid_gen)
add_test(NAME qr_beacon COMMAND test_qr_beacon)

add_executable(test_st2110 tests/test_st2110.cpp)
target_link_libraries(test_st2110 PRIVATE valid_core)
add_test(NAME st2110 COMMAND test_st2110)

add_executable(test_utc tests/test_utc.cpp)
target_link_libraries(test_utc PRIVATE valid_utc)
# Alone: beside a test that keeps every core busy, Windows took over 200 ms to
# wake the test's time server.
add_test(NAME utc COMMAND test_utc)
set_tests_properties(utc PROPERTIES RUN_SERIAL TRUE)

add_executable(test_ptp tests/test_ptp.cpp)
target_link_libraries(test_ptp PRIVATE valid_utc)
add_test(NAME ptp COMMAND test_ptp)
set_tests_properties(ptp PROPERTIES RUN_SERIAL TRUE)   # times itself

add_executable(test_jpeg tests/test_jpeg.cpp)
target_link_libraries(test_jpeg PRIVATE valid_core)
add_test(NAME jpeg COMMAND test_jpeg)
