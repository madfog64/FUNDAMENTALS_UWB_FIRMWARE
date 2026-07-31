cmake_minimum_required(VERSION 3.20.0)

# *** NOTE -- Why we do NOT use add_subdirectory() here ***
#
# See samples/dw1000_config/CMakeLists.txt for the full rationale: this app
# lives one level below the repo root (like every samples/<x> app), so
# zephyr_library() inside drivers/dw1000/CMakeLists.txt would be compiled
# but never linked if pulled in via add_subdirectory(../../drivers/dw1000).
# Instead, compile the driver sources directly into the 'app' target, same
# as every samples/<x> app in this repo -- this is what "reusing the shared
# drivers/dw1000/" (UWB-368 scope) means in practice: the exact same .c
# files, compiled from their one shared location, not a second copy.
#
# What this pulls in from drivers/dw1000/ (per UWB-368/369/ADR-049 scope):
#   deca_driver/            vendored Decawave register/device API
#   port/deca_port.c         Zephyr SPI + GPIO port (strong defs)
#   dw1000_config.c          PHY bring-up + antenna-delay set/get (CONFIG applies this)
#   dw1000_ranging.c         RX-with-timestamp + scheduled TX primitives --
#                            used by ds_twr_coordinator.c (UWB-370, schedule
#                            beacon TX) and ds_twr_responder.c (UWB-369).
#   uwb_twr_codec.c          uwb_ts_write40()/uwb_ts_read40() -- reused by
#                            anchor_link_codec.c (REPORT_TDOA rx_ts),
#                            ds_twr_coordinator.c (beacon master_tx_ts), and
#                            uwb_track_codec.c (DS-TWR tracking timestamps).
#   uwb_slot_timing.c        TDMA slot-timing; uwb_slot_tx_time() schedules
#                            ds_twr_responder.c's RESPONSE in this anchor's
#                            CONFIG-provisioned sub-slot (UWB-369).
#   uwb_track_codec.c        DS-TWR tracking frame build/parse codec (tag +
#                            anchor sides, UWB-357/UWB-369) -- only the
#                            anchor-side parse/build functions are called here.
#   ds_twr_responder.c       DS-TWR tracking responder state machine, anchor
#                            side (UWB-369) -- RX POLL -> RESPONSE -> RX FINAL
#                            -> compute range.
#   ds_twr_response_slot_map.h  DS-TWR response sub-slot map (UWB-370, ported
#                            from UWB-359) -- header-only; consumed by
#                            ds_twr_round_schedule.h and the responder.
#   ds_twr_round_schedule.c  DS-TWR coordinator-side tag-round / superframe
#                            layout (UWB-370, ported from UWB-359) -- pure math.
# src/ds_twr_config_schedule.c (this app, not drivers/dw1000/) builds the
# above ds_twr_round_schedule_t from anchor-link CONFIG's v0.4 schedule
# fields (UWB-385/UWB-386) -- the single source both the coordinator cadence
# and the responder dispatch in src/main.c read from.
#   twr_initiator.c          DS-TWR tracking initiator (UWB-357) -- REUSED
#                            verbatim (not tag-specific: takes a generic
#                            short address) for this anchor's Phase-1
#                            calibration ranging role (UWB-381) round-robin
#                            initiator turn, via src/ds_twr_calibration.c.
# twr_responder.c / uwb_sync.c / uwb_join*.c / uwb_tracking.c / uwb_standby.c
# remain tag-role-only modules, NOT compiled here. The mode-switch hub is
# UWB-373 (on the Pi).
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(anchor_firmware VERSION 0.1.0)

# NOTE: the VERSION above is plain CMake project() metadata. The single
# source of truth for the reported firmware version (the STATUS/heartbeat
# message's fw_version_major/minor/patch, ADR-049 Sec2) is the top-level
# anchor_firmware/VERSION file -- Zephyr generates include/generated/
# app_version.h from it (APP_VERSION_MAJOR/MINOR/PATCHLEVEL etc.), consumed
# by src/main.c. Same convention the tag app's root VERSION file uses
# (UWB-266).

set(DW1000_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../drivers/dw1000)

target_sources(app PRIVATE
    src/main.c
    src/anchor_link_codec.c
    src/anchor_link_uart.c
    src/ds_twr_coordinator.c
    src/ds_twr_config_schedule.c
    src/ds_twr_calibration.c
    ${DW1000_DIR}/deca_driver/deca_device.c
    ${DW1000_DIR}/deca_driver/deca_params_init.c
    ${DW1000_DIR}/port/deca_port.c   # strong SPI/GPIO port defs (no stub needed)
    ${DW1000_DIR}/dw1000_config.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_twr_codec.c
    ${DW1000_DIR}/uwb_slot_timing.c
    ${DW1000_DIR}/ds_twr_round_schedule.c
    ${DW1000_DIR}/uwb_track_codec.c
    ${DW1000_DIR}/ds_twr_responder.c
    ${DW1000_DIR}/twr_initiator.c
)

target_include_directories(app PRIVATE
    src                          # anchor_link.h, anchor_link_codec.h, anchor_link_uart.h
    ${DW1000_DIR}/deca_driver     # deca_device_api.h, deca_regs.h
    ${DW1000_DIR}/port            # deca_port.h
    ${DW1000_DIR}                 # dw1000_config.h, phy_config.h, dw1000_ranging.h,
                                   # uwb_twr_codec.h, uwb_frames.h, uwb_slot_timing.h
)

# deca_port.c includes <zephyr/drivers/spi.h> which pulls in offsets.h
# (generated at build time). Same dependency as drivers/dw1000/CMakeLists.txt
# and every samples/<x> app in this repo.
add_dependencies(app offsets_h)
