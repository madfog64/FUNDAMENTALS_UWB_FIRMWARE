cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the twr_initiator module (UWB-357).
#
# Mirrors tests/twr_responder's unit_testing pattern: the module under test is
# compiled together with its real dependencies (dw1000_ranging.c, UWB-231;
# uwb_track_codec.c, UWB-357; uwb_twr_codec.c, UWB-230, reused for its 40-bit
# timestamp helpers) against a mocked deca_driver, so assertions can inspect
# exactly which frames were built/scheduled without any real SPI/hardware.
#
# What is compiled:
#   twr_initiator.c          — the module under test (UWB-357)
#   dw1000_ranging.c          — dw1000_rx() / dw1000_tx_at() /
#                               dw1000_delayed_tx_time() (UWB-231), reused
#                               (not reimplemented) by twr_initiator.c
#   uwb_track_codec.c         — DS-TWR tracking frame build/parse (UWB-357),
#                               reused by twr_initiator.c
#   uwb_twr_codec.c            — uwb_ts_read40()/uwb_ts_write40() 40-bit
#                               timestamp helpers (UWB-230), called directly
#                               by uwb_track_codec.c
#   mock_deca_driver.c         — mocks the deca_driver API surface
#                               dw1000_ranging.c calls, extended with BOTH an
#                               RX queue (a round can call dw1000_rx() up to
#                               cfg->expected_anchor_count times) and a TX
#                               queue (a round always calls dw1000_tx_at()
#                               twice -- TRACK_POLL then TRACK_FINAL) — see
#                               src/mock_deca_driver.h.
#   mock_log.c                 — stubs z_log_minimal_printk() (same rationale
#                               as tests/twr_responder/src/mock_log.c): the
#                               unit_testing defconfig enables CONFIG_LOG=y,
#                               so LOG_*() calls in dw1000_ranging.c and
#                               twr_initiator.c need this symbol at link time.
#   test_twr_initiator.c       — ztest assertions
#
# Note: deca_device.c is intentionally NOT compiled here (same rationale as
# tests/twr_responder / tests/dw1000_ranging / tests/dw1000_sync): the mock
# replaces every deca_driver API function dw1000_ranging.c calls.
#
# No CONFIG_UWB_TRACK_INITIATOR_* compile definitions are injected here (cf.
# tests/twr_responder's CONFIG_UWB_TWR_*): unlike twr_responder.c,
# twr_initiator.c takes ALL of its timing/count knobs (now_get,
# poll_tx_margin_dtu, final_delay_dtu, response_timeout_us,
# expected_anchor_count) via the caller-injected twr_initiator_config_t
# struct, not Kconfig -- exactly the same seam-injection design as
# uwb_join.c/uwb_join_config_t (see twr_initiator.h's "Injected seam" note).
# Tests construct a twr_initiator_config_t directly in C.
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/twr_initiator -v

project(test_twr_initiator)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)

target_sources(testbinary PRIVATE
    src/test_twr_initiator.c
    src/mock_deca_driver.c
    src/mock_log.c
    ${DW1000_DIR}/twr_initiator.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}/deca_driver        # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}                    # twr_initiator.h, dw1000_ranging.h, uwb_track_codec.h, uwb_twr_codec.h, uwb_frames.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src  # mock_deca_driver.h
)
