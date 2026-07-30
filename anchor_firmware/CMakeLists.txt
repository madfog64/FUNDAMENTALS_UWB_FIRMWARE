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
# What this pulls in from drivers/dw1000/ (per UWB-368/ADR-049 scope):
#   deca_driver/            vendored Decawave register/device API
#   port/deca_port.c         Zephyr SPI + GPIO port (strong defs)
#   dw1000_config.c          PHY bring-up + antenna-delay set/get (CONFIG applies this)
#   dw1000_ranging.c         RX-with-timestamp + scheduled TX primitives --
#                            used directly by ds_twr_coordinator.c (UWB-370)
#                            below; the responder/passive-RX exchanges on top
#                            of this are UWB-369/the TDoA follow-on.
#   uwb_twr_codec.c          uwb_ts_write40()/uwb_ts_read40() -- reused by
#                            anchor_link_codec.c for REPORT_TDOA's rx_ts field,
#                            and by ds_twr_coordinator.c (UWB-370) for the
#                            schedule beacon's master_tx_ts field
#   uwb_slot_timing.c        TDMA slot-timing computation (not called yet --
#                            interprets CONFIG's slot_idx/slot_count/
#                            slot_duration_us/guard_time_us once ranging lands)
#   ds_twr_response_slot_map.h  DS-TWR response sub-slot map (UWB-370, ported
#                            from FUNDAMENTALS_ANCHOR's UWB-359) -- header-only,
#                            no source file to compile; consumed by the
#                            (future, UWB-369) responder as well as
#                            ds_twr_round_schedule.h below.
#   ds_twr_round_schedule.c  DS-TWR coordinator-side tag-round / superframe
#                            layout (UWB-370, ported from UWB-359) -- pure
#                            math, no radio calls; not yet wired to a live
#                            CONFIG-driven schedule (see its header doc).
# twr_responder.c / twr_initiator.c / uwb_sync.c / uwb_join*.c / uwb_track*.c
# / uwb_tracking.c / uwb_standby.c are tag-role or DS-TWR-exchange modules,
# deliberately NOT compiled here -- out of this ticket's scope (UWB-369, the
# TDoA passive-RX path, and the mode-switch hub of UWB-373).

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
    ${DW1000_DIR}/deca_driver/deca_device.c
    ${DW1000_DIR}/deca_driver/deca_params_init.c
    ${DW1000_DIR}/port/deca_port.c   # strong SPI/GPIO port defs (no stub needed)
    ${DW1000_DIR}/dw1000_config.c
    ${DW1000_DIR}/dw1000_ranging.c
    ${DW1000_DIR}/uwb_twr_codec.c
    ${DW1000_DIR}/uwb_slot_timing.c
    ${DW1000_DIR}/ds_twr_round_schedule.c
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
