cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the ds_twr_calibration module (UWB-381).
#
# Mirrors tests/ds_twr_coordinator's unit_testing pattern: the module under
# test is compiled together with its real dependencies against a mocked
# deca_driver plus an injected now_get test double, so assertions can inspect
# exactly what was scheduled/sent/computed without any real SPI/hardware.
#
# What is compiled:
#   ds_twr_calibration.c    — the module under test (UWB-381)
#   ds_twr_responder.c       — DS-TWR tracking responder state machine
#                              (UWB-369, RESPONSE reply-delay schedule fixed
#                              by UWB-384), REUSED verbatim for this module's
#                              responder half (peer-anchor / reference-tag
#                              POLL response) and for ds_twr_range_mm().
#   twr_initiator.c           — DS-TWR tracking initiator (UWB-357), REUSED
#                              verbatim for this module's anchor-as-initiator
#                              half (see ds_twr_calibration.h's "Reuse, not
#                              reimplementation" section).
#   dw1000_ranging.c           — dw1000_rx() / dw1000_tx_at() /
#                              dw1000_delayed_tx_time() (UWB-231), reused by
#                              both of the above.
#   ds_twr_response_slot_map.h — DS-TWR response sub-slot reply-delay formula
#                              (UWB-370/UWB-384) -- header-only, no .c to add;
#                              reused by ds_twr_responder.c AND directly by
#                              this suite's test fixtures (expected_response_t3()
#                              helper) to compute the expected RESPONSE T3.
#   uwb_track_codec.c          — DS-TWR tracking frame codec, both tag and
#                              anchor sides (UWB-357/UWB-369) -- this suite's
#                              test fixtures also call the tag-side builders
#                              directly to construct peer/reference-tag frames.
#   uwb_twr_codec.c            — uwb_ts_read40()/uwb_ts_write40() (UWB-230).
#   anchor_link_codec.c        — ANCHOR_LINK_MSG_REPORT_DS_TWR encode (UWB-368),
#                              exercised by the CONFIG.phase == CALIBRATION ->
#                              initiate/respond -> REPORT_DS_TWR round-trip
#                              test (UWB-381 acceptance criterion).
#   mock_deca_driver.c         — mocks the deca_driver API surface, with BOTH
#                              an RX queue and a TX queue (copied from
#                              tests/twr_initiator/src/mock_deca_driver.{c,h}
#                              -- a superset of tests/ds_twr_responder's
#                              single-shot TX mock, needed because this
#                              module's initiator half transmits TWO frames
#                              per round like twr_initiator.c does).
#   mock_log.c                 — stubs z_log_minimal_printk() (unit_testing
#                              defconfig enables CONFIG_LOG=y).
#   test_ds_twr_calibration.c  — ztest assertions
#
# Note: deca_device.c is intentionally NOT compiled here (same rationale as
# tests/ds_twr_responder / tests/twr_initiator / tests/ds_twr_coordinator):
# the mock replaces every deca_driver API function dw1000_ranging.c calls.
#
# CONFIG_UWB_DS_TWR_RESPONDER_* / CONFIG_UWB_DS_TWR_RESPONSE_* compile
# definitions are injected below (same rationale, same values, as
# tests/ds_twr_responder/CMakeLists.txt, UWB-384) since ds_twr_responder.c
# reads them via Kconfig in a normal build. No CONFIG_UWB_DS_TWR_CALIBRATION_*
# definitions are needed -- ds_twr_calibration.c takes its initiator timing/
# count knobs via the caller-injected ds_twr_calibration_config_t::initiator
# struct (twr_initiator_config_t), not Kconfig, same injected-seam design as
# twr_initiator.c itself (see tests/twr_initiator/CMakeLists.txt's identical
# note).
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/ds_twr_calibration -v

project(test_ds_twr_calibration)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)
set(ANCHOR_FW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../anchor_firmware/src)

target_sources(testbinary PRIVATE
    src/test_ds_twr_calibration.c
    src/mock_deca_driver.c
    src/mock_log.c
    ${ANCHOR_FW_DIR}/ds_twr_calibration.c
    ${ANCHOR_FW_DIR}/anchor_link_codec.c
    ${DW1000_DIR}/ds_twr_responder.c
    ${DW1000_DIR}/twr_initiator.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}/deca_driver        # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}                    # ds_twr_responder.h, twr_initiator.h,
                                      # dw1000_ranging.h,
                                      # ds_twr_response_slot_map.h,
                                      # uwb_track_codec.h, uwb_twr_codec.h,
                                      # uwb_frames.h
    ${ANCHOR_FW_DIR}                  # ds_twr_calibration.h, anchor_link.h,
                                      # anchor_link_codec.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src  # mock_deca_driver.h
)

# Values match drivers/dw1000/Kconfig's defaults (UWB-384), same as
# tests/ds_twr_responder/CMakeLists.txt.
target_compile_definitions(testbinary PRIVATE
    CONFIG_UWB_DS_TWR_RESPONDER_POLL_TIMEOUT_US=50000
    CONFIG_UWB_DS_TWR_RESPONDER_FINAL_TIMEOUT_US=10000
    CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU=127795200
    CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU=12779520
)
