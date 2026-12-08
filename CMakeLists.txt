cmake_minimum_required(VERSION 3.16)

project(gsm2sip VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# ---- Compile-time feature and backend trimming options ----
option(GSM2SIP_ENABLE_MODEM_MM        "Enable ModemManager D-Bus backend"              ON)
option(GSM2SIP_ENABLE_MODEM_SERIAL    "Enable direct AT serial port backend"           ON)
option(GSM2SIP_ENABLE_MODEM_DUMMY     "Enable dummy simulator modem backend"           ON)
option(GSM2SIP_ENABLE_AUDIO_PULSE     "Enable PulseAudio/PipeWire-PA audio backend"    ON)
option(GSM2SIP_ENABLE_AUDIO_ALSA      "Enable ALSA audio backend"                      ON)
option(GSM2SIP_ENABLE_AUDIO_PIPEWIRE  "Enable native PipeWire audio backend"           ON)
option(GSM2SIP_ENABLE_VOICE           "Enable voice call and DTMF bridging"            ON)
option(GSM2SIP_ENABLE_SMS             "Enable SMS forwarding"                          ON)
option(GSM2SIP_ENABLE_SIP_REGISTRAR   "Enable built-in local UDP SIP registrar"        ON)
option(GSM2SIP_ENABLE_CALLER_ID_REFRESH "Enable mid-dialog SIP caller ID refresh"      ON)
option(GSM2SIP_ENABLE_DIAGNOSTICS     "Enable --list-audio/--test-audio/--probe-modem" ON)

if(NOT GSM2SIP_ENABLE_VOICE AND NOT GSM2SIP_ENABLE_SMS)
    message(FATAL_ERROR "At least one of GSM2SIP_ENABLE_VOICE or GSM2SIP_ENABLE_SMS must be ON")
endif()

if(NOT GSM2SIP_ENABLE_MODEM_MM AND NOT GSM2SIP_ENABLE_MODEM_SERIAL AND NOT GSM2SIP_ENABLE_MODEM_DUMMY)
    message(FATAL_ERROR "At least one modem backend (GSM2SIP_ENABLE_MODEM_MM, GSM2SIP_ENABLE_MODEM_SERIAL, or GSM2SIP_ENABLE_MODEM_DUMMY) must be ON")
endif()

if(GSM2SIP_ENABLE_VOICE AND
   NOT GSM2SIP_ENABLE_AUDIO_PULSE AND NOT GSM2SIP_ENABLE_AUDIO_ALSA AND NOT GSM2SIP_ENABLE_AUDIO_PIPEWIRE)
    message(FATAL_ERROR "GSM2SIP_ENABLE_VOICE requires at least one audio backend (GSM2SIP_ENABLE_AUDIO_PULSE, GSM2SIP_ENABLE_AUDIO_ALSA, or GSM2SIP_ENABLE_AUDIO_PIPEWIRE) to be ON")
endif()

# ---- Derived feature flags ----
if(GSM2SIP_ENABLE_MODEM_MM OR GSM2SIP_ENABLE_MODEM_SERIAL)
    set(GSM2SIP_HAVE_MODEM_AUTO ON)
else()
    set(GSM2SIP_HAVE_MODEM_AUTO OFF)
endif()

if(GSM2SIP_ENABLE_VOICE AND GSM2SIP_ENABLE_AUDIO_PULSE)
    set(GSM2SIP_HAVE_AUDIO_PULSE ON)
else()
    set(GSM2SIP_HAVE_AUDIO_PULSE OFF)
endif()

if(GSM2SIP_ENABLE_VOICE AND GSM2SIP_ENABLE_AUDIO_ALSA)
    set(GSM2SIP_HAVE_AUDIO_ALSA ON)
else()
    set(GSM2SIP_HAVE_AUDIO_ALSA OFF)
endif()

if(GSM2SIP_ENABLE_VOICE AND GSM2SIP_ENABLE_AUDIO_PIPEWIRE)
    set(GSM2SIP_HAVE_AUDIO_PIPEWIRE ON)
else()
    set(GSM2SIP_HAVE_AUDIO_PIPEWIRE OFF)
endif()

if(GSM2SIP_HAVE_AUDIO_PULSE OR GSM2SIP_HAVE_AUDIO_ALSA)
    set(GSM2SIP_HAVE_CUSTOM_AUDRV ON)
else()
    set(GSM2SIP_HAVE_CUSTOM_AUDRV OFF)
endif()

if(GSM2SIP_ENABLE_VOICE AND GSM2SIP_ENABLE_MODEM_DUMMY)
    set(GSM2SIP_HAVE_DUMMY_VOICE ON)
else()
    set(GSM2SIP_HAVE_DUMMY_VOICE OFF)
endif()

if(GSM2SIP_HAVE_CUSTOM_AUDRV OR GSM2SIP_HAVE_DUMMY_VOICE)
    set(GSM2SIP_HAVE_AUDIO_PCM ON)
else()
    set(GSM2SIP_HAVE_AUDIO_PCM OFF)
endif()

if(GSM2SIP_ENABLE_DIAGNOSTICS AND GSM2SIP_HAVE_CUSTOM_AUDRV)
    set(GSM2SIP_HAVE_AUDIO_DIAG ON)
else()
    set(GSM2SIP_HAVE_AUDIO_DIAG OFF)
endif()

if(GSM2SIP_ENABLE_VOICE AND GSM2SIP_ENABLE_CALLER_ID_REFRESH)
    set(GSM2SIP_HAVE_CALLER_ID_REFRESH ON)
else()
    set(GSM2SIP_HAVE_CALLER_ID_REFRESH OFF)
endif()

configure_file(
    src/common/build_config.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/common/build_config.h
    @ONLY
)

message(STATUS "gsm2sip configuration:")
message(STATUS "  Features    : voice=${GSM2SIP_ENABLE_VOICE} sms=${GSM2SIP_ENABLE_SMS} registrar=${GSM2SIP_ENABLE_SIP_REGISTRAR} caller_id_refresh=${GSM2SIP_HAVE_CALLER_ID_REFRESH} diagnostics=${GSM2SIP_ENABLE_DIAGNOSTICS}")
message(STATUS "  Modems      : mm=${GSM2SIP_ENABLE_MODEM_MM} serial=${GSM2SIP_ENABLE_MODEM_SERIAL} dummy=${GSM2SIP_ENABLE_MODEM_DUMMY}")
message(STATUS "  Audio       : pulse=${GSM2SIP_HAVE_AUDIO_PULSE} alsa=${GSM2SIP_HAVE_AUDIO_ALSA} pipewire=${GSM2SIP_HAVE_AUDIO_PIPEWIRE}")

# ---- Core dependencies ----
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(RE REQUIRED IMPORTED_TARGET libre)
pkg_check_modules(BARESIP REQUIRED IMPORTED_TARGET libbaresip)

include(GNUInstallDirs)
set(GSM2SIP_DATA_DIR "${CMAKE_INSTALL_DATADIR}/gsm2sip")
file(RELATIVE_PATH GSM2SIP_DATA_FROM_BIN "${CMAKE_INSTALL_FULL_BINDIR}"
     "${CMAKE_INSTALL_FULL_DATADIR}/gsm2sip")
set(GSM2SIP_VOICE_INSTALL_PATH "${GSM2SIP_DATA_FROM_BIN}/voice.wav")

# ---- Modular subdirectories ----
add_subdirectory(src/common)
add_subdirectory(src/audio)
add_subdirectory(src/modem)
add_subdirectory(src/sip)
add_subdirectory(src/bridge)
if(GSM2SIP_ENABLE_DIAGNOSTICS)
    add_subdirectory(src/diag)
endif()

# ---- Main executable ----
add_executable(gsm2sip
    src/main.c
)

target_link_libraries(gsm2sip
    PRIVATE
        gsm2sip_common
        gsm2sip_modem
        gsm2sip_sip
        gsm2sip_bridge
        PkgConfig::RE
)

if(GSM2SIP_ENABLE_DIAGNOSTICS)
    target_link_libraries(gsm2sip PRIVATE gsm2sip_diag)
endif()

if(GSM2SIP_HAVE_DUMMY_VOICE)
    configure_file(tests/voice.wav tests/voice.wav COPYONLY)
    install(FILES tests/voice.wav DESTINATION ${GSM2SIP_DATA_DIR})
endif()

# ---- Unit tests ----
enable_testing()

add_executable(test_unit
    tests/test_unit.c
)

target_link_libraries(test_unit
    PRIVATE
        gsm2sip_common
        m
)

if(GSM2SIP_HAVE_AUDIO_PCM)
    target_link_libraries(test_unit PRIVATE gsm2sip_audio_pcm)
endif()
if(GSM2SIP_HAVE_AUDIO_DIAG)
    target_link_libraries(test_unit PRIVATE gsm2sip_audio_diag)
endif()
if(GSM2SIP_HAVE_DUMMY_VOICE)
    target_link_libraries(test_unit PRIVATE gsm2sip_wav)
endif()
if(GSM2SIP_ENABLE_MODEM_SERIAL AND GSM2SIP_ENABLE_SMS)
    target_link_libraries(test_unit PRIVATE gsm2sip_modem_serial)
endif()

add_test(NAME unit_tests COMMAND test_unit)

install(TARGETS gsm2sip
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
