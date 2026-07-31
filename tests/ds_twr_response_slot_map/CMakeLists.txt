cmake_minimum_required(VERSION 3.20.0)

# Zephyr unit test build for the ds_twr_response_slot_map module (UWB-370,
# ported from FUNDAMENTALS_ANCHOR's UWB-359).
#
# Header-only module (see ds_twr_response_slot_map.h's own doc comment for
# why) -- no .c file to compile and no mocks needed: no deca_driver, no
# radio, no Zephyr subsystem beyond ztest itself.
#
# What is compiled:
#   test_ds_twr_response_slot_map.c  — ztest assertions, ported from
#                                       FUNDAMENTALS_ANCHOR's
#                                       tests/test_ds_twr_response_slot_map.cpp
#
# Platform: unit_testing  (native host executable, no emulation)
# Run:  west twister -p unit_testing -T tests/ds_twr_response_slot_map -v

project(test_ds_twr_response_slot_map)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/dw1000)

target_sources(testbinary PRIVATE
    src/test_ds_twr_response_slot_map.c
)

target_include_directories(testbinary PRIVATE
    ${DW1000_DIR}   # ds_twr_response_slot_map.h
)
