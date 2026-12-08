if(GSM2SIP_HAVE_AUDIO_PULSE)
    pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET GLOBAL libpulse)
    pkg_check_modules(PULSE_SIMPLE REQUIRED IMPORTED_TARGET GLOBAL libpulse-simple)
endif()

if(GSM2SIP_HAVE_AUDIO_ALSA)
    pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET GLOBAL alsa)
endif()

if(GSM2SIP_HAVE_AUDIO_PCM)
    add_library(gsm2sip_audio_pcm STATIC
        audio_pcm.c
        audio_pcm.h
    )
    target_link_libraries(gsm2sip_audio_pcm
        PUBLIC
            gsm2sip_common
    )
endif()

if(GSM2SIP_HAVE_AUDIO_PULSE)
    add_library(gsm2sip_audio_pulse STATIC
        audio_pulse.c
    )
    target_link_libraries(gsm2sip_audio_pulse
        PRIVATE
            PkgConfig::PULSE
            PkgConfig::PULSE_SIMPLE
            gsm2sip_common
    )
endif()

if(GSM2SIP_HAVE_AUDIO_ALSA)
    add_library(gsm2sip_audio_alsa STATIC
        audio_alsa.c
    )
    target_link_libraries(gsm2sip_audio_alsa
        PRIVATE
            PkgConfig::ALSA
            gsm2sip_common
    )
endif()

if(GSM2SIP_HAVE_CUSTOM_AUDRV)
    add_library(gsm2sip_audio STATIC
        audio_dev.c
        audio_dev.h
    )
    target_link_libraries(gsm2sip_audio
        PUBLIC
            gsm2sip_common
            gsm2sip_audio_pcm
    )
    if(GSM2SIP_HAVE_AUDIO_PULSE)
        target_link_libraries(gsm2sip_audio PRIVATE gsm2sip_audio_pulse)
    endif()
    if(GSM2SIP_HAVE_AUDIO_ALSA)
        target_link_libraries(gsm2sip_audio PRIVATE gsm2sip_audio_alsa)
    endif()

    add_library(gsm2sip_audrv STATIC
        baresip_audrv.c
        baresip_audrv.h
        audio_pace.h
    )
    target_link_libraries(gsm2sip_audrv
        PRIVATE
            PkgConfig::RE
            PkgConfig::BARESIP
            Threads::Threads
            gsm2sip_audio
            gsm2sip_audio_pcm
            gsm2sip_common
    )
endif()

if(GSM2SIP_HAVE_AUDIO_DIAG)
    add_library(gsm2sip_audio_diag STATIC
        audio_diag.c
        audio_diag.h
    )
    target_link_libraries(gsm2sip_audio_diag
        PUBLIC
            gsm2sip_audio
        PRIVATE
            gsm2sip_audio_pcm
            gsm2sip_common
            m
    )
endif()

if(GSM2SIP_HAVE_DUMMY_VOICE)
    add_library(gsm2sip_wav STATIC
        wav_reader.c
        wav_reader.h
    )
    target_link_libraries(gsm2sip_wav
        PUBLIC
            gsm2sip_common
        PRIVATE
            m
    )

    add_library(gsm2sip_dummy_voice STATIC
        baresip_dummy_voice.c
        baresip_dummy_voice.h
        audio_pace.h
    )
    target_link_libraries(gsm2sip_dummy_voice
        PRIVATE
            PkgConfig::RE
            PkgConfig::BARESIP
            Threads::Threads
            gsm2sip_audio_pcm
            gsm2sip_wav
            gsm2sip_common
    )
    target_compile_definitions(gsm2sip_dummy_voice PRIVATE
        GSM2SIP_VOICE_INSTALL_PATH="${GSM2SIP_VOICE_INSTALL_PATH}"
    )
endif()
