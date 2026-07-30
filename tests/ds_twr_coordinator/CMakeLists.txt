cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the ds_twr_coordinator module (UWB-370).
#
# Mirrors tests/twr_initiator's unit_testing pattern: the module under test
# is compiled together with its real dependencies (dw1000_ranging.c,
# UWB-231; uwb_twr_codec.c, UWB-230, reused for its uwb_ts_write40() 40-bit
# timestamp helper) against a mocked deca_driver plus an injected now_get
# test double, so assertions can inspect exactly what was scheduled/sent
# without any real SPI/hardware.
#
# What is compiled:
#   ds_twr_coordinator.c       — the module under test (UWB-370)
#   dw1000_ranging.c            — dw1000_tx_at() / dw1000_delayed_tx_time()
#                                (UWB-231), reused (not reimplemented) by
#                                ds_twr_coordinator.c
#   uwb_twr_codec.c             — uwb_ts_write40() 40-bit timestamp helper
#                                (UWB-230), reused for the beacon's
#                                master_tx_ts field
#   mock_deca_driver.c          — mocks the deca_driver API surface
#                                dw1000_ranging.c calls (copied from
#                                tests/dw1000_ranging -- see
#                                src/mock_deca_driver.h's header comment)
#   mock_log.c                  — stubs z_log_minimal_printk() (copied from
#                                tests/dw1000_ranging, same rationale)
#   test_ds_twr_coordinator.c   — ztest assertions
#
# Note: deca_device.c is intentionally NOT compiled here (same rationale as
# tests/twr_initiator / tests/twr_responder / tests/dw1000_ranging): the
# mock replaces every deca_driver API function dw1000_ranging.c calls.
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/ds_twr_coordinator -v

project(test_ds_twr_coordinator)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)
set(ANCHOR_FW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../anchor_firmware/src)

target_sources(testbinary PRIVATE
    src/test_ds_twr_coordinator.c
    src/mock_deca_driver.c
    src/mock_log.c
    ${ANCHOR_FW_DIR}/ds_twr_coordinator.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}/deca_driver        # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}                     # dw1000_ranging.h, uwb_twr_codec.h, uwb_frames.h
    ${ANCHOR_FW_DIR}                  # ds_twr_coordinator.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src   # mock_deca_driver.h
)
