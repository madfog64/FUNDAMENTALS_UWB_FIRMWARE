cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the anchor_link_codec Pi<->nRF frame codec
# (UWB-368, ADR-049).
#
# Mirrors tests/twr_codec's unit_testing pattern: the module under test is
# pure byte manipulation (no deca_driver, no SPI, no Zephyr UART/USB), so no
# mocks are needed.
#
# What is compiled:
#   anchor_link_codec.c   -- the module under test (UWB-368)
#   uwb_twr_codec.c        -- reused for uwb_ts_write40()/uwb_ts_read40()
#                             (the anchor-link REPORT_TDOA payload's 40-bit
#                             DW1000 RX timestamp uses the same LE40 wire
#                             representation as contracts/uwb/uwb_frames.h)
#   test_anchor_link_codec.c -- ztest assertions, incl. golden-byte fixtures
#                             generated via contracts/anchor-link/validate.py
#                             (see that file's header comment for the exact
#                             invocation)
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/anchor_link_codec -v

project(test_anchor_link_codec)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)
set(ANCHOR_FW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../anchor_firmware/src)

target_sources(testbinary PRIVATE
    src/test_anchor_link_codec.c
    ${ANCHOR_FW_DIR}/anchor_link_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${ANCHOR_FW_DIR}    # anchor_link.h, anchor_link_codec.h
    ${DW1000_DIR}        # uwb_twr_codec.h, uwb_frames.h
)
