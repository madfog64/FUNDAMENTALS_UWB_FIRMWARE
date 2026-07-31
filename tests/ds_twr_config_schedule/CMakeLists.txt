cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for ds_twr_config_schedule (UWB-386) -- the
# single-source seam converting a decoded anchor-link CONFIG payload into a
# ds_twr_round_schedule_t, shared by the DS-TWR coordinator's beacon cadence
# and every DS-TWR responder's RESPONSE reply-delay schedule
# (anchor_firmware/src/main.c).
#
# Pure arithmetic over an already-decoded anchor_link_config_t (no
# deca_driver, no radio, no anchor-link frame decode) -- no mocks needed.
#
# What is compiled:
#   ds_twr_config_schedule.c   -- the module under test (UWB-386)
#   ds_twr_round_schedule.c    -- ds_twr_round_schedule_create() (UWB-370)
#   test_ds_twr_config_schedule.c -- ztest assertions
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/ds_twr_config_schedule -v

project(test_ds_twr_config_schedule)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)
set(ANCHOR_FW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../anchor_firmware/src)

target_sources(testbinary PRIVATE
    src/test_ds_twr_config_schedule.c
    ${ANCHOR_FW_DIR}/ds_twr_config_schedule.c
    ${DW1000_DIR}/ds_twr_round_schedule.c
)

target_include_directories(testbinary PRIVATE
    ${ANCHOR_FW_DIR}    # anchor_link.h, anchor_link_codec.h, ds_twr_config_schedule.h
    ${DW1000_DIR}        # ds_twr_round_schedule.h, ds_twr_response_slot_map.h
)
