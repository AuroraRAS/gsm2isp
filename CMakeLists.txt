cmake_minimum_required(VERSION 3.16)

project(gsm2sip VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(RE REQUIRED IMPORTED_TARGET libre)
pkg_check_modules(BARESIP REQUIRED IMPORTED_TARGET libbaresip)
pkg_check_modules(MM REQUIRED IMPORTED_TARGET ModemManager)
pkg_check_modules(MMGLIB REQUIRED IMPORTED_TARGET mm-glib)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
pkg_check_modules(PULSE_SIMPLE REQUIRED IMPORTED_TARGET libpulse-simple)

add_library(gsm2sip_lib STATIC
    src/common/log.c
    src/common/log.h
    src/common/strutil.c
    src/common/strutil.h
    src/common/config.c
    src/common/config.h
    src/modem/modem.c
    src/modem/modem.h
    src/modem/modem_mm.c
    src/modem/modem_serial.c
    src/modem/sms_pdu.c
    src/modem/sms_pdu.h
    src/modem/modem_dummy.c
    src/audio/audio_dev.c
    src/audio/audio_dev.h
    src/audio/audio_pulse.c
    src/audio/audio_alsa.c
    src/audio/baresip_audrv.c
    src/audio/baresip_audrv.h
    src/audio/wav_reader.c
    src/audio/wav_reader.h
    src/sip/sip_registrar.c
    src/sip/sip_registrar.h
    src/sip/sip_ua.c
    src/sip/sip_ua.h
    src/bridge/bridge.c
    src/bridge/bridge.h
)

target_include_directories(gsm2sip_lib
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gsm2sip_lib
    PUBLIC
        PkgConfig::RE
        PkgConfig::BARESIP
        PkgConfig::MM
        PkgConfig::MMGLIB
        PkgConfig::GLIB
        PkgConfig::GIO
        PkgConfig::ALSA
        PkgConfig::PULSE
        PkgConfig::PULSE_SIMPLE
        Threads::Threads
        m
)

add_executable(gsm2sip
    src/main.c
)

target_link_libraries(gsm2sip PRIVATE gsm2sip_lib)

include(GNUInstallDirs)
set(GSM2SIP_DATA_DIR "${CMAKE_INSTALL_DATADIR}/gsm2sip")
file(RELATIVE_PATH GSM2SIP_DATA_FROM_BIN "${CMAKE_INSTALL_FULL_BINDIR}"
     "${CMAKE_INSTALL_FULL_DATADIR}/gsm2sip")
target_compile_definitions(gsm2sip_lib PRIVATE
    GSM2SIP_VOICE_INSTALL_PATH="${GSM2SIP_DATA_FROM_BIN}/voice.wav")
configure_file(tests/voice.wav tests/voice.wav COPYONLY)

enable_testing()

add_executable(test_unit
    tests/test_unit.c
)

target_link_libraries(test_unit PRIVATE gsm2sip_lib)

add_test(NAME unit_tests COMMAND test_unit)

install(TARGETS gsm2sip
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES tests/voice.wav DESTINATION ${GSM2SIP_DATA_DIR})
