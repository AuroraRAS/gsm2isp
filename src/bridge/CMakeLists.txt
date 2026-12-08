add_library(gsm2sip_bridge STATIC
    bridge.c
    bridge.h
)

target_link_libraries(gsm2sip_bridge
    PUBLIC
        gsm2sip_common
        gsm2sip_modem
        gsm2sip_sip
    PRIVATE
        PkgConfig::RE
        Threads::Threads
)
