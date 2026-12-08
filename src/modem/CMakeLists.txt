if(GSM2SIP_ENABLE_MODEM_MM)
    pkg_check_modules(MM REQUIRED IMPORTED_TARGET GLOBAL ModemManager)
    pkg_check_modules(MMGLIB REQUIRED IMPORTED_TARGET GLOBAL mm-glib)
    pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET GLOBAL glib-2.0)
    pkg_check_modules(GIO REQUIRED IMPORTED_TARGET GLOBAL gio-2.0)

    add_library(gsm2sip_modem_mm STATIC
        modem_mm.c
    )
    target_link_libraries(gsm2sip_modem_mm
        PRIVATE
            PkgConfig::MM
            PkgConfig::MMGLIB
            PkgConfig::GLIB
            PkgConfig::GIO
            Threads::Threads
            gsm2sip_common
    )
endif()

if(GSM2SIP_ENABLE_MODEM_SERIAL)
    set(MODEM_SERIAL_SRCS modem_serial.c)
    if(GSM2SIP_ENABLE_SMS)
        list(APPEND MODEM_SERIAL_SRCS sms_pdu.c sms_pdu.h)
    endif()
    add_library(gsm2sip_modem_serial STATIC ${MODEM_SERIAL_SRCS})
    target_link_libraries(gsm2sip_modem_serial
        PRIVATE
            Threads::Threads
            gsm2sip_common
    )
endif()

if(GSM2SIP_ENABLE_MODEM_DUMMY)
    add_library(gsm2sip_modem_dummy STATIC
        modem_dummy.c
    )
    target_link_libraries(gsm2sip_modem_dummy
        PRIVATE
            PkgConfig::RE
            gsm2sip_common
    )
endif()

add_library(gsm2sip_modem STATIC
    modem.c
    modem.h
)

target_link_libraries(gsm2sip_modem
    PUBLIC
        gsm2sip_common
)

if(GSM2SIP_ENABLE_MODEM_MM)
    target_link_libraries(gsm2sip_modem PRIVATE gsm2sip_modem_mm)
endif()
if(GSM2SIP_ENABLE_MODEM_SERIAL)
    target_link_libraries(gsm2sip_modem PRIVATE gsm2sip_modem_serial)
endif()
if(GSM2SIP_ENABLE_MODEM_DUMMY)
    target_link_libraries(gsm2sip_modem PRIVATE gsm2sip_modem_dummy)
endif()
