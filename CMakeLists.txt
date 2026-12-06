cmake_minimum_required(VERSION 3.21)
include($ENV{XMOS_CMAKE_PATH}/xcommon.cmake)
project(ClearSoundDac)

if(CSD_CLOCK_600MHZ)
    set(APP_HW_TARGET ClearSoundDac_600MHz.xn)
else()
    set(APP_HW_TARGET ClearSoundDac.xn)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/../deps.cmake)
set(APP_PCA_ENABLE ON)
set(SW_USB_AUDIO_FLAGS ${EXTRA_BUILD_FLAGS} -fcomment-asm
                                            -Wall
                                            -O3
											-report
                                            -lquadflash
                                            -g
                                            -DUSB_TILE=tile[0]
                                            -DXUD_PRIORITY_HIGH=1
                                            -DADAT_TX_USE_SHARED_BUFF=1
                                            -DXUA_QUAD_SPI_FLASH=1
                                            -DUAC_FORCE_FEEDBACK=1
                                            -DDSD_CHANS_DAC=2
                                            -DNATIVE_DSD=1
                                            -DSCPI_USER_CONFIG=1)
if(NOT "${EXTRA_BUILD_FLAGS}" MATCHES "SPECIALTYCIRCUITS_RELEASE")
    list(APPEND SW_USB_AUDIO_FLAGS -fxscope -DXSCOPE -DDEBUG_PRINT_ENABLE=1)
endif()
file(READ "${CMAKE_CURRENT_LIST_DIR}/src/${APP_HW_TARGET}" _XN_CONTENT)
if(_XN_CONTENT MATCHES "<Node[^>]*SystemFrequency=\"600MHz\"")
    message(STATUS "ClearSoundDac clock: 600MHz (CSD_CLOCK_600MHZ=1, MAX_FREQ=192000, SRC disabled)")
    list(APPEND SW_USB_AUDIO_FLAGS -DCSD_CLOCK_600MHZ=1)
else()
    message(STATUS "ClearSoundDac clock: 800MHz (MAX_FREQ=384000, SRC enabled)")
endif()
                                            # -lotp3 DROPPED 2026-11-01: it was
                                            # linked only for csd_identity.xc's
                                            # OTP board-info reads. That module
                                            # is archived in archive_otp/ and
                                            # the unit serial now comes from the
                                            # QSPI die (4Bh), so nothing reads
                                            # OTP. Still no OTP write path
                                            # anywhere: OTP burns 0->1 once, and
                                            # provisioning stays on xburn on the
                                            # production line.
											
											
set(APP_COMPILER_FLAGS_2AMi2o2xxxxxd ${SW_USB_AUDIO_FLAGS})

include(${CMAKE_CURRENT_LIST_DIR}/configs_test.cmake)

set(APP_INCLUDES src src/core src/extensions)
set(XMOS_SANDBOX_DIR ${CMAKE_CURRENT_LIST_DIR}/../..)

# Stamp the build version on every configure. Our build entry configures
# before compiling, so the count only advances on a real build, and the
# header is what carries the version into the binary (IDN + boot banner).
execute_process(
    COMMAND ${CMAKE_CURRENT_LIST_DIR}/tools/gen_version.sh
            ${CMAKE_CURRENT_LIST_DIR}
    OUTPUT_VARIABLE CSD_BUILD_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
message(STATUS "ClearSoundDac firmware version: ${CSD_BUILD_VERSION}")

XMOS_REGISTER_APP()
