cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the uwb_track_codec DS-TWR tracking frame codec
# (UWB-357).
#
# Key differences from regular Zephyr app builds:
#   - 'project()' comes BEFORE 'find_package()'
#   - 'COMPONENTS unittest' selects the minimal, kernel-free build
#   - The build target is 'testbinary' (not 'app')
#   - No device tree, no real SPI/GPIO, no deca_driver
#
# What is compiled:
#   uwb_track_codec.c   — the module under test (UWB-357); pure byte
#                         manipulation over the uwb_frames.h TRACK_POLL/
#                         RESPONSE/FINAL structs, no hardware or deca_driver
#                         calls, so no mocks are needed.
#   uwb_twr_codec.c      — reused for its uwb_ts_read40()/uwb_ts_write40()
#                         40-bit timestamp helpers (UWB-230), which
#                         uwb_track_codec.c calls directly rather than
#                         duplicating.
#   test_track_codec.c   — ztest assertions
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/track_codec -v

project(test_track_codec)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)

target_sources(testbinary PRIVATE
    src/test_track_codec.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/uwb_twr_codec.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}                 # uwb_frames.h, uwb_track_codec.h, uwb_twr_codec.h
)
