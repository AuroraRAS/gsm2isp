add_library(gsm2sip_common STATIC
    log.c
    log.h
    strutil.c
    strutil.h
    config.c
    config.h
    ${PROJECT_BINARY_DIR}/generated/common/build_config.h
)

target_include_directories(gsm2sip_common
    PUBLIC
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_BINARY_DIR}/generated
)

target_link_libraries(gsm2sip_common
    PRIVATE
        Threads::Threads
)
