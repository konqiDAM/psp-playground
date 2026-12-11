add_executable(psp_gps
    main.c
    gps.c
    ../src/font.c
)

target_include_directories(psp_gps PRIVATE . ../src)

target_link_libraries(psp_gps PRIVATE
    pspdebug
    pspdisplay
    pspge
    pspgu
    pspctrl
    pspkernel
    psppower
    pspusb
    pspusbgps
    psputility
    m
)

# Screenshot-only build: PPSSPP's HLE always reports a working GPS receiver,
# so the NO GPS screen cannot occur there naturally. Never ship this build.
option(GPS_SCREENSHOT_NO_RECEIVER "Force the NO GPS screen for screenshots" OFF)
if(GPS_SCREENSHOT_NO_RECEIVER)
    target_compile_definitions(psp_gps PRIVATE GPS_SCREENSHOT_NO_RECEIVER=1)
endif()

create_pbp_file(
    TARGET psp_gps
    ICON_PATH ${CMAKE_SOURCE_DIR}/assets/icon_gps.png
    BACKGROUND_PATH NULL
    PREVIEW_PATH NULL
    TITLE "GPS Info"
    VERSION 01.00
    MEMSIZE ${PSP_MEMSIZE}
)
