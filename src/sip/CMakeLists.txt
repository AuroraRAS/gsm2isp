if(GSM2SIP_ENABLE_SIP_REGISTRAR)
    add_library(gsm2sip_sip_registrar STATIC
        sip_registrar.c
        sip_registrar.h
    )
    target_link_libraries(gsm2sip_sip_registrar
        PRIVATE
            PkgConfig::RE
            gsm2sip_common
    )
endif()

set(SIP_SRCS
    sip_ua.c
    sip_ua.h
    sip_internal.h
)

if(GSM2SIP_ENABLE_SMS)
    list(APPEND SIP_SRCS sip_sms.c)
endif()

if(GSM2SIP_HAVE_CALLER_ID_REFRESH)
    list(APPEND SIP_SRCS sip_caller_id.c sip_caller_id.h)
endif()

add_library(gsm2sip_sip STATIC ${SIP_SRCS})

target_link_libraries(gsm2sip_sip
    PUBLIC
        gsm2sip_common
    PRIVATE
        PkgConfig::RE
        PkgConfig::BARESIP
)

if(GSM2SIP_HAVE_CUSTOM_AUDRV)
    target_link_libraries(gsm2sip_sip PRIVATE gsm2sip_audrv)
endif()

if(GSM2SIP_HAVE_DUMMY_VOICE)
    target_link_libraries(gsm2sip_sip PRIVATE gsm2sip_dummy_voice)
endif()

if(GSM2SIP_ENABLE_SIP_REGISTRAR)
    target_link_libraries(gsm2sip_sip PRIVATE gsm2sip_sip_registrar)
endif()
