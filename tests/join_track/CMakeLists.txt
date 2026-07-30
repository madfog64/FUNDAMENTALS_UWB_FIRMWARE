cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the join -> Phase-2 mode dispatch orchestration
# seam (TDoA blinker / DS-TWR initiator) (UWB-263 / UWB-363).
#
# Mirrors tests/join's and tests/tracking's unit_testing pattern: a mocked
# deca_driver so assertions can inspect the exact register/API arguments the
# composed dw1000_sync_rx() / dw1000_rx() / dw1000_tx_at() calls drive,
# without any real SPI/hardware. A single uwb_join_track_step() call forwards
# to exactly one of uwb_join_step(), uwb_tracking_run_cycle(), or
# twr_initiator_run_round() -- the TDOA branch drives at most one RX-family
# call and one TX call (single-shot mock state suffices, as before); the
# DS_TWR branch's twr_initiator_run_round() always makes exactly two TX calls
# (TRACK_POLL, TRACK_FINAL) -- this suite's mock_deca_driver.c makes
# dwt_starttx() latch SYS_STATUS_TXFRS on success (see its own doc comment)
# so a test does not need to hand-arm sys_status between the two, and this
# suite's DS_TWR tests use expected_anchor_count = 0 to avoid needing the
# RX-queue machinery tests/twr_initiator/ needs (no RX call happens at all
# with 0 expected anchors) -- exhaustive DS-TWR round coverage (response
# collection, timeouts, etc.) already lives in tests/twr_initiator/, this
# suite only needs to prove the DISPATCH reaches it.
#
# What is compiled:
#   uwb_join_track.c        — the module under test (UWB-263 / UWB-363)
#   uwb_join.c               — tag-side Aloha join state machine (UWB-261),
#                              reused (not reimplemented)
#   uwb_join_codec.c         — Aloha join frame build/parse codec (UWB-259),
#                              plus uwb_positioning_mode_t (UWB-363)
#   uwb_tracking.c           — tag-side per-cycle TDoA tracking loop (UWB-252),
#                              reused (not reimplemented)
#   twr_initiator.c          — DS-TWR tracking initiator (UWB-357), reused
#                              (not reimplemented)
#   uwb_track_codec.c        — DS-TWR tracking frame build/parse (UWB-357),
#                              reused by twr_initiator.c
#   uwb_twr_codec.c           — uwb_ts_read40()/uwb_ts_write40() 40-bit
#                              timestamp helpers (UWB-230), called by
#                              uwb_track_codec.c
#   dw1000_sync.c            — tag-side SYNC RX + validate/parse (UWB-242)
#   dw1000_ranging.c         — dw1000_rx() / dw1000_tx_at() / delayed-TX time
#                              helpers (UWB-231)
#   uwb_cycle_ref.c          — tag-side maintained cycle reference (UWB-243)
#   uwb_slot_timing.c        — TDMA slot-timing computation (UWB-251)
#   uwb_blink_codec.c        — TDoA tag-blink frame build/parse codec (UWB-250)
#   mock_deca_driver.c       — mocks the deca_driver API surface (originally
#                              copied from tests/tracking/ / tests/join/;
#                              dwt_starttx() extended for UWB-363 -- see its
#                              own doc comment)
#   mock_log.c               — stubs z_log_minimal_printk()
#   test_join_track.c        — ztest assertions
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/join_track -v

project(test_join_track)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)

target_sources(testbinary PRIVATE
    src/test_join_track.c
    src/mock_deca_driver.c
    src/mock_log.c
    ${DW1000_DIR}/uwb_join_track.c
    ${DW1000_DIR}/uwb_join.c
    ${DW1000_DIR}/uwb_join_codec.c
    ${DW1000_DIR}/uwb_tracking.c
    ${DW1000_DIR}/twr_initiator.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
    ${DW1000_DIR}/dw1000_sync.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_cycle_ref.c
    ${DW1000_DIR}/uwb_slot_timing.c
    ${DW1000_DIR}/uwb_blink_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}/deca_driver        # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}                    # uwb_join_track.h, uwb_join.h, uwb_tracking.h, etc.
    ${CMAKE_CURRENT_SOURCE_DIR}/src  # mock_deca_driver.h
)

# CONFIG_UWB_SYNC_MAX_MISSED is injected as a compile-time constant rather
# than via Kconfig, because the unit_testing platform's Kconfig root does not
# include the drivers/dw1000/Kconfig hierarchy (same rationale as
# tests/tracking's identical injection -- uwb_cycle_ref.c reads it). Value
# matches the Kconfig default in drivers/dw1000/Kconfig.
target_compile_definitions(testbinary PRIVATE
    CONFIG_UWB_SYNC_MAX_MISSED=3
)
