cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the ds_twr_responder module (UWB-369).
#
# Mirrors tests/twr_responder's unit_testing pattern: the module under test is
# compiled together with its real dependencies (dw1000_ranging.c, UWB-231;
# ds_twr_response_slot_map.h, UWB-370/UWB-384 -- header-only, no .c to add;
# uwb_track_codec.c, UWB-357/UWB-369; uwb_twr_codec.c, UWB-230 -- reused for
# uwb_ts_read40()/uwb_ts_write40()) against a mocked deca_driver, so
# assertions can inspect exactly which frames were built/scheduled without any
# real SPI/hardware.
#
# What is compiled:
#   ds_twr_responder.c      — the module under test (UWB-369, RESPONSE
#                              reply-delay schedule fixed by UWB-384)
#   dw1000_ranging.c         — dw1000_rx() / dw1000_tx_at() /
#                              dw1000_delayed_tx_time() (UWB-231), reused by
#                              ds_twr_responder.c
#   uwb_track_codec.c        — DS-TWR tracking frame codec, both tag and
#                              anchor sides (UWB-357/UWB-369); only the
#                              anchor-side functions are exercised via
#                              ds_twr_responder.c, but tag-side
#                              uwb_build_track_poll()/uwb_build_track_final()
#                              are also used directly by this suite's test
#                              fixtures (see test_ds_twr_responder.c)
#   uwb_twr_codec.c          — uwb_ts_read40()/uwb_ts_write40() (UWB-230),
#                              reused by uwb_track_codec.c
#   mock_deca_driver.c       — mocks the deca_driver API surface
#                              dw1000_ranging.c calls, with an RX queue (see
#                              src/mock_deca_driver.h) since a single
#                              ds_twr_responder_run_once() attempt can call
#                              dw1000_rx() up to twice.
#   mock_log.c               — stubs z_log_minimal_printk() (unit_testing
#                              defconfig enables CONFIG_LOG=y).
#   test_ds_twr_responder.c  — ztest assertions
#
# Note: deca_device.c is intentionally NOT compiled here (same rationale as
# tests/twr_responder / tests/dw1000_ranging): the mock replaces every
# deca_driver API function dw1000_ranging.c calls.
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/ds_twr_responder -v

project(test_ds_twr_responder)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)

target_sources(testbinary PRIVATE
    src/test_ds_twr_responder.c
    src/mock_deca_driver.c
    src/mock_log.c
    ${DW1000_DIR}/ds_twr_responder.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}/deca_driver        # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}                    # ds_twr_responder.h, dw1000_ranging.h,
                                      # ds_twr_response_slot_map.h,
                                      # uwb_track_codec.h, uwb_twr_codec.h,
                                      # uwb_frames.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src  # mock_deca_driver.h
)

# Inject the CONFIG_UWB_DS_TWR_RESPONDER_* / CONFIG_UWB_DS_TWR_RESPONSE_*
# compile-time constants ds_twr_responder.c reads (via Kconfig in a normal
# Zephyr build; directly here in unit tests -- the unit_testing platform's
# Kconfig root does not include the drivers/dw1000/Kconfig hierarchy, same
# rationale as tests/twr_responder/CMakeLists.txt /
# tests/dw1000_config/CMakeLists.txt). Values match drivers/dw1000/Kconfig's
# defaults (UWB-384).
target_compile_definitions(testbinary PRIVATE
    CONFIG_UWB_DS_TWR_RESPONDER_POLL_TIMEOUT_US=50000
    CONFIG_UWB_DS_TWR_RESPONDER_FINAL_TIMEOUT_US=10000
    CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU=127795200
    CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU=12779520
)
