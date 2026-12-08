if(GSM2SIP_ENABLE_DIAGNOSTICS)
    add_library(gsm2sip_diag STATIC
        diag.c
        diag.h
    )
    target_link_libraries(gsm2sip_diag
        PUBLIC
            gsm2sip_common
        PRIVATE
            gsm2sip_modem
    )
    if(GSM2SIP_HAVE_AUDIO_DIAG)
        target_link_libraries(gsm2sip_diag PRIVATE gsm2sip_audio_diag)
    endif()
endif()
